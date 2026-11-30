/**
 * session实现
 * 单向链表维护会话，二级指针做链表节点删除（对齐版：全部表操作加锁 + 回投式回收）
 */
#include <time.h>
#include "session/session.h"
#include "core/log.h"
#include "net/tcp_conn.h"
#include "net/reactor.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>

static uint64_t get_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* 会话 id：时间戳 + 连接号 + 自增序号，原实现只用毫秒时间戳，
 * 同一毫秒内建立的多条连接会拿到重复 sid */
static void gen_sid(char *buf, uint32_t len, uint64_t conn_id)
{
    static AtomicU64 sid_seq = 0;
    uint64_t n = atomic_fetch_add_explicit(&sid_seq, 1, memory_order_relaxed) + 1;
    snprintf(buf, len, "s%" PRIu64 "-%" PRIu64 "-%" PRIu64, get_ms(), conn_id, n);
}

void session_mgr_init(SessionMgr *mgr)
{
    if (mgr == NULL)
        return;
    memset(mgr, 0, sizeof(*mgr));
    mtx_init(&mgr->mtx);
    mgr->expire_ms = SESSION_EXPIRE_MS;
    LOG_INFO("session mgr init, expire_ms=%llu", (unsigned long long)mgr->expire_ms);
}

void session_mgr_set_expire(SessionMgr *mgr, uint64_t expire_ms)
{
    if (mgr == NULL)
        return;
    mgr->expire_ms = expire_ms ? expire_ms : SESSION_EXPIRE_MS;
}

uint64_t session_mgr_get_expire(const SessionMgr *mgr)
{
    return (mgr == NULL) ? SESSION_EXPIRE_MS : mgr->expire_ms;
}

Session *session_create(SessionMgr *mgr, struct TcpConn *conn)
{
    if (mgr == NULL)
        return NULL;
    Session *s = (Session *)calloc(1, sizeof(Session));
    if (s == NULL)
    {
        LOG_ERROR("malloc session fail");
        return NULL;
    }
    uint64_t now = get_ms();
    uint64_t cid = conn ? conn->conn_id : 0;
    gen_sid(s->sid, SESSION_ID_LEN, cid);
    s->create_ts = now;
    atomic_store(&s->last_active_ts, now);
    s->bind_conn = conn;
    s->owner_reactor = conn ? conn->reactor : NULL;
    s->bind_fd = conn ? conn->fd : -1;
    s->conn_id = cid;
    atomic_store(&s->inflight, 0);

    MTX_LOCK(&mgr->mtx);
    s->next = mgr->head;
    mgr->head = s;
    mgr->total_cnt++;
    atomic_fetch_add_explicit(&mgr->create_cnt, 1, memory_order_relaxed);
    MTX_UNLOCK(&mgr->mtx);

    if (conn != NULL)
        conn->sess = s;               /* 反向引用：O(1) 取会话 */
    LOG_INFO("session created sid=%s fd=%d conn_id=%llu", s->sid, s->bind_fd,
             (unsigned long long)cid);
    return s;
}

Session *session_find_by_conn(SessionMgr *mgr, struct TcpConn *conn)
{
    if (mgr == NULL || conn == NULL)
        return NULL;
    Session *found = NULL;
    MTX_LOCK(&mgr->mtx);
    for (Session *p = mgr->head; p != NULL; p = p->next)
    {
        if (p->bind_conn == conn)
        {
            found = p;
            break;
        }
    }
    MTX_UNLOCK(&mgr->mtx);
    return found;
}

Session *session_find_by_sid(SessionMgr *mgr, const char *sid)
{
    if (mgr == NULL || sid == NULL)
        return NULL;
    Session *found = NULL;
    MTX_LOCK(&mgr->mtx);
    for (Session *p = mgr->head; p != NULL; p = p->next)
    {
        if (strncmp(p->sid, sid, SESSION_ID_LEN) == 0)
        {
            found = p;
            break;
        }
    }
    MTX_UNLOCK(&mgr->mtx);
    return found;
}

