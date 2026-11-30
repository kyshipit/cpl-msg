/**
 * tinyml实现
 * 全程 int8/int32 乘加，只有 requantize 与 softmax 用 float；
 * 无动态内存分配，栈占用固定，可在推理线程池里并发安全调用（权重只读）。
 */
#include "ai/tinyml.h"
#include <string.h>
#include <math.h>

static inline int8_t sat8(int32_t v)
{
    if (v > 127) return 127;
    if (v < -127) return -127;
    return (int8_t)v;
}

static inline int8_t sat8u(int32_t v)
{
    if (v > 127) return 127;
    if (v < 0) return 0;
    return (int8_t)v;
}

void tinyml_run(const float x[EMB_DIM], TmlResult *out)
{
    int8_t xq[EMB_DIM];
    int8_t hq[TML_HID_DIM];
    int32_t acc[TML_HID_DIM];
    float logits[TML_NUM_CLASS];

    /* 输入量化：x 已 L2 归一化，值域 [-1,1] */
    for (int i = 0; i < EMB_DIM; i++)
    {
        float v = x[i] / TML_SCALE_X;
        xq[i] = sat8((int32_t)(v >= 0.0f ? v + 0.5f : v - 0.5f));
    }

    /* 第一层 dense + relu */
    for (int o = 0; o < TML_HID_DIM; o++)
    {
        const int8_t *w = &TML_W1[o * TML_IN_DIM];
        int32_t s = 0;
        for (int i = 0; i < TML_IN_DIM; i++)
        {
            s += (int32_t)w[i] * (int32_t)xq[i];
        }
        acc[o] = s;
    }
    float in_scale = TML_SCALE_X * TML_SCALE_W1;
    for (int o = 0; o < TML_HID_DIM; o++)
    {
        float real = (float)acc[o] * in_scale + TML_B1[o];
        if (real <= 0.0f)
        {
            hq[o] = 0;                      /* relu：负值直接饱和到 0 */
            continue;
        }
        float v = real / TML_SCALE_H;
        hq[o] = sat8u((int32_t)(v + 0.5f));
    }

    /* 第二层 dense -> logits */
    float h_scale = TML_SCALE_H * TML_SCALE_W2;
    for (int c = 0; c < TML_NUM_CLASS; c++)
    {
        const int8_t *w = &TML_W2[c * TML_HID_DIM];
        int32_t s = 0;
        for (int i = 0; i < TML_HID_DIM; i++)
        {
            s += (int32_t)w[i] * (int32_t)hq[i];
        }
        logits[c] = (float)s * h_scale + TML_B2[c];
    }

    /* softmax（数值稳定版） */
    float mx = logits[0];
    for (int c = 1; c < TML_NUM_CLASS; c++)
    {
        if (logits[c] > mx) mx = logits[c];
    }
    float sum = 0.0f;
    for (int c = 0; c < TML_NUM_CLASS; c++)
    {
        out->prob[c] = expf(logits[c] - mx);
        sum += out->prob[c];
    }
    if (sum <= 0.0f)
    {
        sum = 1.0f;
    }
    out->cls = 0;
    out->top_prob = -1.0f;
    for (int c = 0; c < TML_NUM_CLASS; c++)
    {
        out->prob[c] /= sum;
        if (out->prob[c] > out->top_prob)
        {
            out->top_prob = out->prob[c];
            out->cls = c;
        }
    }
}

void tinyml_classify_text(const char *text, uint32_t len, TmlResult *out)
{
    float x[EMB_DIM];
    emb_extract(text, len, x);
    tinyml_run(x, out);
}

const char *tinyml_class_name(int cls)
{
    if (cls < 0 || cls >= TML_NUM_CLASS)
    {
        return "invalid";
    }
    return TML_CLASS_NAME[cls];
}

uint32_t tinyml_model_bytes(void)
{
    return (uint32_t)(sizeof(TML_W1) + sizeof(TML_B1) + sizeof(TML_W2) + sizeof(TML_B2));
}

uint32_t tinyml_macs(void)
{
    return (uint32_t)(TML_IN_DIM * TML_HID_DIM + TML_HID_DIM * TML_NUM_CLASS);
}
