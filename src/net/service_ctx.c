/**
 * service_ctx实现（对齐版）
 * 组合 master-worker + 会话表 + 全局池，并承载唯一的优雅退出路径。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "net/service_ctx.h"
#include "net/master_worker.h"
#include "net/reactor.h"
#include "net/tcp_conn.h"
#include "session/session.h"
#include "core/log.h"
#include "core/mempool.h"
#include "ai/infer_pool.h"
#include "dispatch/cmd_dispatch.h"
#include "protocol/packet.h"

/* 组合根：把入向包交给命令分发层 */
static void svc_packet_sink(TcpConn *conn, const MsgHeader *hdr, const uint8_t *body, void *ud)
{
    ServiceCtx *ctx = (ServiceCtx *)ud;
    HandlerCtx hctx = {
        .svc_ctx = ctx,
        .conn = conn,
        .sess_mgr = ctx->sess_mgr
    };
    cmd_dispatch(hdr, body, &hctx);
}

/* 连接销毁 -> 取消该连接在途推理请求 */
static void svc_conn_gone_hook(uint64_t conn_id, void *ud)
{
    ServiceCtx *ctx = (ServiceCtx *)ud;
    InferPool *pool = svc_infer_pool(ctx);
    if (pool != NULL)
        infer_pool_cancel_conn(pool, conn_id);
}
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <time.h>

static ServiceCtx *g_svc = NULL;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

void service_ctx_set_infer(ServiceCtx *ctx, uint32_t threads, uint32_t queue)
{
    if (ctx == NULL)
        return;
    ctx->infer_threads = threads;
    ctx->infer_queue = queue;
}

void service_ctx_set_idle_timeout(ServiceCtx *ctx, uint32_t sec)
{
    if (ctx == NULL)
        return;
    ctx->idle_timeout_sec = sec;
}

ServiceCtx *service_ctx_get(void)
{
    return g_svc;
}

bool service_ctx_exiting(void)
{
    return (g_svc == NULL) || atomic_load_explicit(&g_svc->exit_req, memory_order_acquire);
}

static void svc_cleanup_partial(ServiceCtx *ctx)
{
    if (ctx->mw != NULL)
    {
        master_worker_destroy(ctx->mw);
        free(ctx->mw);
        ctx->mw = NULL;
    }
    if (ctx->mp != NULL)
    {
        mempool_destroy(ctx->mp);
        ctx->mp = NULL;
    }
    if (ctx->sess_mgr != NULL)
    {
        session_mgr_destroy(ctx->sess_mgr);
        free(ctx->sess_mgr);
        ctx->sess_mgr = NULL;
    }
    for (int i = 0; i < 2; i++)
    {
        if (ctx->wake_fd[i] >= 0)
        {
            close(ctx->wake_fd[i]);
            ctx->wake_fd[i] = -1;
        }
    }
    if (g_svc == ctx)
        g_svc = NULL;
}

