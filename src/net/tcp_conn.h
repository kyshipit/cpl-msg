/**
 * tcp_conn
 * 单条tcp连接上下文封装，管理读写缓冲区、parser解析器（对齐版）
 *
 * 对齐要点：
 *   1) 新增 conn_id：与 fd 一起构成推理结果回投的双重校验凭据（fd 会复用）。
 *   2) 发送缓冲按 PKT_HDR_BYTES + PKT_MAX_BODY_LEN 定尺（原 512 装不下一条 AI 回复，
 *      tcp_conn_send_pkt 直接返回 overflow，客户端表现为「没回复」）。
 *   3) 心跳超时 10s -> 60s：原值比人敲一句话还短，空闲即被踢。
 *   4) 明确「销毁只发生在连接所属 reactor 线程」的纪律：
 *      on_read / on_write / send_pkt 内部一律不调用 tcp_conn_destroy，
 *      只上报状态，避免 handler 里关连接后调用方继续访问已释放内存。
 */
#ifndef TCP_CONN_H
#define TCP_CONN_H
#include <stdint.h>
#include <stdbool.h>
#include "protocol/parser.h"
#include "core/mempool.h"
#ifdef __cplusplus
extern "C" {
#endif

struct TcpConn;
struct ServiceCtx;
struct SessionMgr;
struct Session;
struct Reactor;

#define TCP_CONN_HEARTBEAT_TIMEOUT_SEC 60U
#define TCP_CONN_SEND_BUF_SIZE  (PKT_HDR_BYTES + PKT_MAX_BODY_LEN)   /* 2056 */
#define TCP_CONN_READ_BUF_SIZE  2048U
/* 单次 EPOLLET 可读事件里最多连续 recv 轮数，超过则 re-arm 让出事件循环 */
#define TCP_CONN_MAX_READ_LOOPS 8U
/* 发送缓冲水位超过该比例即视为背压，新包直接丢弃并计数 */
#define TCP_CONN_SEND_HIGH_WMK  (TCP_CONN_SEND_BUF_SIZE * 3 / 4)

// 连接关闭回调原型
typedef void (*TcpConnCloseCb)(struct TcpConn *conn, void *user_data);

// 连接级观测计数
typedef struct TcpConnStat {
    uint64_t bytes_in;
    uint64_t bytes_out;
    uint64_t pkt_in;
    uint64_t pkt_out;
    uint64_t pkt_drop;        // 缓冲不足/背压被丢弃的出包
    uint64_t recv_again;      // 达到读取轮数上限主动让出
    uint64_t write_again;     // 内核缓冲满，靠 EPOLLOUT 续写
    uint64_t close_timeout;
    uint64_t close_error;
} TcpConnStat;

typedef struct TcpConn {
    int fd;
    uint64_t conn_id;                 // 新增：全局唯一连接标识
    Parser parser;
    uint8_t send_buf[TCP_CONN_SEND_BUF_SIZE];
    uint32_t send_len;
    uint64_t last_recv_ts;
    uint32_t idle_timeout_sec;
    bool closed;
    bool close_req;                   // handler 请求断开，由 IO 回调统一执行
    TcpConnCloseCb close_cb;
    void *close_cb_ud;
    struct ServiceCtx *svc_ctx;
    struct SessionMgr *sess_mgr;
    struct Session *sess;             // 反向引用，O(1) 取会话，不再走链表
    struct Reactor *reactor;
    TcpConnStat stat;
} TcpConn;

// 兜底发号器：即使调用方（master_worker）忘记赋 conn_id 也保证唯一
uint64_t tcp_conn_next_id(void);

// 创建tcp连接对象，初始化parser（conn_id 由本函数预置，master 可覆盖）
TcpConn *tcp_conn_create(int fd, struct ServiceCtx *svc_ctx, Mempool *mp,
                         TcpConnCloseCb close_cb, void *cb_ud);

// 销毁tcp连接：摘 epoll -> 取消在途推理 -> 关 fd -> 回调 -> 释放
void tcp_conn_destroy(TcpConn *conn);

// 处理socket读事件，循环读取直到 EAGAIN；返回 false 表示上层应关闭连接
bool tcp_conn_on_read(TcpConn *conn);

// 处理socket写事件；返回 false 表示写方向已不可用，上层应关闭连接
bool tcp_conn_on_write(TcpConn *conn);

// 组装数据包追加到发送缓冲区，管理EPOLLOUT事件开关
bool tcp_conn_send_pkt(TcpConn *conn, uint32_t cmd, uint32_t seq,
                       const uint8_t *body, uint32_t body_len);

/* 回复正文统一下发：<= PKT_SAFE_BODY_LEN 走单帧 CMD_AI_TEXT，
 * 更长则自动切 CMD_AI_STREAM 分帧（StreamHdr 带 req_seq/offset/final）。
 * 放在传输层而不是业务层，是为了能脱离服务进程单测（socketpair 即可）。 */
bool tcp_conn_send_reply(TcpConn *conn, uint32_t seq, const char *text, uint32_t len);

// 根据当前时间戳检测连接心跳是否超时
bool tcp_conn_check_timeout(TcpConn *conn, uint64_t now_ms);

// 在 reactor 线程内清扫空闲连接（由 service_ctx 定时回投）
void tcp_conn_sweep_task(void *ud);
// 把一次清扫投递到指定 reactor；返回 0 成功
int tcp_conn_post_sweep(struct Reactor *r, uint32_t idle_sec);

/* 入向包路由钩子：由上层（service_ctx 组合根）注册。
 * 传输层原来在 parser 回调里直接调 cmd_dispatch()，net 层于是硬依赖 dispatch 层，
 * 单测里链 tcp_conn.c 就必须把整棵 dispatch + ai 树带上。改成注册式后 net 层自洽。 */
typedef void (*TcpConnPktFn)(struct TcpConn *conn, const MsgHeader *hdr,
                             const uint8_t *body, void *user_data);
void tcp_conn_set_default_packet_sink(TcpConnPktFn fn, void *user_data);

/* 连接销毁通知钩子：由上层（service_ctx）注册，用来取消该连接在途的推理请求。
 * 这样传输层不必知道 ai/infer_pool 的存在——原来 tcp_conn.c 直接调 svc_infer_pool()，
 * 是 net 层反向依赖上层，单测里必须把整棵 ai + dispatch 树链上才能链接。 */
typedef void (*TcpConnGoneFn)(uint64_t conn_id, void *user_data);
void tcp_conn_set_gone_hook(TcpConnGoneFn fn, void *user_data);

// 用 reactor_add 注册连接，并同时记录 conn->reactor
int tcp_conn_attach(TcpConn *conn, struct Reactor *r, uint32_t events);

// reactor IO事件回调入口函数
void reactor_io_cb(int fd, uint32_t events, void *arg);

#ifdef __cplusplus
}
#endif
#endif
