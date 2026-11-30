/**
 * packet
 * 自定义二进制协议包头，字节序转换工具（对齐版）
 *
 * 对齐说明（本轮关键修正）：
 *   1) 头结构保持原 8 字节布局不变（ver/encrypt/compress/reserved + cmd + seq + body_len），
 *      与既有客户端/服务端线格式完全兼容，不需要重新协商版本。
 *   2) 新增命令号必须落在 uint8_t 可表示范围内：原 packet_ext.h 里把 CMD_AI_STREAM 定为
 *      1002/1003/1004，而 MsgHeader.cmd 只有 8 位，发送时被截断成 234，客户端按 1002 比较
 *      永远不匹配（静默丢帧）。现统一改为 0x04/0x05/0x06，并集中定义在 packet.h。
 *   3) seq 在线上是 16 位：发送侧接收 uint32_t，落包前必须显式截断，比较时也用截断值，
 *      否则第 65536 个请求之后应答永远对不上号。
 */
#ifndef PACKET_H
#define PACKET_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <assert.h>
#ifdef __cplusplus
extern "C" {
#endif

/* ---- 协议常量：唯一事实源，其他模块一律引用这里 ---- */
#define PKT_PROTO_VER      1u
#define PKT_HDR_BYTES      8u                 /* == sizeof(MsgHeader)，下方 static_assert 兜底 */
#define PKT_MAX_BODY_LEN   2048u              /* 与 MEMPOOL_BLOCK_SIZE 一致 */
#define PKT_SEQ_MASK       0xFFFFu            /* 线上 seq 只有 16 位 */

/* 命令号：cmd 字段 8 位，取值必须 <= 0xFF */
typedef enum {
    CMD_PING      = 0x01,
    CMD_ECHO      = 0x02,
    CMD_AI_TEXT   = 0x03,
    CMD_AI_STREAM = 0x04,   /* AI 流式分帧回复（原 1002 会溢出为 234） */
    CMD_ERR       = 0x05,   /* 错误码包 */
    CMD_AI_META   = 0x06    /* 回复元信息：意图/置信度/耗时/命中档位 */
} CmdType;

typedef struct MsgHeader {
    uint8_t ver      :4;
    uint8_t encrypt  :1;
    uint8_t compress :1;
    uint8_t reserved :2;
    uint8_t  cmd;
    uint16_t seq;
    uint32_t body_len;
    uint8_t  data[];
} __attribute__((packed)) MsgHeader;

static_assert(sizeof(MsgHeader) == PKT_HDR_BYTES, "MsgHeader must be exactly 8 bytes!");

/* 32 位应用层序号 -> 16 位线上序号 */
#define PKT_SEQ_ON_WIRE(v)  ((uint16_t)((uint32_t)(v) & PKT_SEQ_MASK))

// 计算完整数据包总字节
static inline uint32_t packet_total_size(uint32_t body_len)
{
    return (uint32_t)sizeof(MsgHeader) + body_len;
}

// 主机序转网络大端序
void packet_hton(MsgHeader *hdr);

// 网络大端序转回主机序
void packet_ntoh(MsgHeader *hdr);

/* 主机序下的包头合法性校验：版本号 + 包体上限（parser 与发送侧共用） */
bool packet_hdr_sane(const MsgHeader *hdr);

/* 组一个完整数据包到 out，返回总长度，容量不足/参数非法返回 -1。
 * 服务端发送与客户端组包共用此函数，杜绝两处布局不一致。 */
int packet_build(uint8_t *out, uint32_t cap, uint32_t cmd, uint32_t seq,
                 const void *body, uint32_t body_len);

#ifdef __cplusplus
}
#endif
#endif