bool service_ctx_init(ServiceCtx *ctx, uint16_t port, uint32_t worker_num)
{
    if (ctx == NULL)
        return false;
    /* 先保存 main() 在 init 之前下发的配置：下面的 memset 会把它们抹掉。
     * 上一版就是漏了这一步，导致 -t/-e/-i/-q 全部静默失效（实测 idle_limit 恒为 60）。 */
    uint32_t req_infer_threads = ctx->infer_threads;
    uint32_t req_infer_queue   = ctx->infer_queue;
    uint32_t req_idle_sec      = ctx->idle_timeout_sec;
    uint32_t req_sess_expire   = ctx->session_expire_sec;

    memset(ctx, 0, sizeof(*ctx));
    ctx->infer_threads     = req_infer_threads;
    ctx->infer_queue       = req_infer_queue;
    ctx->idle_timeout_sec  = req_idle_sec;
    ctx->session_expire_sec = req_sess_expire;
    ctx->wake_fd[0] = ctx->wake_fd[1] = -1;
    ctx->port = port;
    ctx->worker_num = worker_num ? worker_num : 2;
    ctx->infer_threads = ctx->infer_threads ? ctx->infer_threads : 3;
    ctx->infer_queue = ctx->infer_queue ? ctx->infer_queue : 256;
    ctx->idle_timeout_sec = ctx->idle_timeout_sec ? ctx->idle_timeout_sec
                                                  : TCP_CONN_HEARTBEAT_TIMEOUT_SEC;
    session_mgr_set_expire(ctx->sess_mgr,
                           (uint64_t)(ctx->session_expire_sec ? ctx->session_expire_sec : 0) * 1000ULL);
    atomic_store(&ctx->exit_req, false);
    ctx->start_ms = now_ms();

    /* 自管道：信号处理函数里只做 write，唤醒主线程做真正的回收 */
    if (pipe2(ctx->wake_fd, O_NONBLOCK | O_CLOEXEC) != 0)
    {
        LOG_ERROR("pipe2 fail errno=%d", errno);
        return false;
    }

    ctx->sess_mgr = (SessionMgr *)calloc(1, sizeof(SessionMgr));
    if (ctx->sess_mgr == NULL)
    {
        LOG_ERROR("calloc SessionMgr fail");
        svc_cleanup_partial(ctx);
        return false;
    }
    session_mgr_init(ctx->sess_mgr);

    /* 全局兜底池：加锁版，worker 私有池耗尽时才走这里 */
    ctx->mp = mempool_create(SVC_GLOBAL_POOL_BLOCKS);
    if (ctx->mp == NULL)
    {
        LOG_ERROR("global mempool create fail");
        svc_cleanup_partial(ctx);
        return false;
    }

    ctx->mw = (MasterWorker *)calloc(1, sizeof(MasterWorker));
    if (ctx->mw == NULL)
    {
        LOG_ERROR("calloc MasterWorker fail");
        svc_cleanup_partial(ctx);
        return false;
    }
    tcp_conn_set_default_packet_sink(svc_packet_sink, ctx);
    /* 传输层在连接销毁时通过这个钩子通知本层取消在途推理 */
    tcp_conn_set_gone_hook(svc_conn_gone_hook, ctx);

    /* 必须在 master_worker_init 之前设置，否则推理池按默认 2 线程起 */
    master_worker_set_infer(ctx->mw, ctx->infer_threads, ctx->infer_queue);

    g_svc = ctx;
    if (!master_worker_init(ctx->mw, ctx, port, ctx->worker_num))
    {
        LOG_ERROR("master_worker_init fail port=%u", port);
        svc_cleanup_partial(ctx);
        return false;
    }
    ctx->inited = true;
    LOG_INFO("service ctx ready: port=%u workers=%u infer=%u/%u idle_limit=%us",
             port, ctx->worker_num, ctx->infer_threads, ctx->infer_queue,
             ctx->idle_timeout_sec);
    return true;
}

static void drain_wake(ServiceCtx *ctx)
{
    char buf[32];
    while (read(ctx->wake_fd[0], buf, sizeof(buf)) > 0)
    {
        /* 排空 */
    }
}

static void svc_maintain(ServiceCtx *ctx)
{
    uint64_t now = now_ms();
    MasterWorker *mw = ctx->mw;
    /* 空闲连接清扫：必须在各 worker reactor 线程里做，所以回投任务 */
    if (mw != NULL)
    {
        for (uint32_t i = 0; i < mw->worker_cnt; i++)
        {
            if (mw->workers[i] != NULL)
                tcp_conn_post_sweep(mw->workers[i], ctx->idle_timeout_sec);
        }
    }
    /* 会话过期回收：内部把关闭动作回投到连接所属 reactor */
    session_scan_expire(ctx->sess_mgr, now, session_mgr_get_expire(ctx->sess_mgr));
}

static void svc_log_stat(ServiceCtx *ctx)
{
    SessionStat ss;
    session_get_stat(ctx->sess_mgr, &ss);
    MempoolStat ms;
    mempool_get_stat(ctx->mp, &ms);
    InferPool *pool = svc_infer_pool(ctx);
    InferStat is;
    memset(&is, 0, sizeof(is));
    if (pool != NULL)
        infer_pool_stat(pool, &is);
    uint32_t online = (ctx->mw != NULL) ? atomic_load_u32(&ctx->mw->online_conn_cnt) : 0;
    LOG_INFO("[stat] online=%u sess_alive=%u created=%llu reaped=%llu "
             "pool free=%u/%u fail=%u | infer submit=%llu done=%llu drop=%llu "
             "cancel=%llu timeout=%llu queued=%u",
             online, ss.alive, (unsigned long long)ss.created,
             (unsigned long long)ss.reaped, ms.free, ms.total, ms.fail_cnt,
             (unsigned long long)is.submit, (unsigned long long)is.done,
             (unsigned long long)is.drop, (unsigned long long)is.cancel,
             (unsigned long long)is.timeout, is.queued);
}

