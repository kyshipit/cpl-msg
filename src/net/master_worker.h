/**
 * master_worker
 * master-worker网络模型，master负责accept，新连接轮询分发worker reactor
 *
 * 修复点（问题 1）：
 *   - online_conn_cnt 由裸 uint32_t 改为原子量：原实现在 master 线程 ++/--，
 *     统计线程/信号处理路径读，普通自增丢更新会让「上限 64」形同虚设。
 *   - round_idx 同样原子化，避免将来多 accept 线程时轮询重复。
 *   - 每个 worker 配一条私有无锁内存池 mp_w[]：连接由所属 reactor 独占处理，
 *     私有池让 alloc/free 完全无锁；svc_ctx->mp 退化为全局兜底池（跨线程共享，
 *     走 mempool_create 的加锁版本）。
 *   - 新增 conn_id 单调递增标识：推理结果回投时用它与 fd_map 双重校验，
 *     防止 fd 复用导致回复串到别的客户端。
 *   - 新增推理线程池与优雅退出（先停 accept，再回收 worker 线程）。
 */
#ifndef MASTER_WORKER_H
#define MASTER_WORKER_H
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#include "core/lock.h"
#include "core/mempool.h"
#include "net/reactor.h"
#include "net/tcp_conn.h"
#include "session/session.h"
#include "net/service_ctx.h"
#include "ai/infer_pool.h"
#ifdef __cplusplus
extern "C" {
#endif

#define MAX_WORKER 8
#define MAX_ONLINE_CONN 64
/* 每 worker 私有池块数：按 连接数 x 每连接峰值缓冲数 估算 */
#define WORKER_POOL_BLOCKS 512U

typedef struct MasterWorker {
    int listen_fd;
    uint16_t port;
    uint32_t worker_cnt;
    Reactor *workers[MAX_WORKER];
    Mempool *mp_w[MAX_WORKER];        /* 新增：worker 私有无锁池 */
    Reactor *master_reactor;
    AtomicU32 round_idx;              /* 修复：原子轮询 */
    AtomicU32 online_conn_cnt;        /* 修复：原子在线数 */
    AtomicU64 conn_id_seq;            /* 新增：连接唯一 id 发号器 */
    pthread_mutex_t accept_mtx;       /* 新增：共享结构临界区兜底 */
    InferPool infer_pool;             /* 新增：推理线程池 */
    uint32_t infer_threads;
    uint32_t infer_max_queue;
    ServiceCtx *svc_ctx;
    SessionMgr *sess_mgr;
    bool destroyed;
} MasterWorker;

// 初始化master-worker
bool master_worker_init(MasterWorker *mw, ServiceCtx *svc, uint16_t port, uint32_t worker_num);

// 配置推理线程池（在 init 之前调用生效）
void master_worker_set_infer(MasterWorker *mw, uint32_t threads, uint32_t max_queue);

// 运行：阻塞直到收到退出信号
void master_worker_run(MasterWorker *mw);

// 请求退出（信号处理线程/主线程均可调用）
void master_worker_request_quit(MasterWorker *mw);

// 销毁master-worker所有资源
void master_worker_destroy(MasterWorker *mw);

// 供 dispatch 层取当前进程的推理池
struct ServiceCtx;
InferPool *svc_infer_pool(struct ServiceCtx *svc);

#ifdef __cplusplus
}
#endif
#endif
