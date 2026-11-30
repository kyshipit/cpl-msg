/**
 * client
 * 交互式客户端，支持键盘输入发送AI_TEXT消息
 *
 * 修复点（问题 3）：发送缓冲按 PKT_MAX_BODY_LEN 定尺，不再出现
 *   buf[512] 装不下长包、或 body_len 与缓冲实际容量不一致的隐患；
 *   接收缓冲提到 4096，避免服务端流式多帧在同一 read 里到达时被截断。
 * 新增：CMD_AI_STREAM 分帧按 offset 重组、CMD_AI_META 元信息打印、
 *   CMD_ERR 错误码提示；输入行上限与协议一致。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <pthread.h>
#include "protocol/packet.h"
#include "protocol/parser.h"
#include "protocol/packet_ext.h"

static int g_fd = -1;
static uint32_t g_seq = 0;
static pthread_mutex_t g_print_mtx = PTHREAD_MUTEX_INITIALIZER;

/* 流式回复重组缓冲：本项目单会话串行提问，按 seq 覆盖即可
 * 上限与服务端 AI_REPLY_MAX / PKT_MAX_BODY_LEN 对齐 */
#define CLI_STREAM_CAP 4096
static char g_stream[CLI_STREAM_CAP];
static uint32_t g_stream_len = 0;
static uint32_t g_stream_seq = 0xFFFFFFFFu;

/* 收到服务端数据包回调打印 */
static void on_recv_pkt(struct Parser *parser, const MsgHeader *hdr, const uint8_t *body, void *ud)
{
    (void)parser;
    (void)ud;
    pthread_mutex_lock(&g_print_mtx);
    if (hdr->cmd == CMD_AI_TEXT)
    {
        printf("\n[AI回复] %.*s\n> ", (int)hdr->body_len, (const char *)body);
        fflush(stdout);
    }
    else if (hdr->cmd == CMD_AI_STREAM)
    {
        if (hdr->body_len < STREAM_HDR_SIZE)
        {
            printf("\n[流式帧] 帧头不完整, len=%u\n> ", hdr->body_len);
        }
        else
        {
            StreamHdr *sh = (StreamHdr *)body;
            uint32_t payload = hdr->body_len - STREAM_HDR_SIZE;
            if (sh->req_seq != g_stream_seq || sh->offset == 0)
            {
                g_stream_seq = sh->req_seq;
                g_stream_len = 0;
                memset(g_stream, 0, sizeof(g_stream));
                printf("\n[AI流式回复] ");
                fflush(stdout);
            }
            if (sh->offset == g_stream_len && g_stream_len + payload < sizeof(g_stream))
            {
                memcpy(g_stream + g_stream_len, body + STREAM_HDR_SIZE, payload);
                g_stream_len += payload;
                fwrite(g_stream + (g_stream_len - payload), 1, payload, stdout);
                fflush(stdout);
            }
            else
            {
                printf("\n[流式帧] offset不连续 expect=%u got=%u，丢弃\n",
                       g_stream_len, sh->offset);
            }
            if (sh->flags & STREAM_FLAG_FINAL)
            {
                printf("\n[流式结束] 共 %u 字节\n> ", g_stream_len);
                g_stream_seq = 0xFFFFFFFFu;
                g_stream_len = 0;
            }
            fflush(stdout);
        }
    }
    else if (hdr->cmd == CMD_AI_META)
    {
        printf("\n[推理元信息] %.*s\n> ", (int)hdr->body_len, (const char *)body);
        fflush(stdout);
    }
    else if (hdr->cmd == CMD_ERR)
    {
        printf("\n[服务端错误] %.*s  (见 ErrCode 表)\n> ",
               (int)hdr->body_len, (const char *)body);
        fflush(stdout);
    }
    else
    {
        printf("\n[收到包] cmd=%u seq=%u len=%u\n> ", hdr->cmd, hdr->seq, hdr->body_len);
        fflush(stdout);
    }
    pthread_mutex_unlock(&g_print_mtx);
}

