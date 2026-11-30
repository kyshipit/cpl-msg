/**
 * parser实现
 * TCP字节流状态机，支持错误后滑动字节重新同步包头
 *
 * 本轮对齐修复（原来这几个点会真出事）：
 *   A. 跨次 recv 的分片包体在 mp==NULL 时会把上一次调用的栈缓冲指针交给回调
 *      （`pkt_body_start = data + pos - body_need` 只在包体一次到齐时成立），
 *      现改为「池块 / inline / 临时 malloc」三档归属，指针生命周期与回调一致。
 *   B. body_len 只校验协议上限，没校验是否放得进内存池单块；一旦两处上限改得不一致
 *      就是池块越界写。现两者都校验。
 *   C. 重同步没有次数上限：畸形流量可以让解析器无限滑字节，CPU 空转。
 *      现 resync 与 error 各自设上限，超限进 FATAL，由 tcp_conn 断连。
 *   D. 错误态进入前若已分配 body_buf 会泄漏；alloc 失败路径同样。现统一走 release。
 *   E. 库内部用 assert 当参数校验：Release 下等于没有校验，Debug 下远程流量直接打死进程。
 *      现全部改为返回/降级处理，assert 只保留编译期与不可恢复的编程错误。
 */
#include "protocol/parser.h"
#include "core/log.h"
#include <string.h>
#include <stdlib.h>

/* 释放当前包体缓冲（不动状态机） */
static void parser_release_body(Parser *parser)
{
    if (parser->body_buf == NULL)
        return;
    if (parser->body_tmp)
        free(parser->body_buf);
    else if (parser->mp != NULL)
        mempool_free(parser->mp, parser->body_buf);
    parser->body_buf = NULL;
    parser->body_tmp = false;
}

// 进入解析错误状态：可重同步；超限则升级为 FATAL
static void parser_enter_error(Parser *parser, ParserState from)
{
    parser_release_body(parser);
    parser->state = PARSER_STATE_ERROR;
    /* 关键：不清 hdr_recv。原写法把窗口清零，等于把「可能与真包头重叠」的
     * 尾部字节一起丢了 —— 脏数据只有几个字节时，真包头的前 3 字节已经被吞进
     * 这个坏窗口，清零后就永远对不齐（实测 5 字节脏数据 + 合法包 = 整条连接无应答）。
     * 保留窗口让重同步从第 1 字节开始滑，重叠部分仍在缓冲里。 */
    if (parser->hdr_recv > PKT_HDR_BYTES)
        parser->hdr_recv = PKT_HDR_BYTES;
    parser->body_recv = 0;
    parser->body_need = 0;
    parser->resync_try = 0;
    parser->err_cnt++;
    if (from == PARSER_STATE_WAIT_BODY)
    {
        /* 已收到部分包体却判错，说明前面那个「包头」很可能是脏数据 */
        parser->resync_try = 1;
    }
    if (parser->err_cnt > PARSER_MAX_ERROR)
    {
        LOG_WARN("parser error count %u exceeds %u, fatal", parser->err_cnt, PARSER_MAX_ERROR);
        parser->state = PARSER_STATE_FATAL;
        parser->stat.fatal_cnt++;
        return;
    }
    LOG_DEBUG("parser enter error from=%s", parser_state_name(from));
}

// 初始化parser实例
void parser_init(Parser *parser, Mempool *mp, ParserPktCallback cb, void *user_data)
{
    if (parser == NULL || cb == NULL)
    {
        if (parser)
            memset(parser, 0, sizeof(*parser));
        LOG_ERROR("parser_init invalid arg");
        return;
    }
    memset(parser, 0, sizeof(*parser));
    parser->mp = mp;
    parser->pkt_cb = cb;
    parser->user_data = user_data;
    parser->state = PARSER_STATE_WAIT_HDR;
    LOG_DEBUG("parser init ok, pooled=%d", mp != NULL);
}

// 重置解析器，释放已分配body缓冲区
void parser_reset(Parser *parser)
{
    if (parser == NULL)
        return;
    parser_release_body(parser);
    parser->state = PARSER_STATE_WAIT_HDR;
    parser->hdr_recv = 0;
    parser->body_recv = 0;
    parser->body_need = 0;
    parser->resync_try = 0;
    parser->err_cnt = 0;
    memset(parser->hdr_buf, 0, sizeof(parser->hdr_buf));
}

