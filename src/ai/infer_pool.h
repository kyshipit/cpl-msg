/**
 * infer_pool
 * 推理线程池：把「embedding + 检索 + 模型前向」这类几十微秒到毫秒级的活
 * 从 reactor 线程挪出去，算完再回投到连接所属 reactor 线程发包。
 * 这是修复问题 2（handler 同步推理拖死整个 EPOLLET reactor）的核心件。
 */
#ifndef AI_INFER_POOL_H
#define AI_INFER_POOL_H

#include <stdint.h>
#include <stdbool.h>
#include "core/lock.h"
#include "ai/ai_backend.h"
#include "net/reactor.h"

#ifdef __cplusplus
extern "C" {
#endif

#define INFER_MAX_THREADS 8
#define INFER_QUERY_MAX   256
/* 单请求最长排队时间，超时直接回降级话术，不无限占用队列 */
#define INFER_TIMEOUT_US  5000000ull

typedef struct InferPool InferPool;

typedef struct InferReq {
    /* 请求快照：reactor 线程的 body 缓冲随时会被复用或归还内存池，必须拷贝 */
    char      query[INFER_QUERY_MAX];
    uint32_t  qlen;
    uint32_t  turn;
    uint32_t  seq;
    int       fd;
    uint64_t  conn_id;
    Reactor  *owner;
    uint64_t  enqueue_us;

    /* 结果 */
    AiReply   reply;

    /* 内部链表与状态 */
    struct InferReq *next;
    struct InferReq *next_all;
    AtomicBool  cancelled;
    void       *done_ud;
    void      (*done_cb)(struct InferReq *req, void *ud);
} InferReq;

typedef void (*InferDoneFn)(InferReq *req, void *ud);

struct InferPool {
    pthread_t      th[INFER_MAX_THREADS];
    uint32_t       nthreads;
    uint32_t       max_queue;
    pthread_mutex_t mtx;
    pthread_cond_t  cv;
    InferReq      *head;
    InferReq      *tail;
    InferReq      *all_head;    /* 在途+排队全量链表，用于按连接取消 */
    uint32_t       count;
    AtomicBool     running;
    bool           destroyed;
    AtomicU64      submit_cnt;
    AtomicU64      done_cnt;
    AtomicU64      drop_cnt;    /* 队列满被拒 */
    AtomicU64      cancel_cnt;  /* 连接提前关闭被丢 */
    AtomicU64      timeout_cnt;
};

int  infer_pool_start(InferPool *p, uint32_t nthreads, uint32_t max_queue);
void infer_pool_stop(InferPool *p);

/* 分配请求（含 query 拷贝），失败返回 NULL */
InferReq *infer_req_new(const char *body, uint32_t len, uint32_t turn,
                        uint32_t seq, int fd, uint64_t conn_id, Reactor *owner);

/* 提交：成功返回 0，req 所有权转移给池；req 最终由池在回调返回后释放，
 * 回调函数内禁止再 free(req)，否则二次释放（本文件 ip_deliver_task 负责回收）。
 * 失败返回 -1，调用方需自行 infer_req_free。 */
int  infer_pool_submit(InferPool *p, InferReq *req, InferDoneFn cb, void *ud);

/* 连接关闭时调用：把该连接所有未完成请求标记取消，结果不再回投 */
void infer_pool_cancel_conn(InferPool *p, uint64_t conn_id);

void infer_req_free(InferReq *req);

typedef struct {
    uint64_t submit, done, drop, cancel, timeout;
    uint32_t queued;
} InferStat;

void infer_pool_stat(InferPool *p, InferStat *st);

#ifdef __cplusplus
}
#endif
#endif
