/**
 * reactor
 * 单线程 epoll 事件循环。除 IO 事件外，新增「跨线程任务投递」能力：
 * 推理线程算完后，用 reactor_post() 把发送动作回投到连接所属 reactor 线程执行，
 * 从而保证 fd 的读写始终只发生在它自己的 reactor 线程里。
 *
 * 修复点（原实现问题 2 的根因之一）：
 *   原 Reactor 只有一个 efd，且事件循环里一旦读到它就 running=false 并 break。
 *   若把这个 efd 复用做「推理完成通知」，第一个任务完成就会把 worker 线程关掉。
 *   现在拆成两个 eventfd：
 *     efd         仅用于退出（reactor_stop）
 *     notify_efd  仅用于任务唤醒（reactor_post），读到就排空任务队列、继续循环
 *   running 改为原子量：master 线程写、reactor 线程读，原 bool 存在可见性问题。
 */
#ifndef REACTOR_H
#define REACTOR_H

#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#include <sys/epoll.h>
#include "core/lock.h"

#ifdef __cplusplus
extern "C" {
#endif

#define REACTOR_MAX_EVENTS    512
#define REACTOR_FD_MAP_SIZE   10240
/* 单轮最多排空的任务数：防止推理洪峰把 IO 饿死（背压设计） */
#define REACTOR_TASK_BATCH    64

typedef void (*ReactorCb)(int fd, uint32_t rev, void *ud);
typedef struct {
    ReactorCb cb;
    void *ud;
} ReactorFdEntry;

/* 回投任务：fn 保证在该 reactor 线程内被执行 */
typedef void (*ReactorTaskFn)(void *ud);

typedef struct ReactorTask {
    ReactorTaskFn fn;
    void *ud;
    struct ReactorTask *next;
} ReactorTask;

typedef struct Reactor {
    int epfd;
    int efd;             /* 退出信号 */
    int notify_efd;      /* 任务唤醒信号（新增，与 efd 分离） */
    AtomicBool running;
    bool destroyed;
    pthread_t tid;
    ReactorFdEntry fd_map[REACTOR_FD_MAP_SIZE];

    /* 跨线程任务队列 */
    pthread_mutex_t tq_mtx;
    ReactorTask *tq_head;
    ReactorTask *tq_tail;
    AtomicU32 tq_pending;
    AtomicU64 tq_done_cnt;
} Reactor;

int reactor_init(Reactor *r);
int reactor_run(Reactor *r);
void reactor_stop(Reactor *r, bool is_self);
void reactor_destroy(Reactor *r);
int reactor_add(Reactor *r, int fd, uint32_t events, ReactorCb cb, void *ud);
int reactor_mod(Reactor *r, int fd, uint32_t events);
void reactor_del(Reactor *r, int fd);

/* 把任务投递到指定 reactor 线程执行；返回 0 成功，-1 表示 reactor 已停或内存不足。
 * 投递失败时任务内存由本函数回收，调用方无需释放 ud（ud 生命周期由调用方管理，
 * 若任务未投递成功需自行释放，见 reactor_post 注释）。 */
int reactor_post(Reactor *r, ReactorTaskFn fn, void *ud);

/* 当前排队任务数，用于观测与限流 */
uint32_t reactor_pending(const Reactor *r);

#ifdef __cplusplus
}
#endif
#endif
