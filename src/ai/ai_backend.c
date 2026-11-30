/**
 * ai_backend实现
 * 决策顺序：TinyML 意图 -> 若判为知识问答则走向量检索取事实，检索未命中退回模型话术；
 *          规则档负责问候/时间/计算这类确定性强的意图（比模型更准更省）。
 * 无锁：权重与索引只读，会话级状态由调用方（session）持有。
 */
#include "ai/ai_backend.h"
#include "ai/tinyml.h"
#include "ai/kb.h"
#include "ai/embed.h"
#include "core/log.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <time.h>
#include <sys/time.h>

/* 意图枚举，与 model_intent_int8.h 的 TML_CLASS_NAME 顺序严格一致 */
enum {
    I_GREET = 0,
    I_SELF_INTRO,
    I_TIME_ASK,
    I_CALC,
    I_KNOWLEDGE,
    I_FAREWELL,
    I_CHAT
};

static int g_ready = 0;

static uint64_t now_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ull + (uint64_t)tv.tv_usec;
}

int ai_backend_init(void)
{
    if (g_ready)
    {
        return 0;
    }
    KbIndex *kb = kb_global();
    if (!kb)
    {
        LOG_ERROR("ai_backend init fail: kb null");
        return -1;
    }
    /* 预热：让代码页与常量池进 cache，首包不抖 */
    TmlResult tr;
    tinyml_classify_text("预热", 6, &tr);
    float q[EMB_DIM];
    emb_extract("预热", 6, q);
    KbHit hits[KB_MAX_TOPK];
    kb_search(kb, q, 1, hits);

    LOG_INFO("ai_backend ready: model_bytes=%u, macs=%u, kb=%u, classes=%d",
             tinyml_model_bytes(), tinyml_macs(), kb_entry_count(kb), TML_NUM_CLASS);
    g_ready = 1;
    return 0;
}

const char *ai_tier_name(AiTier t)
{
    switch (t)
    {
    case AI_TIER_RULE:    return "rule";
    case AI_TIER_KB:      return "kb";
    case AI_TIER_MODEL:   return "model";
    default:              return "fallback";
    }
}

/* ---- 极简四则求值：规则档，覆盖 calc 意图，避免为算术去跑模型 ---- */
typedef struct { const char *p; int depth; } ExprCtx;

static double parse_expr(ExprCtx *c);

static double parse_atom(ExprCtx *c)
{
    while (*c->p && isspace((unsigned char)*c->p)) c->p++;
    if (*c->p == '(')
    {
        if (c->depth++ > 16) return 0.0;
        c->p++;
        double v = parse_expr(c);
        while (*c->p && isspace((unsigned char)*c->p)) c->p++;
        if (*c->p == ')') c->p++;
        c->depth--;
        return v;
    }
    char *end = NULL;
    double v = strtod(c->p, &end);
    if (end == c->p) return 0.0;
    c->p = end;
    return v;
}

static double parse_mul(ExprCtx *c)
{
    double v = parse_atom(c);
    for (;;)
    {
        while (*c->p && isspace((unsigned char)*c->p)) c->p++;
        if (*c->p == '*') { c->p++; v *= parse_atom(c); }
        else if (*c->p == '/')
        {
            c->p++;
            double d = parse_atom(c);
            v = (d == 0.0) ? 0.0 : v / d;
        }
        else return v;
    }
}

static double parse_expr(ExprCtx *c)
{
    double v = parse_mul(c);
    for (;;)
    {
        while (*c->p && isspace((unsigned char)*c->p)) c->p++;
        if (*c->p == '+') { c->p++; v += parse_mul(c); }
        else if (*c->p == '-') { c->p++; v -= parse_mul(c); }
        else return v;
    }
}