void service_ctx_set_session_expire(ServiceCtx *ctx, uint32_t sec)
{
    if (ctx == NULL)
        return;
    ctx->session_expire_sec = sec;
}

void service_ctx_run(ServiceCtx *ctx)
{
    if (ctx == NULL || ctx->mw == NULL)
        return;
    uint64_t last_maint = 0;
    uint64_t last_stat = 0;
    while (!atomic_load_explicit(&ctx->exit_req, memory_order_acquire))
    {
        Reactor *master = ctx->mw->master_reactor;
        if (master == NULL || !atomic_load_explicit(&master->running, memory_order_acquire))
            break;

        struct pollfd pfd;
        pfd.fd = ctx->wake_fd[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int r = poll(&pfd, 1, 200);
        if (r < 0 && errno != EINTR)
        {
            LOG_ERROR("poll wake fd fail errno=%d", errno);
            break;
        }

        uint64_t now = now_ms();
        if (now - last_maint >= SVC_MAINTAIN_INTERVAL_MS)
        {
            last_maint = now;
            svc_maintain(ctx);
        }
        if (now - last_stat >= SVC_STAT_LOG_INTERVAL_MS)
        {
            last_stat = now;
            svc_log_stat(ctx);
        }
    }
    drain_wake(ctx);
    LOG_INFO("service loop exit requested, begin graceful shutdown in main thread");
    master_worker_request_quit(ctx->mw);
}

void service_ctx_notify_exit(void)
{
    ServiceCtx *ctx = g_svc;
    if (ctx == NULL)
        return;
    /* 异步信号安全：原子置位 + 非阻塞 write，绝不在这里 join 线程 */
    atomic_store_explicit(&ctx->exit_req, true, memory_order_release);
    char one = 'q';
    ssize_t w = write(ctx->wake_fd[1], &one, 1);
    (void)w;
    if (ctx->mw != NULL && ctx->mw->master_reactor != NULL)
    {
        /* is_self=true：只写 eventfd 唤醒，不等待线程结束 */
        reactor_stop(ctx->mw->master_reactor, true);
    }
}

void service_ctx_destroy(ServiceCtx *ctx)
{
    if (ctx == NULL || ctx->destroyed)
        return;
    ctx->destroyed = true;
    if (!ctx->inited)
    {
        svc_cleanup_partial(ctx);
        return;
    }
    /* master_worker_destroy 内部会停推理池、回收 reactor、销毁会话表 */
    if (ctx->mw != NULL)
    {
        master_worker_destroy(ctx->mw);
        free(ctx->mw);
        ctx->mw = NULL;
    }
    if (ctx->mp != NULL)
    {
        MempoolStat ms;
        mempool_get_stat(ctx->mp, &ms);
        LOG_INFO("global pool at exit: free=%u/%u alloc=%u free_cnt=%u fail=%u",
                 ms.free, ms.total, ms.alloc_cnt, ms.free_cnt, ms.fail_cnt);
        mempool_destroy(ctx->mp);
        ctx->mp = NULL;
    }
    if (ctx->sess_mgr != NULL)
    {
        /* 会话表已由 master_worker_destroy 释放并析构锁，这里只回收内存 */
        free(ctx->sess_mgr);
        ctx->sess_mgr = NULL;
    }
    for (int i = 0; i < 2; i++)
    {
        if (ctx->wake_fd[i] >= 0)
        {
            close(ctx->wake_fd[i]);
            ctx->wake_fd[i] = -1;
        }
    }
    if (g_svc == ctx)
        g_svc = NULL;
    LOG_INFO("service ctx destroyed, uptime_ms=%llu",
             (unsigned long long)(now_ms() - ctx->start_ms));
}