void session_append_msg(Session *s, bool is_user, const char *text)
{
    if (s == NULL || text == NULL)
        return;
    atomic_store(&s->last_active_ts, get_ms());
    if (is_user)
        s->turn_cnt++;

    /* 环形写入：原实现每条消息 memmove 整个历史数组 */
    uint32_t idx = s->hist_head;
    s->history[idx].is_user = is_user;
    strncpy(s->history[idx].content, text, SESSION_MSG_CONTENT_LEN - 1);
    s->history[idx].content[SESSION_MSG_CONTENT_LEN - 1] = '\0';
    s->hist_head = (s->hist_head + 1) % SESSION_MAX_HISTORY;
    if (s->hist_cnt < SESSION_MAX_HISTORY)
        s->hist_cnt++;
    s->msg_cnt++;
    LOG_DEBUG("session %s append msg is_user=%d len=%u", s->sid, is_user,
              (unsigned)strlen(text));
}

void session_touch(Session *s)
{
    if (s == NULL)
        return;
    atomic_store(&s->last_active_ts, get_ms());
}

void session_touch_conn(struct TcpConn *conn)
{
    if (conn == NULL)
        return;
    Session *s = conn->sess;
    if (s != NULL)
        atomic_store(&s->last_active_ts, get_ms());
}

bool session_try_acquire_inflight(Session *s, uint32_t limit)
{
    if (s == NULL)
        return true;
    if (limit == 0)
        limit = SESSION_MAX_INFLIGHT;
    uint32_t cur = atomic_load_explicit(&s->inflight, memory_order_relaxed);
    while (cur < limit)
    {
        if (atomic_compare_exchange_weak_explicit(&s->inflight, &cur, cur + 1,
                                                 memory_order_acq_rel, memory_order_relaxed))
            return true;
    }
    return false;
}

void session_release_inflight(Session *s)
{
    if (s == NULL)
        return;
    uint32_t cur = atomic_load_explicit(&s->inflight, memory_order_relaxed);
    while (cur > 0)
    {
        if (atomic_compare_exchange_weak_explicit(&s->inflight, &cur, cur - 1,
                                                 memory_order_acq_rel, memory_order_relaxed))
            break;
    }
}

uint32_t session_inflight(const Session *s)
{
    return (s == NULL) ? 0 : atomic_load_explicit(&s->inflight, memory_order_relaxed);
}

uint32_t session_turn(const Session *s)
{
    return (s == NULL) ? 0 : s->turn_cnt;
}

void session_unbind_conn(Session *s)
{
    if (s == NULL)
        return;
    if (s->bind_conn != NULL)
        s->bind_conn->sess = NULL;
    s->bind_conn = NULL;
    s->bind_fd = -1;
    LOG_INFO("session %s unbind conn", s->sid);
}

/* 从链表摘除并返回被摘节点（调用方负责 free） */
static Session *session_unlink_locked(SessionMgr *mgr, Session *s)
{
    Session **pp = &mgr->head;
    while (*pp != NULL)
    {
        if (*pp == s)
        {
            *pp = s->next;
            s->next = NULL;
            mgr->total_cnt--;
            return s;
        }
        pp = &(*pp)->next;
    }
    return NULL;
}

void session_destroy(SessionMgr *mgr, Session *s)
{
    if (mgr == NULL || s == NULL)
        return;
    MTX_LOCK(&mgr->mtx);
    Session *got = session_unlink_locked(mgr, s);
    MTX_UNLOCK(&mgr->mtx);
    if (got == NULL)
    {
        LOG_DEBUG("session %s already unlinked", s->sid);
        return;
    }
    if (got->bind_conn != NULL && got->bind_conn->sess == got)
        got->bind_conn->sess = NULL;
    LOG_INFO("session destroy sid=%s fd=%d turns=%u", got->sid, got->bind_fd, got->turn_cnt);
    free(got);
}

/* 回收任务体：在连接所属 reactor 线程里执行，这里才允许碰 conn */
typedef struct ReapArg {
    int fd;
    uint64_t conn_id;
    struct Reactor *r;
} ReapArg;

