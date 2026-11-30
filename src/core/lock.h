/**
 * lock
 * 轻量同步原语封装：把 pthread_mutex 与 C11 原子操作统一成一组短宏，
 * 供 mempool / session / master_worker / reactor / infer_pool 复用，
 * 避免每个模块各写一遍 pthread_mutex 样板。
 */
#ifndef LOCK_H
#define LOCK_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

/* 跨线程计数器统一用原子类型，禁止裸 uint32_t++ */
typedef _Atomic uint32_t AtomicU32;
typedef _Atomic uint64_t AtomicU64;
typedef _Atomic bool     AtomicBool;

static inline void mtx_init(pthread_mutex_t *m)
{
    pthread_mutex_init(m, NULL);
}
static inline void mtx_destroy(pthread_mutex_t *m)
{
    pthread_mutex_destroy(m);
}
#define MTX_LOCK(m)    pthread_mutex_lock(m)
#define MTX_UNLOCK(m)  pthread_mutex_unlock(m)

/* 守卫式作用域加锁：配合 pthread_cleanup 过于繁琐，这里用显式成对宏 */
static inline void atomic_store_u32(AtomicU32 *a, uint32_t v) { atomic_store_explicit(a, v, memory_order_relaxed); }
static inline uint32_t atomic_load_u32(const AtomicU32 *a)    { return atomic_load_explicit(a, memory_order_relaxed); }
static inline uint32_t atomic_inc_u32(AtomicU32 *a)           { return atomic_fetch_add_explicit(a, 1, memory_order_relaxed); }
static inline uint32_t atomic_dec_u32(AtomicU32 *a)           { return atomic_fetch_sub_explicit(a, 1, memory_order_relaxed); }
static inline uint32_t atomic_add_u32(AtomicU32 *a, uint32_t v) { return atomic_fetch_add_explicit(a, v, memory_order_relaxed); }

#endif
