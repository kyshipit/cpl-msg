/**
 * kb实现
 * 建索引时对每条语料跑一次 emb_extract_q（O(维度)），
 * 检索时 O(N*D) 全扫，12~4096 条这个量级下单次 <10us，不需要近似索引。
 */
#include "ai/kb.h"
#include "core/log.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* 种子语料：与本项目模块一一对应，作为最小可验证的检索库。
 * 生产环境由 tools/build_kb.py 从文档离线导出，见 README。 */
static const struct {
    const char *id;
    const char *title;
    const char *body;
} SEED[] = {
{"k01","TCP三次握手","客户端发SYN，服务端回SYN加ACK，客户端再发ACK，三次握手之后连接进入ESTABLISHED，同时同步了双方初始序号"},
{"k02","epoll边缘触发","EPOLLET边缘触发只在就绪状态变化时通知一次，必须循环读写直到返回EAGAIN，并配合非阻塞fd，否则会漏事件"},
{"k03","内存池原理","内存池预先分配若干固定大小块并用空闲链表管理，分配释放只改链表指针，避免频繁malloc造成碎片和耗时抖动"},
{"k04","reactor模式","reactor用epoll等待事件就绪，再把可读可写事件分派给注册的回调，单线程即可管理大量并发连接"},
{"k05","粘包分包处理","TCP是字节流没有消息边界，用定长包头里的body_len做流式状态机解析，先收满包头再收满包体即可解决粘包分包"},
{"k06","向量检索","把文本嵌入成向量后按余弦相似度检索，万级规模用暴力flat检索加SIMD加速就够，百万级再上IVF或HNSW近似索引"},
{"k07","模型量化","量化把float32权重映射到int8定点数，推理用整型乘加累加再按scale反量化，模型体积和推理延迟都能明显下降"},
{"k08","进程线程区别","进程是资源分配的最小单位拥有独立地址空间，线程是CPU调度的最小单位共享进程地址空间，跨线程访问共享数据必须加锁"},
{"k09","master worker模型","master线程只负责accept新连接，按轮询分发给多个worker线程各自的reactor处理IO，从而利用多核并行"},
{"k10","零拷贝","零拷贝减少数据在内核态与用户态之间的复制次数，常见手段有sendfile、mmap以及读写分离缓冲区"},
{"k11","内存序与原子","普通自增在多线程下会丢更新，跨线程计数器要用原子操作或互斥锁保护，否则在线连接数会和真实值不一致"},
{"k12","推理线程池","耗时推理不能放在reactor线程里同步做，应投递到独立推理线程池，算完再把结果回投到该连接所属reactor线程发送"},
{"k13","AI回复长度","服务端回复受包体上限约束，超过单包上限时应拆成多帧流式下发，帧头带offset和final标志由客户端重组"},
{"k14","优雅退出","进程收到SIGTERM后应先停止accept，再给存量连接排空时间，最后停worker线程并释放会话与内存池，避免半包"},
};
#define SEED_CNT ((int)(sizeof(SEED) / sizeof(SEED[0])))

struct KbIndexIntern {
    KbIndex self;
};

KbIndex *kb_create(uint32_t capacity)
{
    if (capacity == 0 || capacity > KB_MAX_ENTRIES)
    {
        capacity = KB_MAX_ENTRIES;
    }
    KbIndex *idx = calloc(1, sizeof(KbIndex));
    if (!idx)
    {
        return NULL;
    }
    idx->entries = calloc(capacity, sizeof(KbEntry));
    if (!idx->entries)
    {
        free(idx);
        return NULL;
    }
    idx->capacity = capacity;
    return idx;
}

void kb_destroy(KbIndex *idx)
{
    if (!idx)
    {
        return;
    }
    free(idx->entries);
    free(idx);
}

static void kb_fill_cpset(KbEntry *e, const char *text, uint32_t len);

int kb_add(KbIndex *idx, const char *id, const char *title, const char *body)
{
    if (!idx || idx->count >= idx->capacity)
    {
        LOG_WARN("kb_add rejected: index full or null");
        return -1;
    }
    KbEntry *e = &idx->entries[idx->count];
    snprintf(e->id, sizeof(e->id), "%s", id ? id : "na");
    snprintf(e->title, sizeof(e->title), "%s", title ? title : "");
    snprintf(e->body, sizeof(e->body), "%s", body ? body : "");

    /* title 权重更高：拼两次让标题词在哈希袋里占更大比重 */
    char merged[512];
    int n = snprintf(merged, sizeof(merged), "%s%s%s", title ? title : "", title ? title : "", body ? body : "");
    emb_extract_q(merged, (uint32_t)(n > 0 ? n : 0), &e->vec);
    kb_fill_cpset(e, merged, (uint32_t)(n > 0 ? n : 0));
    idx->count++;
    return 0;
}

