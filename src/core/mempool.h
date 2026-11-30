/**
 * mempool
 * 固定大小块内存池，堆分配，支持多独立实例
 *
 * 修复点（原实现问题 1 与问题 3）：
 *   1) MEMPOOL_BLOCK_SIZE 从 1024 提到 2048，与 protocol/packet_ext.h 的
 *      PKT_MAX_BODY_LEN 对齐：真模型回复比 Mock 长，1024 会被 parser 判成
 *      超限包直接断连（原代码 ai_reply[256] + 头 16B 虽没超，但一接长回复即断）。
 *   2) 提供两种池：mempool_create（互斥锁保护，全局兜底池用）与
 *      mempool_create_unsync（单线程独占，worker 私有池用，零锁开销）。
 *      master/worker 架构下每 worker 一个私有池是首选，全局共享只在池耗尽时回退。
 *   3) 新增 mempool_block_size() / mempool_in_use()，供发送侧校验
 *      「body_len 是否放得进一块」，从源头杜绝越界写。
 */
#ifndef MEMPOOL_H
#define MEMPOOL_H
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#ifdef __cplusplus
extern "C" {
#endif

/* 与 protocol/packet_ext.h 的 PKT_MAX_BODY_LEN 保持一致，改一处要改两处 */
#define MEMPOOL_BLOCK_SIZE    2048U

/* 内存块链表头部 */
typedef struct MemBlockHeader {
    bool used;
    struct MemBlockHeader *next;
} MemBlockHeader;

/* 内存池统计信息 */
typedef struct {
    uint32_t total;
    uint32_t free;
    uint32_t alloc_cnt;
    uint32_t free_cnt;
    uint32_t fail_cnt;     /* 新增：池耗尽次数，是容量告警指标 */
} MempoolStat;

typedef struct Mempool Mempool;

/* 创建线程安全内存池（跨线程共享时使用，内部加锁） */
Mempool* mempool_create(uint32_t block_cnt);

/* 创建无锁内存池（仅单个 reactor 线程访问时使用，性能路径） */
Mempool* mempool_create_unsync(uint32_t block_cnt);

/* 销毁内存池，释放全部资源 */
void mempool_destroy(Mempool *mp);

/* 从内存池分配一块内存，失败返回 NULL（调用方必须判空并走背压） */
void *mempool_alloc(Mempool *mp);

/* 将内存块归还内存池 */
void mempool_free(Mempool *mp, void *ptr);

/* 获取内存池统计数据 */
void mempool_get_stat(Mempool *mp, MempoolStat *stat);

/* 单块可用字节数 */
uint32_t mempool_block_size(const Mempool *mp);

/* 校验 ptr 是否属于该池（防止把 malloc 出来的内存误还给池） */
bool mempool_owns(const Mempool *mp, const void *ptr);

#ifdef __cplusplus
}
#endif
#endif
