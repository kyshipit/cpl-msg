/**
 * reactor实现
 * epoll事件循环：efd 处理线程退出，notify_efd 处理跨线程任务回投，
 * 其余 fd 通过 fd_map 查到回调执行。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "net/reactor.h"
#include "core/log.h"
#include <unistd.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <sys/eventfd.h>

static inline void drain_eventfd(int fd)
{
    uint64_t tmp;
    while (read(fd, &tmp, sizeof(tmp)) < 0 && errno == EINTR)
    {
        /* 被信号打断则重试 */
    }
}

/* 排空任务队列：只在 reactor 线程内调用，执行期间不再持锁 */
static void reactor_drain_tasks(Reactor *r)
{
    int handled = 0;
    for (;;)
    {
        MTX_LOCK(&r->tq_mtx);
        ReactorTask *t = r->tq_head;
        if (t != NULL)
        {
            r->tq_head = t->next;
            if (r->tq_head == NULL)
            {
                r->tq_tail = NULL;
            }
        }
        MTX_UNLOCK(&r->tq_mtx);

        if (t == NULL)
        {
            break;
        }
        atomic_dec_u32(&r->tq_pending);
        if (t->fn != NULL)
        {
            t->fn(t->ud);
        }
        else
        {
            LOG_WARN("reactor task with null fn dropped");
        }
        free(t);
        atomic_fetch_add_explicit(&r->tq_done_cnt, 1, memory_order_relaxed);

        /* 修复：批量上限，剩余任务下一轮继续，保证 IO 事件不被饿死 */
        if (++handled >= REACTOR_TASK_BATCH)
        {
            if (atomic_load_u32(&r->tq_pending) > 0)
            {
                uint64_t one = 1;
                ssize_t wr = write(r->notify_efd, &one, sizeof(one));
                (void)wr;
            }
            break;
        }
    }
}

/* reactor工作线程主循环 */
static void *reactor_thread_entry(void *arg)
{
    Reactor *r = (Reactor *)arg;
    if (r == NULL)
    {
        return NULL;
    }
    struct epoll_event evs[REACTOR_MAX_EVENTS];

    while (atomic_load_explicit(&r->running, memory_order_acquire))
    {
        int n = epoll_wait(r->epfd, evs, REACTOR_MAX_EVENTS, 100);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            LOG_ERROR("epoll_wait error errno=%d", errno);
            break;
        }
        if (n == 0)
        {
            continue;
        }

        for (int i = 0; i < n; i++)
        {
            int fd = evs[i].data.fd;
            uint32_t rev = evs[i].events;

            /* 退出信号：优先级最高，立刻跳出 */
            if (fd == r->efd)
            {
                drain_eventfd(r->efd);
                atomic_store_explicit(&r->running, false, memory_order_release);
                break;
            }

            /* 任务唤醒信号：排空队列后继续处理本批剩余事件
             * 修复：原代码把退出与通知混在同一 efd，通知一次就把线程关了 */
            if (fd == r->notify_efd)
            {
                drain_eventfd(r->notify_efd);
                reactor_drain_tasks(r);
                continue;
            }

            if (fd >= 0 && fd < REACTOR_FD_MAP_SIZE)
            {
                ReactorFdEntry *ent = &r->fd_map[fd];
                if (ent->cb != NULL)
                {
                    ent->cb(fd, rev, ent->ud);
                }
            }
        }
    }

    /* 退出前把已投递任务收尾执行完，避免推理结果被静默丢弃 */
    reactor_drain_tasks(r);
    LOG_DEBUG("reactor thread exit, tid=%lu", (unsigned long)pthread_self());
    return NULL;
}

int reactor_init(Reactor *r)
{
    if (r == NULL)
    {
        return -1;
    }
    memset(r, 0, sizeof(*r));
    r->epfd = epoll_create1(0);
    if (r->epfd < 0)
    {
        LOG_ERROR("epoll_create1 fail errno=%d", errno);
        return -1;
    }
    r->efd = eventfd(0, EFD_NONBLOCK);
    r->notify_efd = eventfd(0, EFD_NONBLOCK);
    if (r->efd < 0 || r->notify_efd < 0)
    {
        LOG_ERROR("eventfd create fail");
        return -1;
    }
    mtx_init(&r->tq_mtx);
    atomic_store(&r->running, false);
    r->destroyed = false;

    struct epoll_event ev;
    ev.data.fd = r->efd;
    ev.events = EPOLLIN;
    if (epoll_ctl(r->epfd, EPOLL_CTL_ADD, r->efd, &ev) < 0)
    {
        return -1;
    }
    ev.data.fd = r->notify_efd;
    ev.events = EPOLLIN;
    if (epoll_ctl(r->epfd, EPOLL_CTL_ADD, r->notify_efd, &ev) < 0)
    {
        return -1;
    }
    return 0;
}

