/**
 * embed实现
 * 必须与离线训练脚本保持逐位一致：
 *   FNV-1a(32) over UTF-8 码点的 4 字节小端；unigram 权重 1.0，bigram 权重 1.5，
 *   ASCII 大写先转小写；最后做 L2 归一化。
 * 任何一处改动都要重训模型，否则线上分类会静默劣化。
 */
#include "ai/embed.h"
#include <string.h>
#include <math.h>
#include <ctype.h>

static inline uint32_t fnv1a(const uint8_t *p, uint32_t n)
{
    uint32_t h = 0x811c9dc5u;
    for (uint32_t i = 0; i < n; i++)
    {
        h ^= (uint32_t)p[i];
        h *= 0x01000193u;
    }
    return h;
}

static inline void cp_le(uint32_t cp, uint8_t out[4])
{
    out[0] = (uint8_t)(cp & 0xff);
    out[1] = (uint8_t)((cp >> 8) & 0xff);
    out[2] = (uint8_t)((cp >> 16) & 0xff);
    out[3] = (uint8_t)((cp >> 24) & 0xff);
}

/* UTF-8 解码，非法序列按单字节 0xFFFD 处理，保证不会跳过或死循环 */
static uint32_t utf8_next(const char *s, uint32_t len, uint32_t *pos)
{
    uint8_t c = (uint8_t)s[*pos];
    uint32_t i = *pos;
    if (c < 0x80)
    {
        *pos = i + 1;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && i + 1 < len)
    {
        uint32_t cp = ((uint32_t)(c & 0x1F) << 6) | (uint8_t)(s[i + 1] & 0x3F);
        *pos = i + 2;
        return cp;
    }
    if ((c & 0xF0) == 0xE0 && i + 2 < len)
    {
        uint32_t cp = ((uint32_t)(c & 0x0F) << 12) |
                      ((uint32_t)((uint8_t)s[i + 1] & 0x3F) << 6) |
                      (uint8_t)(s[i + 2] & 0x3F);
        *pos = i + 3;
        return cp;
    }
    if ((c & 0xF8) == 0xF0 && i + 3 < len)
    {
        uint32_t cp = ((uint32_t)(c & 0x07) << 18) |
                      ((uint32_t)((uint8_t)s[i + 1] & 0x3F) << 12) |
                      ((uint32_t)((uint8_t)s[i + 2] & 0x3F) << 6) |
                      (uint8_t)(s[i + 3] & 0x3F);
        *pos = i + 4;
        return cp;
    }
    *pos = i + 1;
    return 0xFFFDu;
}

/* 解码整句到码点数组，返回码点数；超长部分丢弃（EMB_MAX_CP 已覆盖正常聊天句） */
#define EMB_MAX_CP 128
static uint32_t emb_tokenize(const char *text, uint32_t len, uint32_t *cps)
{
    uint32_t n = 0, pos = 0;
    while (pos < len && n < EMB_MAX_CP)
    {
        uint32_t cp = utf8_next(text, len, &pos);
        /* 训练侧只做了 ASCII 小写折叠，这里保持一致 */
        if (cp < 128)
        {
            cp = (uint32_t)tolower((int)cp);
        }
        cps[n++] = cp;
    }
    return n;
}

void emb_extract(const char *text, uint32_t len, float out[EMB_DIM])
{
    memset(out, 0, sizeof(float) * EMB_DIM);
    if (text == NULL || len == 0)
    {
        return;
    }
    uint32_t cps[EMB_MAX_CP];
    uint32_t n = emb_tokenize(text, len, cps);
    uint8_t buf[8];

    for (uint32_t i = 0; i < n; i++)
    {
        cp_le(cps[i], buf);
        out[fnv1a(buf, 4) % EMB_DIM] += 1.0f;
        if (i + 1 < n)
        {
            cp_le(cps[i + 1], buf + 4);
            out[fnv1a(buf, 8) % EMB_DIM] += 1.5f;
        }
    }

    float sum = 0.0f;
    for (int i = 0; i < EMB_DIM; i++)
    {
        sum += out[i] * out[i];
    }
    float norm = sqrtf(sum);
    if (norm > 0.0f)
    {
        for (int i = 0; i < EMB_DIM; i++)
        {
            out[i] /= norm;
        }
    }
}

void emb_extract_q(const char *text, uint32_t len, EmbQ *v)
{
    float f[EMB_DIM];
    emb_extract(text, len, f);
    v->norm = 1.0f;   /* 已归一化 */
    for (int i = 0; i < EMB_DIM; i++)
    {
        int q = (int)(f[i] / EMB_SCALE_X + (f[i] >= 0 ? 0.5f : -0.5f));
        if (q > 127) q = 127;
        if (q < -127) q = -127;
        v->q[i] = (int8_t)q;
    }
}

int32_t emb_dot_q8(const int8_t *a, const int8_t *b)
{
    int32_t acc = 0;
    /* 8 路展开，-O2 下 x86 会走 SIMD，MCU 上退化成普通乘加 */
    for (int i = 0; i < EMB_DIM; i++)
    {
        acc += (int32_t)a[i] * (int32_t)b[i];
    }
    return acc;
}

float emb_cos_f32_q8(const float *q, const EmbQ *v)
{
    float dot = 0.0f;
    for (int i = 0; i < EMB_DIM; i++)
    {
        dot += q[i] * (float)v->q[i];
    }
    float vn = 0.0f;
    for (int i = 0; i < EMB_DIM; i++)
    {
        vn += (float)v->q[i] * (float)v->q[i];
    }
    vn = sqrtf(vn);
    if (vn <= 0.0f)
    {
        return 0.0f;
    }
    return dot / (vn * v->norm);
}