/* UTF-8 解码取码点，写入去重集合（与 embed.c 同一解码规则） */
static uint32_t kb_utf8(const char *s, uint32_t len, uint32_t *pos)
{
    uint8_t c = (uint8_t)s[*pos];
    uint32_t i = *pos;
    if (c < 0x80) { *pos = i + 1; return c; }
    if ((c & 0xE0) == 0xC0 && i + 1 < len) { *pos = i + 2; return ((uint32_t)(c & 0x1F) << 6) | (uint8_t)(s[i + 1] & 0x3F); }
    if ((c & 0xF0) == 0xE0 && i + 2 < len) { *pos = i + 3; return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)((uint8_t)s[i + 1] & 0x3F) << 6) | (uint8_t)(s[i + 2] & 0x3F); }
    if ((c & 0xF8) == 0xF0 && i + 3 < len) { *pos = i + 4; return ((uint32_t)(c & 0x07) << 18) | ((uint32_t)((uint8_t)s[i + 1] & 0x3F) << 12) | ((uint32_t)((uint8_t)s[i + 2] & 0x3F) << 6) | (uint8_t)(s[i + 3] & 0x3F); }
    *pos = i + 1;
    return 0xFFFDu;
}

#include <ctype.h>

static uint32_t kb_fnv(const uint8_t *p, uint32_t n)
{
    uint32_t h = 0x811c9dc5u;
    for (uint32_t i = 0; i < n; i++)
    {
        h ^= p[i];
        h *= 0x01000193u;
    }
    return h;
}

static uint32_t kb_cp_hash(uint32_t a)
{
    uint8_t b[4];
    b[0] = (uint8_t)a; b[1] = (uint8_t)(a >> 8); b[2] = (uint8_t)(a >> 16); b[3] = (uint8_t)(a >> 24);
    return kb_fnv(b, 4);
}

static uint32_t kb_big_hash(uint32_t a, uint32_t b)
{
    uint8_t x[8];
    x[0]=(uint8_t)a; x[1]=(uint8_t)(a>>8); x[2]=(uint8_t)(a>>16); x[3]=(uint8_t)(a>>24);
    x[4]=(uint8_t)b; x[5]=(uint8_t)(b>>8); x[6]=(uint8_t)(b>>16); x[7]=(uint8_t)(b>>24);
    return kb_fnv(x, 8);
}

static int kb_norm(uint32_t cp)
{
    if (cp < 128)
    {
        if (!isalnum((int)cp)) return -1;      /* ASCII 标点空白不进集合 */
        return tolower((int)cp);
    }
    return (int)cp;
}

/* 把文本解析成码点数组，返回个数 */
static uint32_t kb_tokenize(const char *text, uint32_t len, uint32_t *cps, uint32_t cap)
{
    uint32_t n = 0, pos = 0;
    while (pos < len && n < cap)
    {
        int c = kb_norm(kb_utf8(text, len, &pos));
        if (c >= 0)
        {
            cps[n++] = (uint32_t)c;
        }
    }
    return n;
}

#define KB_RAW_CP 160
static void kb_push_u32(uint32_t *set, uint32_t *cnt, uint32_t cap, uint32_t v)
{
    if (*cnt >= cap) return;
    for (uint32_t k = 0; k < *cnt; k++)
    {
        if (set[k] == v) return;
    }
    set[(*cnt)++] = v;
}

static void kb_fill_cpset(KbEntry *e, const char *text, uint32_t len)
{
    uint32_t raw[KB_RAW_CP];
    uint32_t n = kb_tokenize(text, len, raw, KB_RAW_CP);
    e->cp_cnt = 0;
    e->big_cnt = 0;
    for (uint32_t i = 0; i < n; i++)
    {
        kb_push_u32(e->cps, &e->cp_cnt, KB_CP_SET, kb_cp_hash(raw[i]));
        if (i + 1 < n)
        {
            kb_push_u32(e->bigs, &e->big_cnt, KB_CP_SET, kb_big_hash(raw[i], raw[i + 1]));
        }
    }
    /* 标题单独建集合：命中标题的条目应该显著优先于只命中正文的条目 */
    e->tcnt = 0;
    uint32_t tr[64];
    uint32_t tn = kb_tokenize(e->title, (uint32_t)strlen(e->title), tr, 64);
    for (uint32_t i = 0; i < tn; i++)
    {
        kb_push_u32(e->tcps, &e->tcnt, 48, kb_cp_hash(tr[i]));
    }
}

/* 包含度：查询侧特征有多少落在条目特征集合里（分母用查询侧，长文档不被惩罚） */
static float kb_contain(const uint32_t *q, uint32_t qn, const uint32_t *set, uint32_t sn)
{
    if (qn == 0 || sn == 0)
    {
        return 0.0f;
    }
    uint32_t hit = 0;
    for (uint32_t i = 0; i < qn; i++)
    {
        for (uint32_t k = 0; k < sn; k++)
        {
            if (set[k] == q[i]) { hit++; break; }
        }
    }
    return (float)hit / (float)qn;
}

typedef struct {
    uint32_t uni[KB_CP_SET];
    uint32_t uni_cnt;
    uint32_t big[KB_CP_SET];
    uint32_t big_cnt;
} KbQSet;

