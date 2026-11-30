/**
 * master_worker实现
 * master监听accept，新连接轮询派发给worker；退出完全由主线程驱动
 *
 * 修复点：
 *   1) 在线连接数与轮询下标原子化；accept 临界区加锁兜底。
 *   2) 新连接使用所属 worker 的私有无锁内存池，alloc/free 不再跨线程竞争。
 *   3) conn_id 全局递增发号，与 fd 一起构成推理回投的双重校验凭据。
 *   4) 优雅退出：先关监听停止 accept，再停推理池，最后回收 reactor 线程，
 *      避免出现「worker 线程已死但推理结果还在回投」的窗口。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE           /* accept4 / eventfd 需要 */
#endif
#include "net/master_worker.h"
#include "core/log.h"
#include "protocol/packet_ext.h"
#include <unistd.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/eventfd.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stddef.h>
#include <signal.h>

static InferPool *g_infer_pool = NULL;
static MasterWorker *g_mw = NULL;      /* 单实例部署下的信号退出入口 */

InferPool *svc_infer_pool(struct ServiceCtx *svc)
{
    (void)svc;
    return g_infer_pool;
}

// 设置fd为非阻塞
static int set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// 轮询选择下一个worker reactor（原子自增，支持将来多 accept 线程）
static Reactor* select_next_worker(MasterWorker *mw, uint32_t *out_idx)
{
    assert(mw != NULL && mw->worker_cnt > 0);
    uint32_t idx = atomic_fetch_add_explicit(&mw->round_idx, 1, memory_order_relaxed) % mw->worker_cnt;
    if (out_idx)
    {
        *out_idx = idx;
    }
    return mw->workers[idx];
}

// tcp连接销毁回调；短连接场景直接销毁session
static void conn_close_cb(TcpConn *conn, void *ud)
{
    assert(ud != NULL);
    MasterWorker *mw = (MasterWorker *)ud;
    atomic_dec_u32(&mw->online_conn_cnt);

    /* 修复：连接没了，把该连接在途的推理请求全部标记取消，
     * 推理线程完成后直接释放，不再回投已销毁的 conn */
    infer_pool_cancel_conn(&mw->infer_pool, conn->conn_id);

    Session *sess = session_find_by_conn(conn->sess_mgr, conn);
    if (sess != NULL)
    {
        /* 修复：session 表是 master/worker 共享结构，销毁必须走 session_mgr 内部锁，
         * 见 README 的 session.c 改动清单 */
        session_destroy(conn->sess_mgr, sess);
    }
}

// master reactor accept回调，接收新tcp连接
static void master_accept_cb(int fd, uint32_t rev, void *ud)
{
    assert(ud != NULL);
    MasterWorker *mw = (MasterWorker *)ud;
    if (!(rev & EPOLLIN)) return;
    struct sockaddr_in cli;
    socklen_t len = sizeof(cli);
    for (;;)
    {
        int cfd = accept4(fd, (struct sockaddr *)&cli, &len, SOCK_NONBLOCK);
        if (cfd < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            LOG_WARN("accept error errno=%d", errno);
            break;
        }

        MTX_LOCK(&mw->accept_mtx);
        uint32_t online = atomic_load_u32(&mw->online_conn_cnt);
        if (online >= MAX_ONLINE_CONN)
        {
            MTX_UNLOCK(&mw->accept_mtx);
            LOG_WARN("max online conn reach(%u), reject new client", online);
            close(cfd);
            continue;
        }
        uint32_t widx = 0;
        Reactor *wr = select_next_worker(mw, &widx);
        Mempool *pool = mw->mp_w[widx] ? mw->mp_w[widx] : mw->svc_ctx->mp;
        MTX_UNLOCK(&mw->accept_mtx);

        if (cfd >= REACTOR_FD_MAP_SIZE)
        {
            LOG_ERROR("fd %d out of reactor fd_map range, reject", cfd);
            close(cfd);
            continue;
        }

        TcpConn *conn = tcp_conn_create(cfd, mw->svc_ctx, pool, conn_close_cb, mw);
        if (!conn)
        {
            LOG_WARN("tcp_conn_create fail fd=%d", cfd);
            close(cfd);
            continue;
        }
        conn->reactor = wr;
        conn->sess_mgr = mw->sess_mgr;
        /* 修复：连接唯一标识，推理回投时与 fd_map 双重校验 */
        conn->conn_id = atomic_fetch_add_explicit(&mw->conn_id_seq, 1, memory_order_relaxed) + 1;

        if (session_create(mw->sess_mgr, conn) == NULL)
        {
            LOG_WARN("session_create fail, close fd=%d", cfd);
            tcp_conn_destroy(conn);
            continue;
        }
        atomic_inc_u32(&mw->online_conn_cnt);

        if (reactor_add(wr, conn->fd, EPOLLIN | EPOLLET, reactor_io_cb, conn) < 0)
        {
            LOG_ERROR("reactor_add fail fd=%d errno=%d", conn->fd, errno);
            tcp_conn_destroy(conn);
            atomic_dec_u32(&mw->online_conn_cnt);
            continue;
        }
        LOG_INFO("accept fd=%d conn_id=%llu worker=%u online=%u",
                 cfd, (unsigned long long)conn->conn_id, widx,
                 atomic_load_u32(&mw->online_conn_cnt));
    }
}

