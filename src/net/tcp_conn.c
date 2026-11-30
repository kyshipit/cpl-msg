/**
 * tcp_conn实现
 * tcp连接读写逻辑，对接parser，管理发送缓冲区EPOLLOUT事件（对齐版）
 *
 * 本轮修复：
 *   1) 连接销毁顺序：先 reactor_del 再 close(fd)。原顺序下 epoll 里还挂着已关 fd，
 *      fd 号被新连接复用后可能触发旧回调，命中已 free 的 conn。
 *   2) 连接关闭时取消该连接在途的推理请求（原实现里推理回来只靠 fd_map 校验，
 *      但 hctx 仍持有 conn 裸指针，存在 use-after-free；指针解引用已移到 cmd_dispatch 对齐版）。
 *   3) 写缓冲残留时先尝试冲刷再判容量：原实现 old_len>0 就直接 overflow 丢包。
 *   4) recv 循环有上限并主动 re-arm epoll，避免单连接刷量饿死同 reactor 的其它连接；
 *      循环内检查 closed/close_req，handler 侧要求断开时立刻退出，不再对已关 fd 调用 recv。
 *   5) on_write 返回可关闭信号：EPIPE/EBADF 等硬错误不再只是打日志、留着半开连接。
 *   6) 去掉库内 assert：远程输入不应让进程崩。
 */
#include "net/reactor.h"
#include "net/tcp_conn.h"
#include "core/log.h"
#include "core/lock.h"
#include "protocol/packet.h"
#include "protocol/packet_ext.h"
#include "net/service_ctx.h"
#include "session/session.h"
#include <stdlib.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>

/* 入向包路由与连接销毁通知，均由上层注册 */
static TcpConnPktFn g_sink_fn = NULL;
static void *g_sink_ud = NULL;
static TcpConnGoneFn g_gone_fn = NULL;
static void *g_gone_ud = NULL;
static AtomicU64 g_conn_id_seq = 0;

void tcp_conn_set_default_packet_sink(TcpConnPktFn fn, void *user_data)
{
    g_sink_fn = fn;
    g_sink_ud = user_data;
}

void tcp_conn_set_gone_hook(TcpConnGoneFn fn, void *user_data)
{
    g_gone_fn = fn;
    g_gone_ud = user_data;
}

uint64_t tcp_conn_next_id(void)
{
    return atomic_fetch_add_explicit(&g_conn_id_seq, 1, memory_order_relaxed) + 1;
}

// 获取系统单调时钟毫秒时间
static uint64_t get_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

// parser收到完整数据包回调，投递给命令分发模块
static void tcp_conn_on_packet(struct Parser *parser, const MsgHeader *hdr,
                               const uint8_t *body, void *user_data)
{
    (void)parser;
    TcpConn *conn = (TcpConn *)user_data;
    if (conn == NULL || conn->closed)
    {
        /* 连接已回收（例如上一帧处理时关了它）：丢弃后续包，不进 handler */
        LOG_WARN("packet on closed conn, drop cmd=%u", hdr ? hdr->cmd : 0);
        return;
    }
    if (hdr == NULL)
        return;

    conn->stat.pkt_in++;
    conn->last_recv_ts = get_ms();
    session_touch_conn(conn);          /* 任何入向流量都刷新会话活跃度 */

    if (g_sink_fn == NULL)
    {
        /* 没注册路由就不猜上层的结构：计数 + 首次告警，避免静默丢包查不到原因 */
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            LOG_ERROR("no packet sink registered, dropping cmd=%u", hdr->cmd);
        }
        conn->stat.pkt_drop++;
        return;
    }
    g_sink_fn(conn, hdr, body, g_sink_ud);
}

