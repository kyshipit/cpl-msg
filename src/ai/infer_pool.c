/**
 * infer_pool实现
 * 单锁 + 条件变量的有界队列。临界区里只碰链表，模型推理在锁外执行。
 * 结果通过 reactor_post 回投，保证 fd 写操作只发生在它的 reactor 线程。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ai/infer_pool.h"
#include "core/log.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>

static uint64_t ip_now_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ull + (uint64_t)tv.tv_usec;
}

/* 从全量链表摘除一个节点（调用方持锁） */
static void ip_unlink_all(InferPool *p, InferReq *req)
{
    InferReq *prev = NULL;
    for (InferReq *it = p->all_head; it != NULL; prev = it, it = it->next_all)
    {
        if (it == req)
        {
            if (prev) prev->next_all = req->next_all;
            else      p->all_head = req->next_all;
            req->next_all = NULL;
            return;
        }
    }
}

static void ip_push(InferPool *p, InferReq *req)
{
    req->next = NULL;
    if (p->tail) p->tail->next = req;
    else         p->head = req;
    p->tail = req;
    p->count++;
}

static InferReq *ip_pop(InferPool *p)
{
    InferReq *req = p->head;
    if (!req)
    {
        return NULL;
    }
    p->head = req->next;
    if (!p->head)
    {
        p->tail = NULL;
    }
    req->next = NULL;
    p->count--;
    return req;
}

void infer_req_free(InferReq *req)
{
    free(req);
}

InferReq *infer_req_new(const char *body, uint32_t len, uint32_t turn,
                        uint32_t seq, int fd, uint64_t conn_id, Reactor *owner)
{
    InferReq *req = calloc(1, sizeof(InferReq));
    if (!req)
    {
        LOG_ERROR("infer_req_new oom");
        return NULL;
    }
    uint32_t n = len;
    if (n >= INFER_QUERY_MAX)
    {
        n = INFER_QUERY_MAX - 1;   /* 截断并保留结束符，越界写是原实现的隐患 */
    }
    memcpy(req->query, body, n);
    req->query[n] = 0;
    req->qlen = n;
    req->turn = turn;
    req->seq = seq;
    req->fd = fd;
    req->conn_id = conn_id;
    req->owner = owner;
    req->enqueue_us = ip_now_us();
    atomic_store(&req->cancelled, false);
    return req;
}

/* 回投任务体：一定在连接所属 reactor 线程里执行 */
static void ip_deliver_task(void *ud)
{
    InferReq *req = (InferReq *)ud;
    InferDoneFn cb = req->done_cb;
    void *cb_ud = req->done_ud;
    if (cb)
    {
        cb(req, cb_ud);
    }
    infer_req_free(req);
}

static void *ip_worker(void *arg)
{
    InferPool *p = (InferPool *)arg;
    for (;;)
    {
        MTX_LOCK(&p->mtx);
        InferReq *req = ip_pop(p);
        if (req == NULL)
        {
            if (!atomic_load(&p->running))
            {
                MTX_UNLOCK(&p->mtx);
                return NULL;
            }
            pthread_cond_wait(&p->cv, &p->mtx);
            MTX_UNLOCK(&p->mtx);
            continue;
        }
        MTX_UNLOCK(&p->mtx);

        uint64_t waited = ip_now_us() - req->enqueue_us;
        if (waited > INFER_TIMEOUT_US)
        {
            atomic_fetch_add_explicit(&p->timeout_cnt, 1, memory_order_relaxed);
            snprintf(req->reply.text, sizeof(req->reply.text),
                     "推理排队超时(%ums)，已降级，请重试或简化问题", (unsigned)(waited / 1000));
            req->reply.len = (uint32_t)strlen(req->reply.text);
            req->reply.tier = AI_TIER_FALLBACK;
        }
        else
        {
            /* 真正的模型 + 检索，跑在推理线程，绝不阻塞 reactor */
            ai_backend_answer(req->query, req->qlen, req->turn, &req->reply);
        }

        MTX_LOCK(&p->mtx);
        bool cancelled = atomic_load(&req->cancelled);
        ip_unlink_all(p, req);
        MTX_UNLOCK(&p->mtx);

        if (cancelled)
        {
            atomic_fetch_add_explicit(&p->cancel_cnt, 1, memory_order_relaxed);
            infer_req_free(req);
            continue;
        }

        /* 回投：把发送交回 reactor 线程 */
        if (reactor_post(req->owner, ip_deliver_task, req) != 0)
        {
            LOG_WARN("infer result dropped: owner reactor stopped, fd=%d", req->fd);
            atomic_fetch_add_explicit(&p->drop_cnt, 1, memory_order_relaxed);
            infer_req_free(req);
            continue;
        }
        atomic_fetch_add_explicit(&p->done_cnt, 1, memory_order_relaxed);
    }
}