void master_worker_set_infer(MasterWorker *mw, uint32_t threads, uint32_t max_queue)
{
    mw->infer_threads = threads ? threads : 2;
    mw->infer_max_queue = max_queue ? max_queue : 256;
}

// 初始化master-worker
bool master_worker_init(MasterWorker *mw, ServiceCtx *svc, uint16_t port, uint32_t worker_num)
{
    assert(mw != NULL && svc != NULL);
    if (worker_num == 0 || worker_num > MAX_WORKER)
    {
        LOG_ERROR("worker_num %u out of range 1..%d", worker_num, MAX_WORKER);
        return false;
    }
    memset(mw, 0, sizeof(MasterWorker));
    g_mw = mw;
    mw->listen_fd = -1;
    mw->svc_ctx = svc;
    mw->port = port;
    mw->worker_cnt = worker_num;
    mw->sess_mgr = svc->sess_mgr;
    mw->destroyed = false;
    atomic_store(&mw->online_conn_cnt, 0);
    atomic_store(&mw->round_idx, 0);
    atomic_store(&mw->conn_id_seq, 0);
    mtx_init(&mw->accept_mtx);
    if (mw->infer_threads == 0)
    {
        master_worker_set_infer(mw, 2, 256);
    }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0)
    {
        LOG_ERROR("socket create fail");
        return false;
    }
    set_nonblock(lfd);
    int opt = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        LOG_ERROR("bind port %u fail errno=%d", port, errno);
        close(lfd);
        return false;
    }
    if (listen(lfd, 128) < 0)
    {
        LOG_ERROR("listen fail errno=%d", errno);
        close(lfd);
        return false;
    }
    mw->listen_fd = lfd;

    /* 推理线程池先起：worker 依赖它可用 */
    if (ai_backend_init() != 0)
    {
        LOG_ERROR("ai_backend init fail");
        close(lfd);
        return false;
    }
    if (infer_pool_start(&mw->infer_pool, mw->infer_threads, mw->infer_max_queue) != 0)
    {
        close(lfd);
        return false;
    }
    g_infer_pool = &mw->infer_pool;

    for (uint32_t i = 0; i < worker_num; i++)
    {
        Reactor *r = malloc(sizeof(Reactor));
        if (!r)
        {
            master_worker_destroy(mw);
            return false;
        }
        if (reactor_init(r) != 0)
        {
            LOG_ERROR("reactor_init fail i=%u", i);
            free(r);
            master_worker_destroy(mw);
            return false;
        }
        /* 修复：每 worker 一条私有无锁池，热路径零竞争 */
        mw->mp_w[i] = mempool_create_unsync(WORKER_POOL_BLOCKS);
        if (mw->mp_w[i] == NULL)
        {
            reactor_destroy(r);
            free(r);
            master_worker_destroy(mw);
            return false;
        }
        if (reactor_run(r) != 0)
        {
            mempool_destroy(mw->mp_w[i]);
            mw->mp_w[i] = NULL;
            reactor_destroy(r);
            free(r);
            master_worker_destroy(mw);
            return false;
        }
        mw->workers[i] = r;
    }

    Reactor *master_r = malloc(sizeof(Reactor));
    if (!master_r)
    {
        master_worker_destroy(mw);
        return false;
    }
    if (reactor_init(master_r) != 0 || reactor_run(master_r) != 0)
    {
        LOG_ERROR("master reactor start fail");
        free(master_r);
        master_worker_destroy(mw);
        return false;
    }
    if (reactor_add(master_r, mw->listen_fd, EPOLLIN, master_accept_cb, mw) < 0)
    {
        LOG_ERROR("add listen fd to master reactor fail");
        free(master_r);
        master_worker_destroy(mw);
        return false;
    }
    mw->master_reactor = master_r;

    LOG_INFO("master-worker init ok, port=%u, worker=%u, infer_threads=%u, "
             "queue=%u, pkt_body_max=%u",
             port, worker_num, mw->infer_threads, mw->infer_max_queue, PKT_MAX_BODY_LEN);
    return true;
}

