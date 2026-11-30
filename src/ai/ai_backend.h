/**
 * ai_backend
 * 能力档位抽象：R0 规则 / R1 向量检索 / R2 本地 TinyML 推理，统一入口。
 * 任何一档失败都能降级到下一档，保证服务不因模型问题整体不可用。
 */
#ifndef AI_BACKEND_H
#define AI_BACKEND_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 回复缓冲上限：与 PKT_MAX_BODY_LEN 对齐，发送侧不再出现静默截断 */
#define AI_REPLY_MAX 1800

typedef enum {
    AI_TIER_RULE = 0,       /* 关键词/规则命中 */
    AI_TIER_KB,             /* 向量检索命中 */
    AI_TIER_MODEL,          /* TinyML 意图分类驱动 */
    AI_TIER_FALLBACK,       /* 兜底话术 */
} AiTier;

typedef struct {
    char     text[AI_REPLY_MAX];
    uint32_t len;
    int      intent;        /* 意图类别下标 */
    float    intent_prob;
    AiTier   tier;
    uint32_t cost_us;       /* 本次推理耗时，用于延迟观测 */
    int      kb_score_x1000;/* 检索相似度 * 1000，未命中为 0 */
} AiReply;

/* 初始化后端（建索引、预热模型），返回 0 成功 */
int ai_backend_init(void);

/* 生成回复。turn 是当前会话轮数，用于让回复带上上下文感知。 */
void ai_backend_answer(const char *user_msg, uint32_t len, uint32_t turn, AiReply *out);

const char *ai_tier_name(AiTier t);

#ifdef __cplusplus
}
#endif
#endif