/* 后台收包线程 */
static void *recv_thread(void *arg)
{
    (void)arg;
    Parser parser;
    parser_init(&parser, NULL, on_recv_pkt, NULL);
    uint8_t rbuf[4096];
    ssize_t n;
    while ((n = recv(g_fd, rbuf, sizeof(rbuf), 0)) > 0)
    {
        parser_input(&parser, rbuf, (uint32_t)n);
    }
    parser_reset(&parser);
    printf("\n连接已断开\n");
    exit(0);
    return NULL;
}

/* 组装二进制数据包 */
static int build_pkt(uint8_t *out, uint32_t cap, uint32_t cmd, uint32_t seq, const char *body)
{
    uint32_t body_len = body ? (uint32_t)strlen(body) : 0;
    if (sizeof(MsgHeader) + body_len > cap)
    {
        return -1;      /* 修复：不再越界写，交给调用方提示用户 */
    }
    MsgHeader *hdr = (MsgHeader *)out;
    *hdr = (MsgHeader){
        .ver = 1,
        .encrypt = 0,
        .compress = 0,
        .reserved = 0,
        .cmd = cmd,
        .seq = seq,
        .body_len = body_len
    };
    packet_hton(hdr);
    uint8_t *p = out + sizeof(MsgHeader);
    if (body && body_len > 0)
    {
        memcpy(p, body, body_len);
    }
    return (int)(sizeof(MsgHeader) + body_len);
}

/* 客户端主函数 */
int main(int argc, char **argv)
{
    if (argc < 3)
    {
        printf("usage: %s ip port [ping_once]\n", argv[0]);
        return -1;
    }
    const char *ip = argv[1];
    uint16_t port = (uint16_t)atoi(argv[2]);
    g_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in srv = {0};
    srv.sin_family = AF_INET;
    srv.sin_port = htons(port);
    inet_pton(AF_INET, ip, &srv.sin_addr);
    if (connect(g_fd, (struct sockaddr *)&srv, sizeof(srv)) < 0)
    {
        perror("connect");
        close(g_fd);
        return -1;
    }
    printf("已连接到服务器，输入消息发送，Ctrl+C退出\n> ");
    fflush(stdout);

    /* 自检模式：发一条固定消息后退出，供脚本回归使用 */
    if (argc >= 4 && strcmp(argv[3], "ping_once") == 0)
    {
        uint8_t buf[PKT_HDR_SIZE + PKT_MAX_BODY_LEN];
        const char *q = "什么是epoll边缘触发";
        int pkt_len = build_pkt(buf, sizeof(buf), CMD_AI_TEXT, g_seq++, q);
        if (pkt_len > 0)
        {
            send(g_fd, buf, pkt_len, 0);
        }
        usleep(500 * 1000);
        close(g_fd);
        return 0;
    }

    pthread_t tid;
    pthread_create(&tid, NULL, recv_thread, NULL);

    char line[1024];
    uint8_t buf[PKT_HDR_SIZE + PKT_MAX_BODY_LEN];
    while (fgets(line, sizeof(line), stdin) != NULL)
    {
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\n')
        {
            line[len - 1] = '\0';
        }
        if (strlen(line) == 0)
        {
            printf("> ");
            fflush(stdout);
            continue;
        }
        if (strcmp(line, "/ping") == 0)
        {
            int pkt_len = build_pkt(buf, sizeof(buf), CMD_PING, g_seq++, NULL);
            send(g_fd, buf, pkt_len, 0);
            printf("> ");
            fflush(stdout);
            continue;
        }
        if ((size_t)PKT_HDR_SIZE + strlen(line) > sizeof(buf))
        {
            printf("消息过长(>512字节)，请精简\n> ");
            fflush(stdout);
            continue;
        }
        int pkt_len = build_pkt(buf, sizeof(buf), CMD_AI_TEXT, g_seq++, line);
        if (pkt_len < 0)
        {
            printf("组包失败\n> ");
            fflush(stdout);
            continue;
        }
        send(g_fd, buf, pkt_len, 0);
    }

    close(g_fd);
    return 0;
}