/* 从中文句子里抓出算式子串（支持 + - * / 括号 中文运算符） */
static int extract_expr(const char *s, uint32_t len, char *out, uint32_t osz)
{
    char buf[256];
    uint32_t o = 0;
    int has_digit = 0, has_op = 0;
    uint32_t i = 0;
    while (i < len && o + 2 < sizeof(buf))
    {
        unsigned char c = (unsigned char)s[i];
        if (isdigit(c) || c == '.' || c == '+' || c == '-' || c == '*' || c == '/' || c == '(' || c == ')')
        {
            if (isdigit(c)) has_digit = 1;
            if (c == '+' || c == '-' || c == '*' || c == '/') has_op = 1;
            buf[o++] = (char)c;
            i++;
            continue;
        }
        /* 中文运算符按 UTF-8 三字节匹配 */
        if (i + 2 < len)
        {
            if (!strncmp(s + i, "加", 3) || !strncmp(s + i, "乘", 3) ||
                !strncmp(s + i, "减", 3) || !strncmp(s + i, "除", 3) ||
                !strncmp(s + i, "的", 3) || !strncmp(s + i, "括", 3))
            {
                const char *m = s + i;
                char rep = 0;
                if (!strncmp(m, "加", 3)) rep = '+';
                else if (!strncmp(m, "乘", 3)) rep = '*';
                else if (!strncmp(m, "减", 3)) rep = '-';
                else if (!strncmp(m, "除", 3)) rep = '/';
                if (rep)
                {
                    buf[o++] = rep;
                    has_op = 1;
                    i += 3;
                    continue;
                }
            }
        }
        i++;
    }
    buf[o] = 0;
    if (!has_digit || !has_op || o == 0)
    {
        return 0;
    }
    snprintf(out, osz, "%s", buf);
    return 1;
}

static void fmt_num(char *dst, uint32_t dsz, double v)
{
    if (v == (long long)v && v > -1e15 && v < 1e15)
    {
        snprintf(dst, dsz, "%lld", (long long)v);
    }
    else
    {
        snprintf(dst, dsz, "%.6g", v);
    }
}

/* 规则档：命中返回 1 并写好回复 */
static int rule_tier(const char *msg, uint32_t len, AiReply *out)
{
    char ex[256];
    if (extract_expr(msg, len, ex, sizeof(ex)))
    {
        ExprCtx c = { ex, 0 };
        double v = parse_expr(&c);
        char num[64];
        fmt_num(num, sizeof(num), v);
        snprintf(out->text, sizeof(out->text),
                 "按规则引擎算得 %s = %s（算术题走确定性求值，不经模型，零误差零延迟）", ex, num);
        out->len = (uint32_t)strlen(out->text);
        out->tier = AI_TIER_RULE;
        out->intent = I_CALC;
        out->intent_prob = 1.0f;
        return 1;
    }
    return 0;
}

static void answer_time(AiReply *out)
{
    time_t t = time(NULL);
    struct tm tm_buf;
    localtime_r(&t, &tm_buf);
    static const char *wd[] = {"星期日","星期一","星期二","星期三","星期四","星期五","星期六"};
    snprintf(out->text, sizeof(out->text),
             "服务端当前时间 %04d-%02d-%02d %02d:%02d:%02d %s（进程侧时钟，非模型编造）",
             tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
             tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, wd[tm_buf.tm_wday % 7]);
    out->len = (uint32_t)strlen(out->text);
    out->tier = AI_TIER_RULE;
    out->intent = I_TIME_ASK;
    out->intent_prob = 1.0f;
}

