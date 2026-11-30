/**
 * packet_ext
 * 协议层扩展（对齐版）：错误码表 + 流式分帧帧头 + 尺寸一致性断言。
 *
 * 与上一版的差异：
 *   1) 命令号与包体上限已并入 protocol/packet.h（那里能看到 MsgHeader 的真实位宽），
 *      本文件不再重复定义，避免同名宏两处取值不一致（原 CMD_AI_STREAM=1002 溢出问题即源于此）。
 *   2) PKT_HDR_SIZE 改为跟随真实头长 8 字节。原值 16 只用于缓冲定尺，偏大不致命，
 *      但会让人误判线格式，现纠正。
 */
#ifndef PACKET_EXT_H
#define PACKET_EXT_H

#include "protocol/packet.h"
#include "core/mempool.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PKT_HDR_SIZE       PKT_HDR_BYTES                 /* 8：与 sizeof(MsgHeader) 一致 */
#define PKT_SAFE_BODY_LEN  (PKT_MAX_BODY_LEN - 64U)      /* 留余量给帧头与结束符 */
#define AI_BODY_MAX        1800U                         /* == AI_REPLY_MAX */

/* 尺寸链路硬约束：包体上限不得超过内存池单块容量，否则 parser 越界写 */
static_assert(PKT_MAX_BODY_LEN <= MEMPOOL_BLOCK_SIZE, "packet body larger than mempool block");

/* ---- 错误码表（修复：原来出错只打日志，客户端只能靠超时猜）---- */
typedef enum {
    ERR_OK              = 0,
    ERR_BAD_PROTO       = 1,   /* 包头非法/版本不符/body 为空 */
    ERR_OVERSIZE        = 2,   /* body_len 超 PKT_MAX_BODY_LEN */
    ERR_UNKNOWN_CMD     = 3,
    ERR_NO_SESSION      = 4,
    ERR_POOL_EXHAUSTED  = 5,   /* 内存池耗尽或请求分配失败 */
    ERR_QUEUE_FULL      = 6,   /* 推理队列满 / 单连接在途超限 */
    ERR_INFER_TIMEOUT   = 7,
    ERR_INTERNAL        = 8,
} ErrCode;

/* ---- 流式分帧帧头：接真模型逐 token 输出时用，规则/检索档只用 final 帧 ---- */
typedef struct StreamHdr {
    uint32_t req_seq;    /* 对应请求包的 seq（16 位线上序号） */
    uint32_t offset;     /* 本帧在完整回复中的字节偏移 */
    uint32_t flags;      /* bit0 = final */
    uint32_t reserved;
} StreamHdr;

#define STREAM_FLAG_FINAL 0x1u
#define STREAM_HDR_SIZE ((uint32_t)sizeof(StreamHdr))

static inline int pkt_body_fits(uint32_t body_len)
{
    return body_len > 0 && body_len <= PKT_MAX_BODY_LEN;
}

static inline uint32_t pkt_clamp_body(uint32_t body_len)
{
    return body_len > PKT_MAX_BODY_LEN ? PKT_MAX_BODY_LEN : body_len;
}

#ifdef __cplusplus
}
#endif
#endif
