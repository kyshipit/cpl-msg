/**
 * ai_selftest
 * 不依赖 server 主流程的独立自测：验证 TinyML 推理、向量检索、线程安全内存池、
 * reactor 跨线程回投、推理线程池端到端五块。编译运行方式见 README。
 *   gcc -O2 -std=gnu11 -Isrc -o ai_selftest \
 *       src/tests/ai_selftest.c src/core/log.c src/core/mempool.c \
 *       src/net/reactor.c src/ai/embed.c src/ai/tinyml.c src/ai/kb.c \
 *       src/ai/ai_backend.c src/ai/infer_pool.c -lpthread -lm
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <unistd.h>
#include <stdatomic.h>
#include <stdint.h>

#include "src/core/log.h"
#include "src/core/mempool.h"
#include "src/core/lock.h"
#include "src/net/reactor.h"
#include "src/ai/embed.h"
#include "src/ai/tinyml.h"
#include "src/ai/kb.h"
#include "src/ai/ai_backend.h"
#include "src/ai/infer_pool.h"

static int g_fail = 0;
static void check(const char *name, int ok, const char *detail)
{
    printf("  [%s] %s %s\n", ok ? "PASS" : "FAIL", name, detail ? detail : "");
    if (!ok)
    {
        g_fail++;
    }
}

/* ---------------- 1. mempool 线程安全 ---------------- */
#define MP_THREADS 4
#define MP_ITERS   50000
static Mempool *g_mp = NULL;
static void *mp_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < MP_ITERS; i++)
    {
        void *p = mempool_alloc(g_mp);
        if (p == NULL)
        {
            usleep(10);
            i--;
            continue;
        }
        memset(p, (i & 0xff), MEMPOOL_BLOCK_SIZE);
        mempool_free(g_mp, p);
    }
    return NULL;
}
static void test_mempool(void)
{
    puts("== 1. mempool 多线程一致性 ==");
    g_mp = mempool_create(64);
    check("create shared pool", g_mp != NULL, "");
    pthread_t th[MP_THREADS];
    for (int i = 0; i < MP_THREADS; i++)
    {
        pthread_create(&th[i], NULL, mp_worker, NULL);
    }
    for (int i = 0; i < MP_THREADS; i++)
    {
        pthread_join(th[i], NULL);
    }
    MempoolStat st;
    mempool_get_stat(g_mp, &st);
    printf("    total=%u free=%u alloc=%u freed=%u fail=%u\n",
           st.total, st.free, st.alloc_cnt, st.free_cnt, st.fail_cnt);
    check("no block leaked after 200k alloc/free", st.free == st.total, "free 应回到 total");
    check("alloc==free count", st.alloc_cnt == st.free_cnt, "");
    check("foreign ptr rejected", mempool_owns(g_mp, (const void *)(uintptr_t)0x7fff1234) == false, "外部指针不应属于池");
    mempool_destroy(g_mp);
}

/* ---------------- 2. TinyML 意图分类 ---------------- */
static void test_tinyml(void)
{
    puts("== 2. TinyML int8 意图分类 ==");
    printf("    model_bytes=%u macs=%u classes=%d\n",
           tinyml_model_bytes(), tinyml_macs(), TML_NUM_CLASS);
    struct { const char *q; int expect; } T[] = {
        {"你好",                       0},
        {"在吗",                       0},
        {"你是谁",                     1},
        {"你能做什么",                 1},
        {"现在几点",                   2},
        {"今天星期几",                 2},
        {"算一下12+34",                3},
        {"帮我计算100*5",              3},
        {"什么是内存池",               4},
        {"粘包怎么处理",               4},
        {"再见",                       5},
        {"谢谢了",                     5},
        {"今天心情不错",               6},
        {"讲个笑话",                   6},
    };
    int n = (int)(sizeof(T) / sizeof(T[0]));
    int hit = 0;
    for (int i = 0; i < n; i++)
    {
        TmlResult r;
        tinyml_classify_text(T[i].q, (uint32_t)strlen(T[i].q), &r);
        if (r.cls == T[i].expect)
        {
            hit++;
        }
        else
        {
            printf("    miss: %s -> %s(%.3f) expect %s\n",
                   T[i].q, tinyml_class_name(r.cls), r.top_prob, TML_CLASS_NAME[T[i].expect]);
        }
    }
    printf("    intent accuracy = %d/%d\n", hit, n);
    check("tinyml intent acc >= 13/14", hit >= 13, "");

    /* 与 float 训练结果对齐的稳定性检查：同一输入两次推理结果必须一致 */
    TmlResult a, b;
    tinyml_classify_text("epoll的水平触发和边缘触发区别", 39, &a);
    tinyml_classify_text("epoll的水平触发和边缘触发区别", 39, &b);
    check("inference deterministic", a.cls == b.cls && a.top_prob == b.top_prob, "");
}