// 创建tcp连接实例，初始化parser
TcpConn *tcp_conn_create(int fd, struct ServiceCtx *svc_ctx, Mempool *mp,
                         TcpConnCloseCb close_cb, void *cb_ud)
{
    if (fd < 0)
    {
        LOG_ERROR("tcp_conn_create invalid fd=%d", fd);
        return NULL;
    }
    TcpConn *conn = (TcpConn *)malloc(sizeof(TcpConn));
    if (conn == NULL)
    {
        LOG_ERROR("malloc TcpConn fail");
        return NULL;
    }
    memset(conn, 0, sizeof(*conn));
    conn->fd = fd;
    /* 强制非阻塞：on_write 的 EAGAIN 分支假定 fd 不阻塞。
     * 调用方若漏了 SOCK_NONBLOCK（自己 accept、或测试里用 socketpair），
     * 内核缓冲一满 send() 就睡死，整个 reactor 线程被这一条连接钉住。 */
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0 && !(fl & O_NONBLOCK))
    {
        if (fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
            LOG_WARN("set O_NONBLOCK fail fd=%d errno=%d", fd, errno);
        else
            LOG_DEBUG("fd=%d forced to non-blocking", fd);
    }
    conn->conn_id = tcp_conn_next_id();     /* 兜底发号，master_worker 可用自己的序列覆盖 */
    conn->closed = false;
    conn->close_req = false;
    conn->close_cb = close_cb;
    conn->close_cb_ud = cb_ud;
    conn->svc_ctx = svc_ctx;
    conn->sess_mgr = NULL;
    conn->sess = NULL;
    conn->reactor = NULL;
    conn->idle_timeout_sec = TCP_CONN_HEARTBEAT_TIMEOUT_SEC;
    conn->last_recv_ts = get_ms();
    conn->send_len = 0;
    if (mp == NULL)
        LOG_WARN("tcp_conn_create without mempool fd=%d, big bodies will malloc", fd);
    parser_init(&conn->parser, mp, tcp_conn_on_packet, conn);
    LOG_INFO("tcp_conn create ok, fd=%d conn_id=%llu", fd,
             (unsigned long long)conn->conn_id);
    return conn;
}

// 销毁tcp连接；只允许在连接所属 reactor 线程（或连接尚未 attach 前）调用
void tcp_conn_destroy(TcpConn *conn)
{
    if (conn == NULL || conn->closed)
        return;
    LOG_INFO("tcp_conn destroy fd=%d conn_id=%llu in=%llu out=%llu drop=%llu",
             conn->fd, (unsigned long long)conn->conn_id,
             (unsigned long long)conn->stat.pkt_in,
             (unsigned long long)conn->stat.pkt_out,
             (unsigned long long)conn->stat.pkt_drop);

    conn->closed = true;

    /* 1) 先从 epoll 摘掉并清空 fd_map：这是推理回投存活校验的依据 */
    if (conn->reactor != NULL)
        reactor_del(conn->reactor, conn->fd);

    /* 2) 取消在途推理：算完不再回投到这条连接（传输层只发通知，不认得推理池） */
    if (g_gone_fn != NULL)
        g_gone_fn(conn->conn_id, g_gone_ud);

    /* 3) 关闭 fd；先置 -1 之外的动作都做完，避免任何路径再用它 */
    if (conn->fd >= 0)
        close(conn->fd);
    conn->fd = -1;

    parser_reset(&conn->parser);

    /* 4) 关闭回调：master_worker 在这里销毁 session（此时 conn 仍有效） */
    if (conn->close_cb)
        conn->close_cb(conn, conn->close_cb_ud);
    conn->sess = NULL;

    free(conn);
}

// socket读处理，循环recv直到EAGAIN或达到本轮上限
bool tcp_conn_on_read(TcpConn *conn)
{
    if (conn == NULL || conn->closed)
        return false;

    uint8_t tmp_buf[TCP_CONN_READ_BUF_SIZE];
    for (uint32_t loop = 0; loop < TCP_CONN_MAX_READ_LOOPS; loop++)
    {
        if (conn->closed || conn->close_req)
            return false;
        ssize_t n = recv(conn->fd, tmp_buf, sizeof(tmp_buf), 0);
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return true;
            LOG_WARN("recv error fd=%d errno=%d", conn->fd, errno);
            conn->stat.close_error++;
            return false;
        }
        if (n == 0)
        {
            LOG_INFO("peer close fd=%d", conn->fd);
            return false;
        }
        conn->stat.bytes_in += (uint64_t)n;
        conn->last_recv_ts = get_ms();
        parser_input(&conn->parser, tmp_buf, (uint32_t)n);

        if (conn->closed || conn->close_req)
            return false;
        if (parser_fatal(&conn->parser))
        {
            ParserStat ps;
            parser_get_stat(&conn->parser, &ps);
            LOG_WARN("parser fatal fd=%d reject=%llu oversize=%llu resync=%llu",
                     conn->fd, (unsigned long long)ps.hdr_reject,
                     (unsigned long long)ps.oversize,
                     (unsigned long long)ps.resync_bytes);
            conn->stat.close_error++;
            return false;
        }
    }

    /* 达到读取上限：边缘触发下必须 re-arm，否则剩余数据再没有通知 */
    conn->stat.recv_again++;
    LOG_DEBUG("read budget used, re-arm fd=%d", conn->fd);
    if (conn->reactor != NULL)
        reactor_mod(conn->reactor, conn->fd, EPOLLIN | EPOLLET);
    return true;
}