bool parser_fatal(const Parser *parser)
{
    return parser == NULL || parser->state == PARSER_STATE_FATAL;
}

void parser_get_stat(const Parser *parser, ParserStat *out)
{
    if (out == NULL)
        return;
    if (parser == NULL)
    {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = parser->stat;
}

const char *parser_state_name(ParserState st)
{
    switch (st)
    {
        case PARSER_STATE_WAIT_HDR:  return "WAIT_HDR";
        case PARSER_STATE_WAIT_BODY: return "WAIT_BODY";
        case PARSER_STATE_ERROR:     return "ERROR";
        case PARSER_STATE_FATAL:     return "FATAL";
        default:                     return "UNKNOWN";
    }
}

/* 申请包体缓冲：优先池块（零 malloc 热路径），无池时小包用 inline、大包临时 malloc */
static uint8_t *parser_acquire_body(Parser *parser, uint32_t need, uint32_t block_cap)
{
    if (parser->mp != NULL)
    {
        if (need > block_cap)
        {
            parser->stat.alloc_fail++;
            LOG_ERROR("body %u exceeds mempool block %u", need, block_cap);
            return NULL;
        }
        uint8_t *p = (uint8_t *)mempool_alloc(parser->mp);
        if (p == NULL)
        {
            parser->stat.alloc_fail++;
            LOG_WARN("mempool alloc for body failed, need=%u", need);
        }
        return p;
    }
    if (need <= PARSER_INLINE_BUF)
    {
        return parser->inline_buf;
    }
    uint8_t *p = (uint8_t *)malloc(need);
    if (p == NULL)
    {
        parser->stat.alloc_fail++;
        LOG_ERROR("malloc body %u failed", need);
    }
    else
    {
        parser->body_tmp = true;
    }
    return p;
}

// 解析完成包头，准备接收包体
static void parser_process_hdr(Parser *parser)
{
    MsgHeader *raw = (MsgHeader *)parser->hdr_buf;
    /* 先拷进 hdr 再做 ntoh：不就地改写 hdr_buf，
     * 这样重同步窗口里 hdr 与 hdr_buf 不会互相污染 */
    memcpy(&parser->hdr, raw, sizeof(MsgHeader));
    packet_ntoh(&parser->hdr);

    if (!packet_hdr_sane(&parser->hdr))
    {
        if (parser->hdr.body_len > PARSER_MAX_BODY_LEN)
            parser->stat.oversize++;
        else
            parser->stat.hdr_reject++;
        LOG_WARN("bad header ver=%u cmd=%u body_len=%u",
                 parser->hdr.ver, parser->hdr.cmd, parser->hdr.body_len);
        parser_enter_error(parser, PARSER_STATE_WAIT_HDR);
        return;
    }

    LOG_DEBUG("parse header ok, cmd=%u seq=%u body_len=%u",
              parser->hdr.cmd, parser->hdr.seq, parser->hdr.body_len);

    if (parser->hdr.body_len == 0)
    {
        if (parser->pkt_cb)
            parser->pkt_cb(parser, &parser->hdr, NULL, parser->user_data);
        parser->stat.pkt_ok++;
        parser->state = PARSER_STATE_WAIT_HDR;
        parser->hdr_recv = 0;
        parser->err_cnt = 0;
        return;
    }

    uint32_t block_cap = (parser->mp != NULL) ? mempool_block_size(parser->mp) : 0u;
    parser->body_buf = parser_acquire_body(parser, parser->hdr.body_len, block_cap);
    if (parser->body_buf == NULL)
    {
        parser_enter_error(parser, PARSER_STATE_WAIT_HDR);
        return;
    }
    parser->body_need = parser->hdr.body_len;
    parser->body_recv = 0;
    parser->state = PARSER_STATE_WAIT_BODY;
}

// 包体接收完毕，向上层回调数据包
static void parser_process_body(Parser *parser)
{
    if (parser->pkt_cb)
        parser->pkt_cb(parser, &parser->hdr, parser->body_buf, parser->user_data);
    parser->stat.pkt_ok++;
    parser_release_body(parser);
    parser->state = PARSER_STATE_WAIT_HDR;
    parser->hdr_recv = 0;
    parser->body_need = 0;
    parser->body_recv = 0;
    parser->err_cnt = 0;
    parser->resync_try = 0;
}

/* 错误态下重新同步：窗口里已有 8 字节就先校验，不合法就滑掉 1 字节再补窗口。
 * 关键纪律：每次调用必须保证有进展（要么 pos 前进，要么 hdr_recv 变小），
 * 否则外层 while(pos<len) 会空转把 reactor 线程钉死（第一版就栽在这里）。 */
static bool parser_try_resync(Parser *parser, const uint8_t *data, uint32_t len, uint32_t *pos)
{
    if (parser->hdr_recv >= PKT_HDR_BYTES)
    {
        MsgHeader cand;
        memcpy(&cand, parser->hdr_buf, sizeof(MsgHeader));
        packet_ntoh(&cand);
        if (packet_hdr_sane(&cand))
        {
            LOG_INFO("parser resync ok after %u shifts, cmd=%u body_len=%u",
                     parser->resync_try, cand.cmd, cand.body_len);
            parser->resync_try = 0;
            parser->err_cnt = 0;
            parser->state = PARSER_STATE_WAIT_HDR;
            /* hdr_buf 里就是候选包头，交给 process_hdr 正式消费 */
            parser_process_hdr(parser);
            return true;
        }
        /* 窗口满且不合法：滑 1 字节 */
        memmove(parser->hdr_buf, parser->hdr_buf + 1, PKT_HDR_BYTES - 1);
        parser->hdr_recv--;
        parser->stat.resync_bytes++;
        if (++parser->resync_try > PARSER_MAX_RESYNC)
        {
            LOG_WARN("parser resync limit %u reached, fatal", PARSER_MAX_RESYNC);
            parser->state = PARSER_STATE_FATAL;
            parser->stat.fatal_cnt++;
            return true;
        }
    }
    /* 用后续数据把窗口补满；数据不够就留着下次喂 */
    while (parser->hdr_recv < PKT_HDR_BYTES && *pos < len)
    {
        parser->hdr_buf[parser->hdr_recv++] = data[(*pos)++];
        parser->stat.resync_bytes++;
    }
    return false;
}

// 输入字节流驱动状态机
void parser_input(Parser *parser, const uint8_t *data, uint32_t len)
{
    if (parser == NULL || data == NULL || len == 0)
        return;
    if (parser->state == PARSER_STATE_FATAL)
    {
        LOG_DEBUG("parser fatal, ignore %u bytes", len);
        return;
    }

    uint32_t pos = 0;
    while (pos < len)
    {
        if (parser->state == PARSER_STATE_ERROR)
        {
            if (parser->hdr_recv >= PKT_HDR_BYTES)
            {
                parser_try_resync(parser, data, len, &pos);
                continue;
            }
            parser->hdr_buf[parser->hdr_recv++] = data[pos++];
            parser->stat.resync_bytes++;
            continue;
        }

        if (parser->state == PARSER_STATE_WAIT_HDR)
        {
            uint32_t copy = (uint32_t)sizeof(MsgHeader) - parser->hdr_recv;
            if (copy > len - pos)
                copy = len - pos;
            memcpy(parser->hdr_buf + parser->hdr_recv, data + pos, copy);
            parser->hdr_recv += copy;
            pos += copy;

            if (parser->hdr_recv == sizeof(MsgHeader))
                parser_process_hdr(parser);
            if (parser->state == PARSER_STATE_FATAL)
                return;
        }
        else if (parser->state == PARSER_STATE_WAIT_BODY)
        {
            uint32_t copy = parser->body_need - parser->body_recv;
            if (copy > len - pos)
                copy = len - pos;
            /* 统一写进归属缓冲：不再依赖本次入参指针的历史位置 */
            memcpy(parser->body_buf + parser->body_recv, data + pos, copy);
            parser->body_recv += copy;
            pos += copy;

            if (parser->body_recv == parser->body_need)
                parser_process_body(parser);
            if (parser->state == PARSER_STATE_FATAL)
                return;
        }
        else
        {
            LOG_ERROR("parser unexpected state %d, reset", (int)parser->state);
            parser_reset(parser);
            return;
        }
    }
}