static void kb_query_set(const char *text, uint32_t len, KbQSet *qs)
{
    uint32_t raw[KB_RAW_CP];
    uint32_t n = kb_tokenize(text, len, raw, KB_RAW_CP);
    qs->uni_cnt = 0;
    qs->big_cnt = 0;
    for (uint32_t i = 0; i < n; i++)
    {
        kb_push_u32(qs->uni, &qs->uni_cnt, KB_CP_SET, kb_cp_hash(raw[i]));
        if (i + 1 < n)
        {
            kb_push_u32(qs->big, &qs->big_cnt, KB_CP_SET, kb_big_hash(raw[i], raw[i + 1]));
        }
    }
}

static KbIndex *g_kb = NULL;

KbIndex *kb_global(void)
{
    if (g_kb != NULL)
    {
        return g_kb;
    }
    g_kb = kb_create(SEED_CNT + 64);
    if (!g_kb)
    {
        LOG_ERROR("kb_global create fail");
        return NULL;
    }
    for (int i = 0; i < SEED_CNT; i++)
    {
        kb_add(g_kb, SEED[i].id, SEED[i].title, SEED[i].body);
    }
    LOG_INFO("kb index ready, entries=%u, dim=%d", g_kb->count, EMB_DIM);
    return g_kb;
}

uint32_t kb_entry_count(const KbIndex *idx)
{
    return idx ? idx->count : 0;
}

int kb_search_ex(const KbIndex *idx, const float q[EMB_DIM],
                 const char *qtext, uint32_t qlen, int topk, KbHit hits[KB_MAX_TOPK])
{
    KbQSet qs;
    memset(&qs, 0, sizeof(qs));
    if (qtext != NULL && qlen > 0)
    {
        kb_query_set(qtext, qlen, &qs);
    }
    if (!idx || idx->count == 0 || topk <= 0)
    {
        return 0;
    }
    if (topk > KB_MAX_TOPK)
    {
        topk = KB_MAX_TOPK;
    }
    float best[KB_MAX_TOPK];
    const KbEntry *be[KB_MAX_TOPK];
    for (int i = 0; i < topk; i++)
    {
        best[i] = -1.0f;
        be[i] = NULL;
    }

    for (uint32_t i = 0; i < idx->count; i++)
    {
        const KbEntry *e = &idx->entries[i];
        float cos = emb_cos_f32_q8(q, &e->vec);
        /* 混合打分：向量语义 + 字面命中 + 标题加权。
         * 纯向量在这个尺度上会把「内存池」和「内存序」判成近邻，加字面项后能分开 */
        float cu = kb_contain(qs.uni, qs.uni_cnt, e->cps, e->cp_cnt);
        float cb = kb_contain(qs.big, qs.big_cnt, e->bigs, e->big_cnt);
        float ct = kb_contain(qs.uni, qs.uni_cnt, e->tcps, e->tcnt);
        float sc = 0.35f * cos + 0.25f * cu + 0.20f * cb + 0.20f * ct;
        for (int k = 0; k < topk; k++)
        {
            if (sc > best[k])
            {
                for (int m = topk - 1; m > k; m--)
                {
                    best[m] = best[m - 1];
                    be[m] = be[m - 1];
                }
                best[k] = sc;
                be[k] = e;
                break;
            }
        }
    }

    int out = 0;
    for (int k = 0; k < topk; k++)
    {
        if (be[k] == NULL || best[k] < KB_HIT_THRESH)
        {
            break;
        }
        hits[out].entry = be[k];
        hits[out].score = best[k];
        out++;
    }
    return out;
}

int kb_search(const KbIndex *idx, const float q[EMB_DIM], int topk, KbHit hits[KB_MAX_TOPK])
{
    if (!idx || idx->count == 0 || topk <= 0)
    {
        return 0;
    }
    if (topk > KB_MAX_TOPK)
    {
        topk = KB_MAX_TOPK;
    }
    float best[KB_MAX_TOPK];
    const KbEntry *be[KB_MAX_TOPK];
    for (int i = 0; i < topk; i++)
    {
        best[i] = -1.0f;
        be[i] = NULL;
    }

    for (uint32_t i = 0; i < idx->count; i++)
    {
        const KbEntry *e = &idx->entries[i];
        float sc = emb_cos_f32_q8(q, &e->vec);   /* 纯向量打分 */
        for (int k = 0; k < topk; k++)
        {
            if (sc > best[k])
            {
                for (int m = topk - 1; m > k; m--)
                {
                    best[m] = best[m - 1];
                    be[m] = be[m - 1];
                }
                best[k] = sc;
                be[k] = e;
                break;
            }
        }
    }

    int out = 0;
    for (int k = 0; k < topk; k++)
    {
        if (be[k] == NULL || best[k] < KB_HIT_THRESH)
        {
            break;
        }
        hits[out].entry = be[k];
        hits[out].score = best[k];
        out++;
    }
    return out;
}

const KbHit *kb_search_text(const KbIndex *idx, const char *text, uint32_t len)
{
    static __thread KbHit hits[KB_MAX_TOPK];
    float q[EMB_DIM];
    emb_extract(text, len, q);
    int n = kb_search_ex(idx, q, text, len, KB_MAX_TOPK, hits);
    return n > 0 ? &hits[0] : NULL;
}