static void session_reap_task(void *ud)
{
    ReapArg *arg = (ReapArg *)ud;
    if (arg == NULL)
        return;
    Reactor *r = arg->r;
    if (r != NULL && arg->fd >= 0 && arg->fd < REACTOR_FD_MAP_SIZE)
    {
        ReactorFdEntry *ent = &r->fd_map[arg->fd];
        if (ent->cb == reactor_io_cb && ent->ud != NULL)
        {
            TcpConn *conn = (TcpConn *)ent->ud;
            if (conn->reactor == r && conn->fd == arg->fd && conn->conn_id == arg->conn_id)
            {
                LOG_INFO("session expired, close conn fd=%d conn_id=%llu",
                         conn->fd, (unsigned long long)conn->conn_id);
                conn->stat.close_timeout++;
                tcp_conn_destroy(conn);   /* 其 close_cb 会销毁 session */
            }
        }
    }
    free(arg);
}

void session_scan_expire(SessionMgr *mgr, uint64_t now_ms, uint64_t expire_ms)
{
    if (mgr == NULL)
        return;
    if (expire_ms == 0)
        expire_ms = mgr->expire_ms ? mgr->expire_ms : SESSION_EXPIRE_MS;

    ReapArg *batch[SESSION_REAP_BATCH];
    uint32_t cnt = 0;
    uint32_t freed = 0;

    MTX_LOCK(&mgr->mtx);
    Session *p = mgr->head;
    while (p != NULL && cnt < SESSION_REAP_BATCH)
    {
        Session *nx = p->next;
        uint64_t last = atomic_load_explicit(&p->last_active_ts, memory_order_relaxed);
        bool idle = (now_ms >= last) && (now_ms - last >= expire_ms);
        if (idle)
        {
            if (p->bind_conn == NULL)
            {
                /* 连接早已断开：直接摘除释放，安全（无人再引用） */
                session_unlink_locked(mgr, p);
                LOG_INFO("session expire (no conn) sid=%s", p->sid);
                free(p);
                freed++;
            }
            else if (!p->reap_pending)
            {
                p->reap_pending = true;
                ReapArg *arg = (ReapArg *)calloc(1, sizeof(ReapArg));
                if (arg != NULL)
                {
                    arg->fd = p->bind_fd;
                    arg->conn_id = p->conn_id;
                    arg->r = p->owner_reactor;
                    batch[cnt++] = arg;
                }
            }
        }
        p = nx;
    }
    MTX_UNLOCK(&mgr->mtx);

    uint32_t posted = 0;
    for (uint32_t i = 0; i < cnt; i++)
    {
        if (batch[i]->r == NULL || reactor_post(batch[i]->r, session_reap_task, batch[i]) != 0)
        {
            /* reactor 已停：连接随之销毁，标记保留避免每轮重复投递 */
            free(batch[i]);
        }
        else
        {
            posted++;
        }
    }
    if (posted > 0 || freed > 0)
    {
        atomic_fetch_add_explicit(&mgr->reap_cnt, posted + freed, memory_order_relaxed);
        LOG_INFO("session scan: post_reap=%u direct_free=%u", posted, freed);
    }
}

void session_get_stat(SessionMgr *mgr, SessionStat *out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (mgr == NULL)
        return;
    MTX_LOCK(&mgr->mtx);
    out->alive = mgr->total_cnt;
    MTX_UNLOCK(&mgr->mtx);
    out->created = atomic_load_explicit(&mgr->create_cnt, memory_order_relaxed);
    out->reaped = atomic_load_explicit(&mgr->reap_cnt, memory_order_relaxed);
}

void session_mgr_destroy(SessionMgr *mgr)
{
    if (mgr == NULL || mgr->mgr_destroyed)
        return;
    mgr->mgr_destroyed = true;
    MTX_LOCK(&mgr->mtx);
    Session *p = mgr->head;
    mgr->head = NULL;
    mgr->total_cnt = 0;
    MTX_UNLOCK(&mgr->mtx);
    uint32_t n = 0;
    while (p)
    {
        Session *tmp = p;
        p = p->next;
        if (tmp->bind_conn != NULL && tmp->bind_conn->sess == tmp)
            tmp->bind_conn->sess = NULL;
        free(tmp);
        n++;
    }
    mtx_destroy(&mgr->mtx);
    LOG_INFO("session mgr destroyed, freed=%u", n);
}
