/**
 * tcp_framing_test
 * 传输层单测：分帧、粘包重组、逐字节喂包、脏头恢复、发送背压。
 * 用 socketpair 模拟一条连接，不需要起服务进程，可在 CI 里直接跑。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <errno.h>
#include "src/net/tcp_conn.h"
#include "src/protocol/packet.h"
#include "src/protocol/packet_ext.h"
#include "src/protocol/parser.h"
#include "src/core/mempool.h"
#include "src/core/log.h"

static int g_fail = 0;
#define CHECK(cond, msg) do { if (cond) { printf("  [PASS] %s\n", msg); } \
    else { printf("  [FAIL] %s\n", msg); g_fail++; } } while (0)

typedef struct { uint32_t cmd, seq, len; uint8_t body[PKT_MAX_BODY_LEN + 1]; } Pkt;
typedef struct { Pkt pkts[64]; uint32_t cnt; } Sink;

static void sink_cb(Parser *p, const MsgHeader *hdr, const uint8_t *body, void *ud)
{
    (void)p;
    Sink *s = (Sink *)ud;
    if (s->cnt >= 64) return;
    Pkt *o = &s->pkts[s->cnt++];
    o->cmd = hdr->cmd;
    o->seq = hdr->seq;
    o->len = hdr->body_len;
    if (body && hdr->body_len <= PKT_MAX_BODY_LEN)
    {
        memcpy(o->body, body, hdr->body_len);
        /* 协议是二进制流，body 不带结束符：测试里若要当字符串比，必须自己补 */
        o->body[hdr->body_len] = 0;
    }
    else
    {
        o->len = 0;
        o->body[0] = 0;
    }
}

/* 从 fd 读光当前可读数据并解析 */
static void drain_parse(int fd, Parser *ps, Sink *sink, int max_ms)
{
    uint8_t buf[4096];
    struct timeval tv = {0, 50 * 1000};
    for (int i = 0; i < max_ms / 50; i++)
    {
        fd_set rfds; FD_ZERO(&rfds); FD_SET(fd, &rfds);
        if (select(fd + 1, &rfds, NULL, NULL, &tv) <= 0)
            continue;
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n > 0)
            parser_input(ps, buf, (uint32_t)n);
    }
    (void)sink;
}