int infer_pool_start(InferPool *p, uint32_t nthreads, uint32_t max_queue)
{
    if (p == NULL)
    {
        return -1;
    }
    if (nthreads == 0) nthreads = 2;
    if (nthreads > INFER_MAX_THREADS) nthreads = INFER_MAX_THREADS;
    if (max_queue == 0) max_queue = 256;

    memset(p, 0, sizeof(*p));
    mtx_init(&p->mtx);
    pthread_cond_init(&p->cv, NULL);
    p->nthreads = nthreads;
    p->max_queue = max_queue;
    atomic_store(&p->running, true);

    for (uint32_t i = 0; i < nthreads; i++)
    {
        int ret = pthread_create(&p->th[i], NULL, ip_worker, p);
        if (ret != 0)
        {
            LOG_ERROR("infer_pool pthread_create fail i=%u ret=%d", i, ret);
            p->nthreads = i;
            atomic_store(&p->running, false);
            pthread_cond_broadcast(&p->cv);
            for (uint32_t j = 0; j < i; j++)
            {
                pthread_join(p->th[j], NULL);
            }
            return -1;
        }
    }
    LOG_INFO("infer_pool started, threads=%u, max_queue=%u", nthreads, max_queue);
    return 0;
}

int infer_pool_submit(InferPool *p, InferReq *req, InferDoneFn cb, void *ud)
{
    if (p == NULL || req == NULL || cb == NULL || !atomic_load(&p->running))
    {
        return -1;
    }
    MTX_LOCK(&p->mtx);
    if (p->count >= p->max_queue)
    {
        MTX_UNLOCK(&p->mtx);
        atomic_fetch_add_explicit(&p->drop_cnt, 1, memory_order_relaxed);
        LOG_WARN("infer queue full (%u), reject fd=%d", p->count, req->fd);
        return -1;
    }
    req->done_cb = cb;
    req->done_ud = ud;
    ip_push(p, req);
    req->next_all = p->all_head;
    p->all_head = req;
    MTX_UNLOCK(&p->mtx);

    atomic_fetch_add_explicit(&p->submit_cnt, 1, memory_order_relaxed);
    pthread_cond_signal(&p->cv);
    return 0;
}

void infer_pool_cancel_conn(InferPool *p, uint64_t conn_id)
{
    if (p == NULL || conn_id == 0)
    {
        return;
    }
    MTX_LOCK(&p->mtx);
    for (InferReq *it = p->all_head; it != NULL; it = it->next_all)
    {
        if (it->conn_id == conn_id)
        {
            atomic_store(&it->cancelled, true);
        }
    }
    MTX_UNLOCK(&p->mtx);
}

void infer_pool_stop(InferPool *p)
{
    if (p == NULL || p->destroyed)
    {
        return;
    }
    atomic_store(&p->running, false);
    pthread_mutex_lock(&p->mtx);
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mtx);
    for (uint32_t i = 0; i < p->nthreads; i++)
    {
        pthread_join(p->th[i], NULL);
    }
    /* 排空未处理请求，避免内存泄漏 */
    pthread_mutex_lock(&p->mtx);
    InferReq *r = p->head;
    p->head = p->tail = NULL;
    p->count = 0;
    p->all_head = NULL;
    pthread_mutex_unlock(&p->mtx);
    while (r)
    {
        InferReq *nx = r->next;
        free(r);
        r = nx;
    }
    mtx_destroy(&p->mtx);
    pthread_cond_destroy(&p->cv);
    p->destroyed = true;
    LOG_INFO("infer_pool stopped");
}

void infer_pool_stat(InferPool *p, InferStat *st)
{
    if (!p || !st)
    {
        return;
    }
    memset(st, 0, sizeof(*st));
    st->submit = atomic_load(&p->submit_cnt);
    st->done = atomic_load(&p->done_cnt);
    st->drop = atomic_load(&p->drop_cnt);
    st->cancel = atomic_load(&p->cancel_cnt);
    st->timeout = atomic_load(&p->timeout_cnt);
    MTX_LOCK(&p->mtx);
    st->queued = p->count;
    MTX_UNLOCK(&p->mtx);
}
