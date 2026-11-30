/**
 * embed
 * 极简文本嵌入：char/word 级 n-gram 哈希袋（hashing trick），输出定长向量。
 *
 * 为什么用哈希袋而不是真词向量：TinyML 侧要求「零词表、零外部依赖、可控体积」。
 * 哈希袋把任意 UTF-8 文本压成 EMB_DIM 维稀疏向量，无需词表文件，
 * 中文按码点（字）取 unigram+bigram，短句检索与意图分类精度在这个量级上够用；
 * 之后可无缝替换成 bge-small-zh int8 的真 384 维向量（只需换 embed.c 内部实现，
 * EMB_DIM 与对外接口不变）。
 */
#ifndef AI_EMBED_H
#define AI_EMBED_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EMB_DIM 64

/* 文本 -> L2 归一化浮点特征。text 按 UTF-8 处理，len 为字节数（不以 NUL 结尾也可）。 */
void emb_extract(const char *text, uint32_t len, float out[EMB_DIM]);

/* 同上，但直接产出 int8 量化向量（值域 [-127,127]，scale 见 EMB_SCALE_X） */
typedef struct {
    int8_t q[EMB_DIM];
    float norm;      /* 量化前的 L2 模长，余弦分母用（量化后模长会变，需带出去） */
} EmbQ;

#define EMB_SCALE_X (1.0f / 127.0f)

void emb_extract_q(const char *text, uint32_t len, EmbQ *v);

/* int8 向量点积（AVX2 可用时编译器会向量化，16 字节一组） */
int32_t emb_dot_q8(const int8_t *a, const int8_t *b);

/* 余弦相似度：一个已归一化浮点查询向量 与 一个库内 int8 向量 */
float emb_cos_f32_q8(const float *q, const EmbQ *v);

#ifdef __cplusplus
}
#endif
#endif