/* ---------------- 3. 向量检索 ---------------- */
static void test_kb(void)
{
    puts("== 3. 向量检索 ==");
    KbIndex *kb = kb_global();
    check("kb built", kb != NULL && kb_entry_count(kb) > 0, "");
    printf("    entries=%u dim=%d\n", kb_entry_count(kb), EMB_DIM);
    struct { const char *q; const char *expect; } T[] = {
        {"粘包是什么",              "粘包分包处理"},
        {"epoll边缘触发要怎么做",   "epoll边缘触发"},
        {"内存池怎么实现的",        "内存池原理"},
        {"int8量化是什么意思",      "模型量化"},
        {"慢推理为什么会卡住连接",  "推理线程池"},
    };
    int n = (int)(sizeof(T) / sizeof(T[0]));
    int hit = 0;
    for (int i = 0; i < n; i++)
    {
        const KbHit *h = kb_search_text(kb, T[i].q, (uint32_t)strlen(T[i].q));
        if (h && strstr(h->entry->title, T[i].expect))
        {
            hit++;
            printf("    hit  : %-20s -> %-16s %.3f\n", T[i].q, h->entry->title, h->score);
        }
        else
        {
            printf("    miss : %-20s -> %s\n", T[i].q, h ? h->entry->title : "(no hit)");
        }
    }
    printf("    kb top1 accuracy = %d/%d\n", hit, n);
    check("kb top1 acc >= 4/5", hit >= 4, "");
}

/* ---------------- 4. reactor 跨线程回投 ---------------- */
static Reactor *g_r = NULL;
static pthread_t g_reactor_tid;
static atomic_int g_task_cnt;
static atomic_int g_wrong_tid;
static void task_body(void *ud)
{
    (void)ud;
    if (!pthread_equal(pthread_self(), g_reactor_tid))
    {
        atomic_fetch_add(&g_wrong_tid, 1);
    }
    atomic_fetch_add(&g_task_cnt, 1);
}
static void test_reactor_post(void)
{
    puts("== 4. reactor_post 跨线程回投 ==");
    Reactor *r = calloc(1, sizeof(Reactor));
    check("reactor_init", reactor_init(r) == 0, "");
    check("reactor_run", reactor_run(r) == 0, "");
    g_reactor_tid = r->tid;
    g_r = r;
    int N = 500;
    int post_fail = 0;
    for (int i = 0; i < N; i++)
    {
        if (reactor_post(r, task_body, NULL) != 0)
        {
            post_fail++;
        }
    }
    check("500 posts accepted", post_fail == 0, "");
    for (int i = 0; i < 200 && atomic_load(&g_task_cnt) < N; i++)
    {
        usleep(10 * 1000);
    }
    printf("    delivered=%d wrong_thread=%d pending=%u\n",
           atomic_load(&g_task_cnt), atomic_load(&g_wrong_tid), reactor_pending(r));
    check("all tasks delivered", atomic_load(&g_task_cnt) == N, "");
    check("all tasks ran on reactor thread", atomic_load(&g_wrong_tid) == 0, "");
    reactor_stop(r, false);
    reactor_destroy(r);
    free(r);
}

