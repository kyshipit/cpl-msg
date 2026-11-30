/**
 * packet实现（对齐版）
 *
 * 原工程只给了 packet.h 的声明，未给实现；本文件补齐并与 8 字节头布局严格对应。
 * 标志字节的线上位序在此固定：bit0-3 = ver, bit4 = encrypt, bit5 = compress, bit6-7 = reserved。
 * 之所以手工拼这 1 个字节而不是依赖位域内存布局，是因为位域的位序由编译器/端序决定，
 * 换成大端主机或别的编译器时，直接 memcpy 位域会产生不兼容的线格式。
 */
#include "protocol/packet.h"
#include <string.h>
#include <arpa/inet.h>

void packet_hton(MsgHeader *hdr)
{
    if (hdr == NULL)
        return;
    /* 先读出逻辑字段（主机序位域视图），再按固定位序写回线上字节 */
    uint8_t ver      = (uint8_t)(hdr->ver & 0x0Fu);
    uint8_t encrypt  = (uint8_t)(hdr->encrypt & 0x01u);
    uint8_t compress = (uint8_t)(hdr->compress & 0x01u);
    uint8_t reserved = (uint8_t)(hdr->reserved & 0x03u);
    uint8_t flags = (uint8_t)(ver | (encrypt << 4) | (compress << 5) | (reserved << 6));

    uint16_t seq      = hdr->seq;
    uint32_t body_len = hdr->body_len;

    uint8_t *p = (uint8_t *)hdr;
    p[0] = flags;
    p[1] = (uint8_t)(hdr->cmd & 0xFFu);
    uint16_t seq_n = htons(seq);
    uint32_t len_n = htonl(body_len);
    memcpy(p + 2, &seq_n, sizeof(seq_n));
    memcpy(p + 4, &len_n, sizeof(len_n));
}

void packet_ntoh(MsgHeader *hdr)
{
    if (hdr == NULL)
        return;
    const uint8_t *p = (const uint8_t *)hdr;
    uint8_t flags = p[0];

    uint16_t seq_n;
    uint32_t len_n;
    memcpy(&seq_n, p + 2, sizeof(seq_n));
    memcpy(&len_n, p + 4, sizeof(len_n));

    hdr->ver      = (uint8_t)(flags & 0x0Fu);
    hdr->encrypt  = (uint8_t)((flags >> 4) & 0x01u);
    hdr->compress = (uint8_t)((flags >> 5) & 0x01u);
    hdr->reserved = (uint8_t)((flags >> 6) & 0x03u);
    hdr->cmd      = p[1];
    hdr->seq      = ntohs(seq_n);
    hdr->body_len = ntohl(len_n);
}

bool packet_hdr_sane(const MsgHeader *hdr)
{
    if (hdr == NULL)
        return false;
    if (hdr->ver != PKT_PROTO_VER)
        return false;
    if (hdr->body_len > PKT_MAX_BODY_LEN)
        return false;
    return true;
}

int packet_build(uint8_t *out, uint32_t cap, uint32_t cmd, uint32_t seq,
                 const void *body, uint32_t body_len)
{
    if (out == NULL)
        return -1;
    if (body_len > PKT_MAX_BODY_LEN)
        return -1;
    if (body == NULL && body_len > 0)
        return -1;
    uint32_t total = packet_total_size(body_len);
    if (total > cap)
        return -1;

    MsgHeader *hdr = (MsgHeader *)out;
    memset(hdr, 0, sizeof(*hdr));
    hdr->ver      = PKT_PROTO_VER;
    hdr->encrypt  = 0;
    hdr->compress = 0;
    hdr->reserved = 0;
    hdr->cmd      = (uint8_t)(cmd & 0xFFu);
    hdr->seq      = PKT_SEQ_ON_WIRE(seq);
    hdr->body_len = body_len;
    packet_hton(hdr);
    if (body != NULL && body_len > 0)
        memcpy(out + PKT_HDR_BYTES, body, body_len);
    return (int)total;
}
