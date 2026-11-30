/**
 * parser
 * TCP 流式分包解析器（对齐版）：粘包/拆包状态机 + 错误滑字节重同步。
 *
 * 原工程未提供 parser.h，本文件按 parser.c 实际使用的字段给出定义，
 * 并把「包体上限」与「内存池单块容量」绑定为编译期约束。
 */
#ifndef PARSER_H
#define PARSER_H
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include "protocol/packet.h"
#include "core/mempool.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Parser Parser;

/* 包体上限 = 协议上限，且必须放得进一块池块 */
#define PARSER_MAX_BODY_LEN   PKT_MAX_BODY_LEN
/* 无内存池时（客户端）小包走栈内缓冲，大包临时 malloc */
#define PARSER_INLINE_BUF     512U
/* 错误态最多滑字节重同步次数。必须 >= 一个整包上限：
 * 假包头声明的 body_len 最大可能是 PKT_MAX_BODY_LEN，那批脏字节要全部滑掉
 * 才能碰到下一个真包头；原值 256 会让「脏包 + 紧跟正常包」直接被判死刑。 */
#define PARSER_MAX_RESYNC     PKT_MAX_BODY_LEN
/* 单连接连续重同步失败达到该值直接断连（防畸形流量把 CPU 耗在滑字节上） */
#define PARSER_MAX_ERROR      8U

typedef enum {
    PARSER_STATE_WAIT_HDR  = 0,
    PARSER_STATE_WAIT_BODY = 1,
    PARSER_STATE_ERROR     = 2,   /* 可滑字节重同步 */
    PARSER_STATE_FATAL     = 3    /* 不可恢复：上层必须关闭连接 */
} ParserState;

/* 收包回调：hdr 指向解析器内部缓冲，body 在回调返回后即失效，需持久化必须自行拷贝 */
typedef void (*ParserPktCallback)(Parser *parser, const MsgHeader *hdr,
                                  const uint8_t *body, void *user_data);

typedef struct ParserStat {
    uint64_t pkt_ok;        /* 成功交付的完整包 */
    uint64_t hdr_reject;    /* 包头校验失败次数 */
    uint64_t oversize;      /* body_len 超限 */
    uint64_t alloc_fail;    /* 缓冲分配失败（背压指标） */
    uint64_t resync_bytes;  /* 重同步滑掉的字节数 */
    uint64_t fatal_cnt;     /* 进入 FATAL 的次数 */
} ParserStat;

struct Parser {
    Mempool            *mp;
    ParserPktCallback   pkt_cb;
    void               *user_data;
    ParserState         state;

    uint8_t             hdr_buf[PKT_HDR_BYTES];
    uint32_t            hdr_recv;
    MsgHeader           hdr;          /* 已转主机序的当前包头，回调参数指向它 */

    uint32_t            body_need;
    uint32_t            body_recv;
    uint8_t            *body_buf;     /* 池块 / 临时 malloc / inline 三者之一 */
    bool                body_tmp;     /* body_buf 来自临时 malloc */
    uint8_t             inline_buf[PARSER_INLINE_BUF];

    uint32_t            resync_try;
    uint32_t            err_cnt;
    ParserStat          stat;
};

// 初始化解析器，mp 为 NULL 时不预分配缓冲（客户端常用）
void parser_init(Parser *parser, Mempool *mp, ParserPktCallback cb, void *user_data);

// 重置解析器，释放已分配body缓冲区
void parser_reset(Parser *parser);

// 输入字节流驱动状态机
void parser_input(Parser *parser, const uint8_t *data, uint32_t len);

// 是否已不可恢复（连接应被关闭）
bool parser_fatal(const Parser *parser);

// 取解析统计（观测用）
void parser_get_stat(const Parser *parser, ParserStat *out);

// 状态名，日志用
const char *parser_state_name(ParserState st);

static_assert(PARSER_MAX_BODY_LEN <= MEMPOOL_BLOCK_SIZE, "parser body cap exceeds mempool block");

#ifdef __cplusplus
}
#endif
#endif