int main(void)
{
    log_set_level(LOG_LEVEL_WARN);
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
    {
        printf("socketpair fail\n");
        return 1;
    }
    Mempool *mp = mempool_create_unsync(32);
    TcpConn *conn = tcp_conn_create(sv[0], NULL, mp, NULL, NULL);
    conn->reactor = NULL;                 /* 无 epoll 路径，纯缓冲逻辑 */

    printf("== 1. 短回复走单帧 CMD_AI_TEXT ==\n");
    const char *short_txt = "这是一条不长的回复，用于验证单帧路径。";
    bool ok1 = tcp_conn_send_reply(conn, 7, short_txt, (uint32_t)strlen(short_txt));
    Parser ps; Sink sink; memset(&sink, 0, sizeof(sink));
    parser_init(&ps, NULL, sink_cb, &sink);
    drain_parse(sv[1], &ps, &sink, 300);
    CHECK(ok1, "send_reply short return true");
    CHECK(sink.cnt == 1, "exactly one packet");
    CHECK(sink.cnt == 1 && sink.pkts[0].cmd == CMD_AI_TEXT, "cmd is AI_TEXT(3)");
    CHECK(sink.cnt == 1 && strcmp((char *)sink.pkts[0].body, short_txt) == 0, "payload identical");

    printf("== 2. 长回复自动分帧 CMD_AI_STREAM ==\n");
    sink.cnt = 0;
    uint32_t big = 5000;
    char *txt = (char *)malloc(big + 1);
    for (uint32_t i = 0; i < big; i++) txt[i] = (char)('a' + (i % 26));
    txt[big] = 0;
    bool ok2 = tcp_conn_send_reply(conn, 11, txt, big);
    drain_parse(sv[1], &ps, &sink, 500);
    uint32_t chunk = PKT_SAFE_BODY_LEN - STREAM_HDR_SIZE;
    uint32_t expect = (big + chunk - 1) / chunk;
    CHECK(ok2, "send_reply long return true");
    CHECK(sink.cnt == expect, "frame count matches ceil(len/chunk)");
    bool flags_ok = true, order_ok = true, seq_ok = true;
    uint32_t re = 0;
    char *asm_buf = (char *)malloc(big + 64);
    for (uint32_t i = 0; i < sink.cnt; i++)
    {
        Pkt *p = &sink.pkts[i];
        if (p->cmd != CMD_AI_STREAM || p->len < STREAM_HDR_SIZE) { flags_ok = false; break; }
        StreamHdr *sh = (StreamHdr *)p->body;
        if (sh->req_seq != 11) seq_ok = false;
        if (sh->offset != re) order_ok = false;
        memcpy(asm_buf + re, p->body + STREAM_HDR_SIZE, p->len - STREAM_HDR_SIZE);
        re += p->len - STREAM_HDR_SIZE;
        bool is_last = (i == sink.cnt - 1);
        if (is_last != ((sh->flags & STREAM_FLAG_FINAL) != 0)) flags_ok = false;
    }
    CHECK(seq_ok, "every frame carries req_seq");
    CHECK(order_ok, "offsets are contiguous and ordered");
    CHECK(flags_ok, "only the last frame sets FINAL");
    CHECK(re == big && memcmp(asm_buf, txt, big) == 0, "reassembled bytes == original 5000 bytes");
    free(asm_buf);

printf("== 3. 逐字节喂包（最极端的拆包）==\n");
    sink.cnt = 0;
    uint32_t off = 0;
    char *raw = (char *)malloc(PKT_HDR_BYTES + PKT_MAX_BODY_LEN);
    int rl = packet_build((uint8_t *)raw, PKT_HDR_BYTES + PKT_MAX_BODY_LEN,
                          CMD_ECHO, 99, "byte-by-byte feed", 17);
    CHECK(rl == (int)(PKT_HDR_BYTES + 17), "packet_build exact length");
    for (off = 0; off < (uint32_t)rl; off++) parser_input(&ps, (const uint8_t *)raw + off, 1);
    CHECK(sink.cnt == 1 && strcmp((char *)sink.pkts[0].body, "byte-by-byte feed") == 0,
          "one-byte-at-a-time stream reassembles");

    printf("== 4. 脏头/超长声明后仍能恢复 ==\n");
    sink.cnt = 0;
    uint8_t junk[16];
    memset(junk, 0xAB, sizeof(junk));
    junk[0] = 0xFF;                        /* 非法版本号 */
parser_input(&ps, junk, 8);
    char *fake = (char *)malloc(PKT_HDR_BYTES + 100);
    int fl = packet_build((uint8_t *)fake, PKT_HDR_BYTES + 100, CMD_ECHO, 5, "after junk", 10);
    /* 先灌一个 body_len 声明超长的头，再灌 40 字节垃圾，最后灌合法包 */
    uint8_t bad[8];
    bad[0] = 0x01; bad[1] = 3;
    uint16_t sq = htons(6); memcpy(bad + 2, &sq, 2);
    uint32_t bl = htonl(99999); memcpy(bad + 4, &bl, 4);
    uint8_t pad[40]; memset(pad, 0x77, sizeof(pad));
parser_input(&ps, bad, 8);
parser_input(&ps, pad, sizeof(pad));
parser_input(&ps, (const uint8_t *)fake + 0, (uint32_t)fl);
CHECK(sink.cnt == 1 && strcmp((char *)sink.pkts[0].body, "after junk") == 0,
          "parser resyncs past bad header and recovers next packet");
    CHECK(!parser_fatal(&ps), "parser stayed alive (not FATAL)");
    ParserStat pst; parser_get_stat(&ps, &pst);
    printf("    parser stat: ok=%llu hdr_reject=%llu oversize=%llu resync=%llu fatal=%llu\n",
           (unsigned long long)pst.pkt_ok, (unsigned long long)pst.hdr_reject,
           (unsigned long long)pst.oversize, (unsigned long long)pst.resync_bytes,
           (unsigned long long)pst.fatal_cnt);
    free(fake);

 printf("== 5. 发送背压：写不出去时丢包而不是越界 ==\n");
    uint32_t dropped = 0, accepted = 0;
    for (int i = 0; i < 400; i++)
    {
        if (tcp_conn_send_pkt(conn, CMD_ECHO, (uint32_t)i, (const uint8_t *)txt, 1800)) accepted++;
        else dropped++;
    }
    CHECK(conn->send_len <= TCP_CONN_SEND_BUF_SIZE, "send buffer never overflown");
    CHECK(conn->stat.pkt_drop == dropped && dropped > 0, "overflow counted as pkt_drop");
    CHECK(accepted > 0, "some packets accepted before backpressure");
    printf("    accepted=%u dropped=%u send_len=%u\n", accepted, dropped, conn->send_len);

    /* 读端排空，验证已接受字节流仍能被完整解析（没有半包写坏）*/
    sink.cnt = 0;
    drain_parse(sv[1], &ps, &sink, 800);
    ParserStat ps2; parser_get_stat(&ps, &ps2);
    CHECK(ps2.fatal_cnt == 0, "backpressure did not corrupt the stream into FATAL");
    CHECK(sink.cnt > 0, "accepted frames really arrived and parsed on the peer side");
    printf("    after drain: packets parsed=%llu\n", (unsigned long long)ps2.pkt_ok);

    printf("== 6. packet_hton/ntoh 往返一致 ==\n");
    MsgHeader h; memset(&h, 0, sizeof(h));
    h.ver = 1; h.encrypt = 1; h.compress = 1; h.reserved = 2;
    h.cmd = 0xCD; h.seq = 0xBEEF; h.body_len = 0x01020304;
    MsgHeader o = h;
    packet_hton(&h);
    uint8_t wire0 = ((uint8_t *)&h)[0];
    CHECK(wire0 == (uint8_t)(0x01 | (1 << 4) | (1 << 5) | (2 << 6)),
          "flags byte uses the documented bit order");
    CHECK(((uint8_t *)&h)[1] == 0xCD, "cmd byte preserved");
    packet_ntoh(&h);
    CHECK(h.ver == o.ver && h.encrypt == o.encrypt && h.compress == o.compress &&
          h.reserved == o.reserved && h.cmd == o.cmd && h.seq == o.seq &&
          h.body_len == o.body_len, "hton/ntoh round trip is lossless");
    CHECK(!packet_hdr_sane(&h), "sanity check rejects body_len > PKT_MAX_BODY_LEN");
    h.body_len = 100;
    CHECK(packet_hdr_sane(&h), "sanity check accepts a legal header");

    tcp_conn_destroy(conn);
    mempool_destroy(mp);
    free(txt);
    free(raw);
    close(sv[1]);
    parser_reset(&ps);

    printf("\nRESULT: %s (fail=%d)\n", g_fail == 0 ? "ALL_FRAMING_CHECKS_PASSED" : "FAILED", g_fail);
    return g_fail == 0 ? 0 : 1;
}
