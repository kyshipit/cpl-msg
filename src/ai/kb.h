/**
 * kb
 * 最小可用向量检索：int8 哈希袋向量 + 余弦相似度 + top-k。
 * 目标是先把「检索增强」这条链路打通并跑通延迟预算，规模上去后按 README
 * 换 flat-SIMD 或 hnsw，接口 kb_search() 不变。
 */
#ifndef AI_KB_H
#define AI_KB_H

#include <stdint.h>
#include <stdbool.h>
#include "ai/embed.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KB_MAX_ENTRIES 4096
#define KB_MAX_TOPK    5
/* 命中阈值：低于该余弦相似度视为没查到，走模型/规则兜底，不硬凑答案 */
#define KB_HIT_THRESH  0.18f

#define KB_CP_SET 96
typedef struct KbEntry {
    char     id[16];
    char     title[64];
    char     body[256];
    EmbQ     vec;
    /* 码点集合：中文短句上纯余弦容易被同义结构干扰，
     * 叠加「查询字符在条目中的包含度」后 top1 判别力明显提升 */
    uint32_t cps[KB_CP_SET];
    uint32_t cp_cnt;
    /* 二元组（相邻两字/两字母）与标题集合：中文短查询上比纯 unigram 更能区分 */
    uint32_t bigs[KB_CP_SET];
    uint32_t big_cnt;
    uint32_t tcps[48];
    uint32_t tcnt;
} KbEntry;

typedef struct KbHit {
    const KbEntry *entry;
    float score;
} KbHit;

typedef struct KbIndex {
    KbEntry *entries;      /* 连续数组，检索时顺序扫描，cache 友好 */
    uint32_t count;
    uint32_t capacity;
} KbIndex;

/* 用内置种子语料建索引（静态内存，无分配） */
KbIndex *kb_global(void);

/* 自行建索引 */
KbIndex *kb_create(uint32_t capacity);
void kb_destroy(KbIndex *idx);
int kb_add(KbIndex *idx, const char *id, const char *title, const char *body);

/* 检索：q 为 L2 归一化查询向量，纯向量打分 */
int kb_search(const KbIndex *idx, const float q[EMB_DIM], int topk, KbHit hits[KB_MAX_TOPK]);

/* 混合检索：score = 0.55*cosine + 0.45*containment（qtext 为空时退化为纯向量） */
int kb_search_ex(const KbIndex *idx, const float q[EMB_DIM],
                 const char *qtext, uint32_t qlen, int topk, KbHit hits[KB_MAX_TOPK]);

/* 一步检索：原始文本 -> top1 命中，返回 NULL 表示未命中阈值 */
const KbHit *kb_search_text(const KbIndex *idx, const char *text, uint32_t len);

uint32_t kb_entry_count(const KbIndex *idx);

#ifdef __cplusplus
}
#endif
#endif