// socket写处理，发送发送缓冲区剩余数据；写完关闭EPOLLOUT
bool tcp_conn_on_write(TcpConn *conn)
{
    if (conn == NULL || conn->closed)
        return false;
    if (conn->send_len == 0)
        return true;

    while (conn->send_len > 0)
    {
        ssize_t n = send(conn->fd, conn->send_buf, conn->send_len, MSG_NOSIGNAL);
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                conn->stat.write_again++;
                break;      /* 保留 EPOLLOUT，下次可写事件续发 */
            }
            LOG_WARN("send fail fd=%d errno=%d", conn->fd, errno);
            conn->stat.close_error++;
            return false;   /* 硬错误：上层应关闭连接 */
        }
        if ((size_t)n < conn->send_len)
        {
            memmove(conn->send_buf, conn->send_buf + n, conn->send_len - (size_t)n);
            conn->send_len -= (uint32_t)n;
        }
        else
        {
            conn->stat.bytes_out += conn->send_len;
            conn->send_len = 0;
            break;
        }
    }

    if (conn->reactor != NULL && conn->send_len == 0)
        reactor_mod(conn->reactor, conn->fd, EPOLLIN | EPOLLET);
    return true;
}

/* 把发送缓冲腾出 total 空间：残留时先冲刷一次，仍不够才判背压 */
static bool tcp_conn_room(TcpConn *conn, uint32_t total)
{
    if (conn->send_len + total <= TCP_CONN_SEND_BUF_SIZE)
        return true;
    if (conn->send_len > 0)
    {
        if (!tcp_conn_on_write(conn))
            return false;
        if (conn->send_len + total <= TCP_CONN_SEND_BUF_SIZE)
            return true;
    }
    return conn->send_len + total <= TCP_CONN_SEND_BUF_SIZE;
}

// reactor事件回调分发入口
void reactor_io_cb(int fd, uint32_t revents, void *ud)
{
    (void)fd;
    TcpConn *conn = (TcpConn *)ud;
    if (conn == NULL || conn->closed)
        return;
    if (revents & (EPOLLERR | EPOLLHUP))
    {
        conn->stat.close_error++;
        tcp_conn_destroy(conn);
        return;
    }
    if (revents & EPOLLIN)
    {
        if (!tcp_conn_on_read(conn))
        {
            tcp_conn_destroy(conn);
            return;
        }
        if (conn->closed)
            return;
    }
    if (revents & EPOLLOUT)
    {
        if (!tcp_conn_on_write(conn))
        {
            tcp_conn_destroy(conn);
            return;
        }
    }
}

// 组装数据包入发送缓冲区；有残留待发数据则先冲刷再判容量
bool tcp_conn_send_pkt(TcpConn *conn, uint32_t cmd, uint32_t seq,
                       const uint8_t *body, uint32_t body_len)
{
    if (conn == NULL || conn->closed)
    {
        LOG_DEBUG("send_pkt skip closed conn");
        return false;
    }
    if (body_len > PKT_MAX_BODY_LEN || (body == NULL && body_len > 0))
    {
        conn->stat.pkt_drop++;
        LOG_ERROR("send_pkt bad arg cmd=%u body_len=%u", cmd, body_len);
        return false;
    }

    uint32_t total = packet_total_size(body_len);
    uint32_t old_len = conn->send_len;

    /* 原实现这里直接 overflow 丢包；先尝试把残留写出去 */
    if (!tcp_conn_room(conn, total))
    {
        conn->stat.pkt_drop++;
        /* 背压往往是连续的，逐包 WARN 会把日志刷爆反而看不见别的信息：
         * 首包 + 之后每 64 包打一条，计数在 stat 里始终完整 */
        if (conn->stat.pkt_drop == 1 || (conn->stat.pkt_drop & 63u) == 0)
            LOG_WARN("send buf backpressure fd=%d need=%u have=%u drop_cnt=%llu",
                     conn->fd, total, conn->send_len,
                     (unsigned long long)conn->stat.pkt_drop);
        return false;
    }

    int built = packet_build(conn->send_buf + conn->send_len,
                             TCP_CONN_SEND_BUF_SIZE - conn->send_len,
                             cmd, seq, body, body_len);
    if (built < 0)
    {
        conn->stat.pkt_drop++;
        LOG_ERROR("packet_build fail cmd=%u", cmd);
        return false;
    }
    conn->send_len += (uint32_t)built;
    conn->stat.pkt_out++;
    LOG_DEBUG("enqueue pkt cmd=%u seq=%u body_len=%u", cmd, PKT_SEQ_ON_WIRE(seq), body_len);

    /* 之前缓冲区为空才尝试立刻写；否则等 EPOLLOUT 续写，保持顺序 */
    if (old_len == 0)
    {
        if (!tcp_conn_on_write(conn))
            return false;
    }
    if (conn->reactor != NULL && conn->send_len > 0)
        reactor_mod(conn->reactor, conn->fd, EPOLLIN | EPOLLOUT | EPOLLET);
    return true;
}