/* 添加fd到epoll，保存回调和ud到fd_map */
int reactor_add(Reactor *r, int fd, uint32_t events, ReactorCb cb, void *ud)
{
    if (r == NULL || r->destroyed)
    {
        return -1;
    }
    if (fd < 0 || fd >= REACTOR_FD_MAP_SIZE)
    {
        LOG_ERROR("reactor_add fd out of range %d", fd);
        return -1;
    }
    r->fd_map[fd].cb = cb;
    r->fd_map[fd].ud = ud;

    struct epoll_event ev;
    ev.data.fd = fd;
    ev.events = events;
    return epoll_ctl(r->epfd, EPOLL_CTL_ADD, fd, &ev);
}

/* 修改fd监听的epoll事件掩码 */
int reactor_mod(Reactor *r, int fd, uint32_t events)
{
    if (r == NULL || r->destroyed)
    {
        return -1;
    }
    if (fd < 0 || fd >= REACTOR_FD_MAP_SIZE)
    {
        return -1;
    }
    struct epoll_event ev;
    ev.data.fd = fd;
    ev.events = events;
    return epoll_ctl(r->epfd, EPOLL_CTL_MOD, fd, &ev);
}

/* 删除fd，清空fd_map存储的回调，避免fd复用时野回调 */
void reactor_del(Reactor *r, int fd)
{
    if (r == NULL || r->destroyed)
    {
        return;
    }
    if (fd >= 0 && fd < REACTOR_FD_MAP_SIZE)
    {
        r->fd_map[fd].cb = NULL;
        r->fd_map[fd].ud = NULL;
    }
    epoll_ctl(r->epfd, EPOLL_CTL_DEL, fd, NULL);
}

/* 启动reactor，创建工作线程 */
int reactor_run(Reactor *r)
{
    if (r == NULL || r->destroyed)
    {
        return -1;
    }
    atomic_store_explicit(&r->running, true, memory_order_release);
    int ret = pthread_create(&r->tid, NULL, reactor_thread_entry, r);
    if (ret != 0)
    {
        atomic_store(&r->running, false);
        LOG_ERROR("reactor pthread_create fail ret=%d", ret);
        return -1;
    }
    return 0;
}

/* 通过eventfd唤醒停止reactor
 * is_self=true：调用上下文就是本reactor线程，只写唤醒，禁止pthread_join防止自等待死锁 */
void reactor_stop(Reactor *r, bool is_self)
{
    if (r == NULL || r->destroyed || !atomic_load(&r->running))
    {
        return;
    }
    uint64_t one = 1;
    ssize_t wr = write(r->efd, &one, sizeof(one));
    (void)wr;
    if (!is_self)
    {
        pthread_join(r->tid, NULL);
    }
}

void reactor_destroy(Reactor *r)
{
    if (r == NULL || r->destroyed)
    {
        return;
    }
    reactor_stop(r, false);
    /* 释放残留任务 */
    MTX_LOCK(&r->tq_mtx);
    ReactorTask *t = r->tq_head;
    r->tq_head = r->tq_tail = NULL;
    MTX_UNLOCK(&r->tq_mtx);
    while (t != NULL)
    {
        ReactorTask *nx = t->next;
        free(t);
        t = nx;
    }
    close(r->epfd);
    close(r->efd);
    close(r->notify_efd);
    mtx_destroy(&r->tq_mtx);
    r->destroyed = true;
    LOG_INFO("reactor destroy done");
}

/* 跨线程投递任务：任何线程都可调用，fn 一定在该 reactor 线程内被执行 */
int reactor_post(Reactor *r, ReactorTaskFn fn, void *ud)
{
    if (r == NULL || fn == NULL || r->destroyed || !atomic_load(&r->running))
    {
        LOG_WARN("reactor_post rejected: reactor not running");
        return -1;
    }
    ReactorTask *t = calloc(1, sizeof(ReactorTask));
    if (t == NULL)
    {
        LOG_ERROR("reactor_post oom");
        return -1;
    }
    t->fn = fn;
    t->ud = ud;

    MTX_LOCK(&r->tq_mtx);
    if (r->tq_tail != NULL)
    {
        r->tq_tail->next = t;
    }
    else
    {
        r->tq_head = t;
    }
    r->tq_tail = t;
    MTX_UNLOCK(&r->tq_mtx);
    atomic_inc_u32(&r->tq_pending);

    uint64_t one = 1;
    ssize_t wr = write(r->notify_efd, &one, sizeof(one));
    if (wr < 0 && errno != EAGAIN)
    {
        LOG_ERROR("reactor_post notify fail errno=%d", errno);
    }
    return 0;
}

uint32_t reactor_pending(const Reactor *r)
{
    if (r == NULL)
    {
        return 0;
    }
    return atomic_load_u32((AtomicU32 *)&r->tq_pending);
}
