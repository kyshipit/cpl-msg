/**
 * session
 * 会话管理，保存每个连接对话历史，支持会话过期清理（对齐版）
 *
 * 原实现问题：SessionMgr 链表在 master 线程 create、worker 线程 find/destroy、
 * 定时线程 scan_expire，全程无锁；且 scan 里直接 free(cur)，
 * 而 cur->bind_conn 正被 worker 线程使用 —— 会话被回收后连接侧拿到野指针。
 *
 * 对齐方案：
 *   1) 链表操作（create/find/destroy/scan）统一持 mgr->mtx；
 *   2) 过期回收不在定时器线程 free，而是把「关闭连接」任务回投到该连接所属 reactor 线程，
 *      由 reactor 线程走 tcp_conn_destroy -> close_cb -> session_destroy 正常析构；
 *   3) last_active / inflight 改成原子量，跨线程可见；
 *   4) 历史用环形缓冲，append 由 O(n) memmove 变 O(1)。
 */
#ifndef SESSION_H
#define SESSION_H
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#include "core/lock.h"
#ifdef __cplusplus
extern "C" {
#endif

struct TcpConn;
struct Reactor;

#define SESSION_ID_LEN        32U
#define SESSION_MAX_HISTORY   16U
#define SESSION_MSG_CONTENT_LEN 256U
#define SESSION_EXPIRE_MS     (5U * 60U * 1000U)   /* 5 分钟无活动回收 */
#define SESSION_MAX_INFLIGHT  32U                  /* 单连接在途推理上限，防刷爆全局队列 */
#define SESSION_REAP_BATCH    128U                 /* 单轮最多回收多少条 */

// 单条聊天消息
typedef struct SessionMsg {
    bool is_user;
    char content[SESSION_MSG_CONTENT_LEN];
} SessionMsg;

// 会话实例，绑定tcp连接，保存对话历史
typedef struct Session {
    char sid[SESSION_ID_LEN];
    uint64_t create_ts;
    AtomicU64 last_active_ts;         /* reactor 线程写、定时器线程读 */
    struct TcpConn *bind_conn;        /* 仅连接所属 reactor 线程可解引用 */
    struct Reactor *owner_reactor;    /* 回收任务回投目标（指针本身只读安全） */
    int bind_fd;
    uint64_t conn_id;
    uint32_t msg_cnt;                 /* 累计写入条数，含被覆盖的 */
    uint32_t turn_cnt;                /* 用户提问轮次 */
    AtomicU32 inflight;               /* 在途推理请求数 */
    bool reap_pending;                /* 已投递回收任务，勿重复投递 */
    uint32_t hist_head;
    uint32_t hist_cnt;
    SessionMsg history[SESSION_MAX_HISTORY];
    struct Session *next;
} Session;

// 会话管理器，链表 + 互斥锁管理全部session
typedef struct SessionMgr {
    pthread_mutex_t mtx;
    bool mgr_destroyed;               /* 幂等保护：重复 destroy 不再 destroy mutex */
    uint64_t expire_ms;               /* 运行期可调的会话空闲回收阈值，便于压测与不同业务复用 */
    struct Session *head;
    uint32_t total_cnt;
    AtomicU64 create_cnt;
    AtomicU64 reap_cnt;
} SessionMgr;

typedef struct SessionStat {
    uint32_t alive;
    uint64_t created;
    uint64_t reaped;
} SessionStat;

// 初始化会话管理器
void session_mgr_init(SessionMgr *mgr);

// 设置会话空闲回收阈值（0 表示恢复默认 SESSION_EXPIRE_MS）
void session_mgr_set_expire(SessionMgr *mgr, uint64_t expire_ms);
uint64_t session_mgr_get_expire(const SessionMgr *mgr);

// 销毁管理器，释放全部session
void session_mgr_destroy(SessionMgr *mgr);

// 创建新会话，绑定tcp连接（同时写 conn->sess 反向引用）
Session *session_create(SessionMgr *mgr, struct TcpConn *conn);

// 通过tcp连接查找对应session
Session *session_find_by_conn(SessionMgr *mgr, struct TcpConn *conn);

// 通过session id查找会话
Session *session_find_by_sid(SessionMgr *mgr, const char *sid);

// 追加一条聊天消息到会话历史
void session_append_msg(Session *s, bool is_user, const char *text);

// 刷新活跃度（任意入向流量都算活跃）
void session_touch_conn(struct TcpConn *conn);
void session_touch(Session *s);

// 在途推理计数：返回 true 表示还有额度
bool session_try_acquire_inflight(Session *s, uint32_t limit);
void session_release_inflight(Session *s);
uint32_t session_inflight(const Session *s);

// 取当前用户轮次（用于话术轮换）
uint32_t session_turn(const Session *s);

// 解除会话与tcp连接绑定（不销毁会话）
void session_unbind_conn(Session *s);

// 销毁指定会话
void session_destroy(SessionMgr *mgr, Session *s);

// 扫描超时会话：把关闭动作回投到各连接所属 reactor 线程执行
void session_scan_expire(SessionMgr *mgr, uint64_t now_ms, uint64_t expire_ms);

// 观测
void session_get_stat(SessionMgr *mgr, SessionStat *out);

#ifdef __cplusplus
}
#endif
#endif