/* 回复下发：单帧 or 流式分帧 */
bool tcp_conn_send_reply(TcpConn *conn, uint32_t seq, const char *text, uint32_t len)
{
    if (conn == NULL || text == NULL || len == 0)
        return false;
    if (len <= PKT_SAFE_BODY_LEN)
        return tcp_conn_send_pkt(conn, CMD_AI_TEXT, seq, (const uint8_t *)text, len);

    uint32_t off = 0;
    uint32_t chunk_max = PKT_SAFE_BODY_LEN - STREAM_HDR_SIZE;
    uint32_t frames = 0;
    while (off < len)
    {
        uint32_t n = len - off;
        if (n > chunk_max)
            n = chunk_max;
        uint8_t frame[PKT_MAX_BODY_LEN];
        StreamHdr *sh = (StreamHdr *)frame;
        sh->req_seq = PKT_SEQ_ON_WIRE(seq);
        sh->offset = off;
        sh->flags = (off + n >= len) ? STREAM_FLAG_FINAL : 0u;
        sh->reserved = 0;
        memcpy(frame + STREAM_HDR_SIZE, text + off, n);
        if (!tcp_conn_send_pkt(conn, CMD_AI_STREAM, seq, frame, STREAM_HDR_SIZE + n))
        {
            LOG_WARN("stream frame dropped at off=%u, abort remaining %u bytes", off, len - off);
            return false;
        }
        off += n;
        frames++;
    }
    LOG_DEBUG("reply split into %u stream frames, total=%u", frames, len);
    return true;
}

// 判断连接心跳是否超时
bool tcp_conn_check_timeout(TcpConn *conn, uint64_t now_ms)
{
    if (conn == NULL || conn->closed)
        return false;
    /* 单调时钟回退（或初值未设）时不应把连接误判成超时 */
    if (now_ms < conn->last_recv_ts)
        return false;
    uint64_t delta = now_ms - conn->last_recv_ts;
    if (delta >= (uint64_t)conn->idle_timeout_sec * 1000U)
    {
        LOG_INFO("conn idle timeout fd=%d idle_ms=%llu limit=%us",
                 conn->fd, (unsigned long long)delta, conn->idle_timeout_sec);
        return true;
    }
    return false;
}

/* 清扫任务参数：只在所属 reactor 线程内解读 */
typedef struct SweepArg {
    struct Reactor *r;
    uint32_t idle_sec;
    uint64_t now_ms;
} SweepArg;

void tcp_conn_sweep_task(void *ud)
{
    SweepArg *arg = (SweepArg *)ud;
    if (arg == NULL)
        return;
    Reactor *r = arg->r;
    uint32_t closed = 0;
    for (int fd = 0; fd < REACTOR_FD_MAP_SIZE; fd++)
    {
        ReactorFdEntry *ent = &r->fd_map[fd];
        if (ent->cb != reactor_io_cb || ent->ud == NULL)
            continue;
        TcpConn *conn = (TcpConn *)ent->ud;
        if (conn->closed || conn->reactor != r || conn->fd != fd)
            continue;
        if (conn->last_recv_ts > arg->now_ms)
            continue;
        uint64_t idle = arg->now_ms - conn->last_recv_ts;
        if (idle >= (uint64_t)arg->idle_sec * 1000U)
        {
            conn->stat.close_timeout++;
            tcp_conn_destroy(conn);
            closed++;
        }
    }
    if (closed > 0)
        LOG_INFO("sweep closed %u idle conns on reactor tid=%lu",
                 closed, (unsigned long)pthread_self());
    free(arg);
}

int tcp_conn_post_sweep(Reactor *r, uint32_t idle_sec)
{
    if (r == NULL)
        return -1;
    SweepArg *arg = (SweepArg *)calloc(1, sizeof(SweepArg));
    if (arg == NULL)
        return -1;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    arg->r = r;
    arg->idle_sec = idle_sec ? idle_sec : TCP_CONN_HEARTBEAT_TIMEOUT_SEC;
    arg->now_ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
    if (reactor_post(r, tcp_conn_sweep_task, arg) != 0)
    {
        free(arg);
        return -1;
    }
    return 0;
}

int tcp_conn_attach(TcpConn *conn, Reactor *r, uint32_t events)
{
    if (conn == NULL || r == NULL || conn->closed)
        return -1;
    conn->reactor = r;
    if (events == 0)
        events = EPOLLIN | EPOLLET;
    return reactor_add(r, conn->fd, events, reactor_io_cb, conn);
}
