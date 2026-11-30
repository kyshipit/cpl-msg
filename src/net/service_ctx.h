/**
 * service_ctx
 * 顶层服务上下文（对齐版）：持有内存池、会话表、master-worker 主干与优雅退出通道。
 *
 * 原工程缺少该文件，本文件按 main.c / master_worker.c 的实际用法补齐：
 *   - main.c: service_ctx_init/run/destroy/notify_exit
 *   - master_worker.c: svc->mp（全局兜底池）、svc->sess_mgr
 * 另外解决一个退出安全性问题：原 main 的信号处理函数里直接调
 * service_ctx_notify_exit -> reactor_stop -> pthread_join，
 * 在信号上下文里 join 线程属于未定义行为（可能死锁）。
 * 现改为「信号处理函数只做原子置位 + write 自管道」，回收全部在主线程完成。
 */
#ifndef SERVICE_CTX_H
#define SERVICE_CTX_H
#include <stdint.h>
#include <stdbool.h>
#include "core/lock.h"

#ifdef __cplusplus
extern "C" {
#endif

struct MasterWorker;
struct SessionMgr;
struct Reactor;
struct Mempool;

/* 全局兜底池：worker 私有池耗尽时才用它，块数按峰值连接估算 */
#define SVC_GLOBAL_POOL_BLOCKS 256U
#define SVC_MAINTAIN_INTERVAL_MS   1000ULL
#define SVC_STAT_LOG_INTERVAL_MS  10000ULL

typedef struct ServiceCtx {
    uint16_t port;
    uint32_t worker_num;
    uint32_t infer_threads;
    uint32_t infer_queue;
    uint32_t idle_timeout_sec;
    uint32_t session_expire_sec;

    struct Mempool      *mp;          /* 跨线程共享池（加锁版） */
    struct SessionMgr   *sess_mgr;    /* 会话表 */
    struct MasterWorker *mw;          /* accept + worker reactor 主干 */

    int      wake_fd[2];              /* 自管道：信号 -> 主线程 */
    AtomicBool exit_req;
    uint64_t start_ms;
    bool inited;
    bool destroyed;
} ServiceCtx;

/* 主线程入口前调用：配置推理线程池与空闲超时（0 表示用默认值） */
void service_ctx_set_infer(ServiceCtx *ctx, uint32_t threads, uint32_t queue);
void service_ctx_set_idle_timeout(ServiceCtx *ctx, uint32_t sec);

/* 会话空闲回收阈值（秒），0 用默认 5 分钟；压测可调到几秒验证回收路径 */
void service_ctx_set_session_expire(ServiceCtx *ctx, uint32_t sec);

/* 初始化：建池、建会话表、起 master-worker。失败已自行回收，可直接返回 */
bool service_ctx_init(ServiceCtx *ctx, uint16_t port, uint32_t worker_num);

/* 阻塞运行：周期性做空闲连接清扫 / 会话过期回收 / 统计日志，直到收到退出请求 */
void service_ctx_run(ServiceCtx *ctx);

/* 可在信号上下文安全调用（仅原子置位 + write） */
void service_ctx_notify_exit(void);

bool service_ctx_exiting(void);
ServiceCtx *service_ctx_get(void);

/* 回收全部资源，可重复调用 */
void service_ctx_destroy(ServiceCtx *ctx);

#ifdef __cplusplus
}
#endif
#endif