void ai_backend_answer(const char *user_msg, uint32_t len, uint32_t turn, AiReply *out)
{
    if (out == NULL)
        return;
    uint64_t t0 = now_us();
    memset(out, 0, sizeof(*out));
    if (ai_backend_init() != 0)
    {
        snprintf(out->text, sizeof(out->text), "AI后端未就绪，请稍后重试");
        out->len = (uint32_t)strlen(out->text);
        out->tier = AI_TIER_FALLBACK;
        return;
    }
    if (user_msg == NULL || len == 0)
    {
        snprintf(out->text, sizeof(out->text), "收到空消息");
        out->len = (uint32_t)strlen(out->text);
        out->tier = AI_TIER_FALLBACK;
        return;
    }
    /* 超长输入截断，防止日志与回复被撑爆 */
    if (len > 240)
    {
        len = 240;
    }

    if (rule_tier(user_msg, len, out))
    {
        out->cost_us = (uint32_t)(now_us() - t0);
        return;
    }

    TmlResult tr;
    tinyml_classify_text(user_msg, len, &tr);
    out->intent = tr.cls;
    out->intent_prob = tr.top_prob;

    /* 检索优先：意图分类是小模型，边界样本会误判（如「内存池是什么实现的」被判 self_intro）。
     * 只要字面+语义混合打分足够高，就用检索到的事实回答，压过分类误差；
     * 闲聊类要求更高阈值，避免硬凑。 */
    /* 只做一次检索，阈值统一，避免前后两段判据不一致 */
    KbHit h0[KB_MAX_TOPK];
    int n0 = 0;
    float kb_thresh = 0.28f;
    if (tr.cls == I_CHAT)
    {
        kb_thresh = 0.40f;      /* 闲聊要求更高，别硬凑知识条目 */
    }
    if (tr.cls != I_GREET && tr.cls != I_FAREWELL && tr.cls != I_TIME_ASK && tr.cls != I_CALC)
    {
        float q0[EMB_DIM];
        emb_extract(user_msg, len, q0);
        n0 = kb_search_ex(kb_global(), q0, user_msg, len, 3, h0);
        if (n0 > 0 && h0[0].score >= kb_thresh)
        {
            snprintf(out->text, sizeof(out->text), "检索命中【%s】(相似度%.3f)：%s%s%s",
                     h0[0].entry->title, h0[0].score, h0[0].entry->body,
                     n0 > 1 ? " ｜ 相关：" : "",
                     n0 > 1 ? h0[1].entry->title : "");
            out->len = (uint32_t)strlen(out->text);
            out->tier = AI_TIER_KB;
            out->kb_score_x1000 = (int)(h0[0].score * 1000.0f);
            out->cost_us = (uint32_t)(now_us() - t0);
            return;
        }
        n0 = 0;                 /* 未达阈值一律视为没查到，宁可不答也不编造 */
    }

    switch (tr.cls)
    {
    case I_GREET:
        snprintf(out->text, sizeof(out->text),
                 "你好，我是本服务的规则+TinyML混合助手。可以直接问我 epoll、粘包、内存池、量化、向量检索这些实现细节。");
        out->tier = AI_TIER_MODEL;
        break;
    case I_SELF_INTRO:
        snprintf(out->text, sizeof(out->text),
                 "我是跑在服务进程内的 int8 量化意图模型（%u 字节权重、%u 次整数乘加）加上 %u 条向量检索知识库，"
                 "低置信度时自动退回规则档。",
                 tinyml_model_bytes(), tinyml_macs(), kb_entry_count(kb_global()));
        out->tier = AI_TIER_MODEL;
        break;
    case I_TIME_ASK:
        answer_time(out);
        break;
    case I_FAREWELL:
        snprintf(out->text, sizeof(out->text), "好的，会话已记录，随时再来。共完成 %u 轮对话。", turn);
        out->tier = AI_TIER_MODEL;
        break;
    case I_KNOWLEDGE:
    case I_CHAT:
    default:
    {
        /* 上面已检索过一次：命中就返回，走到这里说明未达阈值 */
        if (n0 > 0)
        {
            snprintf(out->text, sizeof(out->text),
                     "检索命中【%s】(相似度%.3f)：%s",
                     h0[0].entry->title, h0[0].score, h0[0].entry->body);
            out->tier = AI_TIER_KB;
            out->kb_score_x1000 = (int)(h0[0].score * 1000.0f);
        }
        else if (tr.cls == I_CHAT)
        {
            snprintf(out->text, sizeof(out->text),
                     "这句我按闲聊处理（置信度%.2f），知识库里没有对应条目，所以不做编造。可以换个技术点问我。",
                     tr.top_prob);
            out->tier = AI_TIER_MODEL;
        }
        else
        {
            snprintf(out->text, sizeof(out->text),
                     "判为技术问答但检索未达阈值(置信度%.2f)，当前知识库共 %u 条，可以让 tools/build_kb.py 扩库。",
                     tr.top_prob, kb_entry_count(kb_global()));
            out->tier = AI_TIER_FALLBACK;
        }
        break;
    }
    }
    out->len = (uint32_t)strlen(out->text);
    if (out->len >= AI_REPLY_MAX)
    {
        out->len = AI_REPLY_MAX - 1;
        out->text[out->len] = 0;
    }
    out->cost_us = (uint32_t)(now_us() - t0);
    LOG_DEBUG("ai answer tier=%s intent=%s prob=%.3f cost_us=%u reply_len=%u",
              ai_tier_name(out->tier), tinyml_class_name(out->intent),
              out->intent_prob, out->cost_us, out->len);
}