/* ---------------- 5. 推理线程池端到端 ---------------- */
static atomic_int g_ai_done;
static atomic_int g_ai_wrong_tid;
static int g_ai_last_len = 0;
static void ai_done(InferReq *req, void *ud)
{
    (void)ud;
    if (!pthread_equal(pthread_self(), g_reactor_tid))
    {
        atomic_fetch_add(&g_ai_wrong_tid, 1);
    }
    g_ai_last_len = (int)req->reply.len;
    atomic_fetch_add(&g_ai_done, 1);
    /* 注意：req 由 infer_pool 在本回调返回后统一释放，回调内不得 free */
}
static void *submit_thread(void *arg)
{
    InferPool *pool = (InferPool *)arg;
    const char *QS[] = {"你好", "什么是内存池", "现在几点", "算一下12+34", "再见"};
    for (int i = 0; i < 20; i++)
    {
        const char *q = QS[i % 5];
        InferReq *req = infer_req_new(q, (uint32_t)strlen(q), (uint32_t)i,
                                      (uint32_t)i, 100 + i, (uint64_t)(100 + i), g_r);
        if (req == NULL)
        {
            continue;
        }
        if (infer_pool_submit(pool, req, ai_done, NULL) != 0)
        {
            free(req);
        }
    }
    return NULL;
}
static void test_infer_pool(void)
{
    puts("== 5. 推理线程池 + 回投端到端 ==");
    Reactor *r = calloc(1, sizeof(Reactor));
    reactor_init(r);
    reactor_run(r);
    g_reactor_tid = r->tid;
    g_r = r;

    InferPool *pool = calloc(1, sizeof(InferPool));
    check("pool start", infer_pool_start(pool, 3, 128) == 0, "");

    /* 取消路径：提交后立即取消该 conn，结果不应回投 */
    InferReq *c = infer_req_new("什么是零拷贝", 18, 1, 900, 777, 777, r);
    infer_pool_submit(pool, c, ai_done, NULL);
    infer_pool_cancel_conn(pool, 777);

    pthread_t th[4];
    for (int i = 0; i < 4; i++)
    {
        pthread_create(&th[i], NULL, submit_thread, pool);
    }
    for (int i = 0; i < 4; i++)
    {
        pthread_join(th[i], NULL);
    }
    for (int i = 0; i < 300 && atomic_load(&g_ai_done) < 80; i++)
    {
        usleep(10 * 1000);
    }
    InferStat st;
    infer_pool_stat(pool, &st);
    printf("    submit=%llu done=%llu drop=%llu cancel=%llu timeout=%llu queued=%u\n",
           (unsigned long long)st.submit, (unsigned long long)st.done,
           (unsigned long long)st.drop, (unsigned long long)st.cancel,
           (unsigned long long)st.timeout, st.queued);
    printf("    last reply len=%d\n", g_ai_last_len);
    check("80 requests all delivered back", atomic_load(&g_ai_done) == 80, "");
    check("callbacks ran on reactor thread", atomic_load(&g_ai_wrong_tid) == 0, "");
    check("no queue drop under load", st.drop == 0, "");

    /* 样例输出，肉眼核对回复质量 */
    const char *SHOW[] = {"你好", "你是谁", "现在几点", "算一下12+34", "粘包怎么处理", "今天心情不错"};
    for (int i = 0; i < 6; i++)
    {
        AiReply rep;
        ai_backend_answer(SHOW[i], (uint32_t)strlen(SHOW[i]), 2, &rep);
        printf("    Q: %-16s tier=%-6s intent=%-10s %6uus  A: %s\n",
               SHOW[i], ai_tier_name(rep.tier), tinyml_class_name(rep.intent),
               rep.cost_us, rep.text);
    }

    infer_pool_stop(pool);
    free(pool);
    reactor_stop(r, false);
    reactor_destroy(r);
    free(r);
}

int main(void)
{
    log_set_level(LOG_LEVEL_INFO);
    puts("AI chat server - TinyML selftest");
    test_mempool();
    test_tinyml();
    test_kb();
    test_reactor_post();
    test_infer_pool();
    printf("\nRESULT: %s (fail=%d)\n", g_fail == 0 ? "ALL_CHECKS_PASSED" : "CHECKS_FAILED", g_fail);
    return g_fail == 0 ? 0 : 1;
}
