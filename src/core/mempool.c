/**
 * mempool实现
 * 空闲链表管理固定大小内存块
 *
 * 修复点（原实现问题 1）：
 *   原实现 free_list / stat 完全无同步，而 mempool_alloc 由 master 线程
 *   （tcp_conn_create）和 worker 线程（收包、回包）同时调用：
 *     - hdr->next 与 mp->free_list 的读改写非原子，两个线程会拿到同一块，
 *       表现为「回复内容互相串包」这类极难复现的线上故障；
 *     - stat.free-- 丢更新，统计与真实值背离。
 *   现在：共享池用 mutex 保护整条空闲链表；单线程独占池走无锁快路径。
 */
#include "core/mempool.h"
#include "core/log.h"
#include "core/lock.h"
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>

/* 完整内存块结构，头部+用户可用数据区 */
typedef struct {
    MemBlockHeader hdr;
    uint8_t data[MEMPOOL_BLOCK_SIZE];
} MemBlock;

struct Mempool {
    uint32_t block_cnt;
    MemBlock *blocks;
    MemBlockHeader *free_list;
    MempoolStat stat;
    bool thread_safe;
    pthread_mutex_t mtx;
};

static Mempool *mempool_new(uint32_t block_cnt, bool thread_safe)
{
    if (block_cnt == 0)
    {
        LOG_WARN("mempool_create block_cnt zero");
        return NULL;
    }
    Mempool *mp = calloc(1, sizeof(Mempool));
    if (!mp)
    {
        return NULL;
    }
    mp->blocks = calloc(block_cnt, sizeof(MemBlock));
    if (!mp->blocks)
    {
        free(mp);
        return NULL;
    }
    mp->block_cnt = block_cnt;
    mp->free_list = NULL;
    mp->stat.total = block_cnt;
    mp->stat.free = block_cnt;
    mp->thread_safe = thread_safe;
    if (thread_safe)
    {
        mtx_init(&mp->mtx);
    }

    for (int i = (int)block_cnt - 1; i >= 0; i--)
    {
        MemBlockHeader *h = &mp->blocks[i].hdr;
        h->used = false;
        h->next = mp->free_list;
        mp->free_list = h;
    }
    LOG_INFO("mempool_create ok, block_size=%u, block_cnt=%u, thread_safe=%d",
             MEMPOOL_BLOCK_SIZE, block_cnt, (int)thread_safe);
    return mp;
}

Mempool *mempool_create(uint32_t block_cnt)
{
    return mempool_new(block_cnt, true);
}

Mempool *mempool_create_unsync(uint32_t block_cnt)
{
    return mempool_new(block_cnt, false);
}

void mempool_destroy(Mempool *mp)
{
    if (!mp)
    {
        return;
    }
    if (mp->thread_safe)
    {
        mtx_destroy(&mp->mtx);
    }
    if (mp->stat.free != mp->stat.total)
    {
        LOG_WARN("mempool_destroy with leaked blocks: free=%u total=%u",
                 mp->stat.free, mp->stat.total);
    }
    free(mp->blocks);
    free(mp);
    LOG_INFO("mempool_destroy done");
}

void *mempool_alloc(Mempool *mp)
{
    if (!mp)
    {
        return NULL;
    }
    bool ts = mp->thread_safe;
    if (ts)
    {
        MTX_LOCK(&mp->mtx);
    }
    /* 修复：空池不再 assert 终止进程，返回 NULL 交给上层做背压/降级 */
    MemBlockHeader *hdr = mp->free_list;
    if (hdr == NULL)
    {
        mp->stat.fail_cnt++;
        if (ts)
        {
            MTX_UNLOCK(&mp->mtx);
        }
        LOG_WARN("mempool alloc fail: no free block, total=%u", mp->stat.total);
        return NULL;
    }
    mp->free_list = hdr->next;
    hdr->used = true;
    hdr->next = NULL;
    mp->stat.free--;
    mp->stat.alloc_cnt++;
    if (ts)
    {
        MTX_UNLOCK(&mp->mtx);
    }
    MemBlock *b = (MemBlock *)hdr;
    return &b->data[0];
}

void mempool_free(Mempool *mp, void *ptr)
{
    if (!mp || ptr == NULL)
    {
        LOG_WARN("mempool_free null ptr");
        return;
    }
    MemBlock *b = (MemBlock *)((uint8_t *)ptr - offsetof(MemBlock, data));
    if (b < mp->blocks || b >= mp->blocks + mp->block_cnt)
    {
        /* 修复：越界指针还回池会破坏空闲链表，这里直接拒绝并告警 */
        LOG_ERROR("mempool_free ptr not in pool range, ignore");
        return;
    }
    bool ts = mp->thread_safe;
    if (ts)
    {
        MTX_LOCK(&mp->mtx);
    }
    MemBlockHeader *hdr = &b->hdr;
    if (hdr->used == false)
    {
        if (ts)
        {
            MTX_UNLOCK(&mp->mtx);
        }
        LOG_ERROR("mempool double free detected!");
        return;
    }
    hdr->used = false;
    hdr->next = mp->free_list;
    mp->free_list = hdr;
    mp->stat.free++;
    mp->stat.free_cnt++;
    if (ts)
    {
        MTX_UNLOCK(&mp->mtx);
    }
    LOG_DEBUG("mempool free block back to freelist");
}

void mempool_get_stat(Mempool *mp, MempoolStat *stat)
{
    if (!mp || !stat)
    {
        return;
    }
    if (mp->thread_safe)
    {
        MTX_LOCK(&mp->mtx);
    }
    *stat = mp->stat;
    if (mp->thread_safe)
    {
        MTX_UNLOCK(&mp->mtx);
    }
}

uint32_t mempool_block_size(const Mempool *mp)
{
    (void)mp;
    return MEMPOOL_BLOCK_SIZE;
}

bool mempool_owns(const Mempool *mp, const void *ptr)
{
    if (!mp || ptr == NULL)
    {
        return false;
    }
    const MemBlock *b = (const MemBlock *)((const uint8_t *)ptr - offsetof(MemBlock, data));
    return b >= mp->blocks && b < mp->blocks + mp->block_cnt;
}