static void mw_quit_cb(int sig)
{
    (void)sig;
    /* 信号上下文里只做最小动作：请求优雅退出，真正回收在主线程 */
    if (g_mw != NULL)
    {
        master_worker_request_quit(g_mw);
    }
}

// 运行：主线程阻塞等待退出信号，退出流程完全由主线程驱动
void master_worker_run(MasterWorker *mw)
{
    assert(mw != NULL && mw->master_reactor != NULL);
    signal(SIGINT, mw_quit_cb);
    signal(SIGTERM, mw_quit_cb);
    signal(SIGPIPE, SIG_IGN);       /* 修复：对端已关时写 fd 不再让进程被杀 */

    while (atomic_load_explicit(&mw->master_reactor->running, memory_order_acquire))
    {
        usleep(100 * 1000);
    }
    LOG_INFO("master reactor stopped, begin graceful shutdown");
}

void master_worker_request_quit(MasterWorker *mw)
{
    if (mw == NULL || mw->destroyed)
    {
        return;
    }
    /* 顺序：停 accept -> 停 worker -> 停推理池 -> 释放 */
    if (mw->listen_fd >= 0)
    {
        close(mw->listen_fd);
        mw->listen_fd = -1;
    }
    if (mw->master_reactor)
    {
        reactor_stop(mw->master_reactor, false);
    }
    for (uint32_t i = 0; i < mw->worker_cnt; i++)
    {
        if (mw->workers[i])
        {
            reactor_stop(mw->workers[i], false);
        }
    }
}

// 销毁master-worker全部资源：主线程上下文
void master_worker_destroy(MasterWorker *mw)
{
    if (!mw || mw->destroyed)
    {
        return;
    }
    if (mw->listen_fd >= 0)
    {
        close(mw->listen_fd);
        mw->listen_fd = -1;
    }
    /* 修复：先停推理池，确保没有任务再往已销毁的 reactor 回投 */
    if (g_infer_pool == &mw->infer_pool)
    {
        infer_pool_stop(&mw->infer_pool);
        g_infer_pool = NULL;
    }
    for (uint32_t i = 0; i < mw->worker_cnt; i++)
    {
        if (mw->workers[i])
        {
            reactor_stop(mw->workers[i], false);
            reactor_destroy(mw->workers[i]);
            free(mw->workers[i]);
            mw->workers[i] = NULL;
        }
        if (mw->mp_w[i])
        {
            mempool_destroy(mw->mp_w[i]);
            mw->mp_w[i] = NULL;
        }
    }
    if (mw->master_reactor)
    {
        reactor_stop(mw->master_reactor, false);
        reactor_destroy(mw->master_reactor);
        free(mw->master_reactor);
        mw->master_reactor = NULL;
    }
    if (mw->sess_mgr)
    {
        session_mgr_destroy(mw->sess_mgr);
        mw->sess_mgr = NULL;
    }
    mtx_destroy(&mw->accept_mtx);
    if (g_mw == mw)
    {
        g_mw = NULL;
    }
    mw->destroyed = true;
    InferStat st;
    infer_pool_stat(&mw->infer_pool, &st);
    LOG_INFO("master-worker destroy done. infer: submit=%llu done=%llu drop=%llu cancel=%llu timeout=%llu",
             (unsigned long long)st.submit, (unsigned long long)st.done,
             (unsigned long long)st.drop, (unsigned long long)st.cancel,
             (unsigned long long)st.timeout);
}
