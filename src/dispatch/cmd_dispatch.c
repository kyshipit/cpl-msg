/**
 * cmd_dispatch实现
 * 静态命令表映射cmd与处理函数（对齐版）
 *
 * 与上一版的两处实质修正（对上新给的 tcp_conn/session 才成立）：
 *   1) 回投回调不再解引用 hctx->conn：连接在推理期间关闭时该指针已随
 *      tcp_conn_destroy 释放，原写法是 use-after-free。现在只带 fd + conn_id，
 *      进 reactor 线程后从 fd_map 取连接本体并四重校验
 *      （cb 类型 / reactor 归属 / fd 一致 / conn_id 一致），任一不符即丢弃结果。
 *   2) 会话查找改走 conn->sess 反向引用（O(1)，且不再有跨线程遍历链表的窗口），
 *      并加单连接在途上限，防止一个客户端刷爆推理队列。
 */
#include "dispatch/cmd_dispatch.h"
#include "protocol/packet_ext.h"
#include "core/log.h"
#include "core/mempool.h"
#include "net/tcp_conn.h"
#include "net/reactor.h"
#include "net/service_ctx.h"
#include "ai/infer_pool.h"
#include "ai/tinyml.h"
#include "ai/embed.h"
#include "ai/ai_backend.h"
#include "session/session.h"
#include <string.h>
#include <stdlib.h>

static void cmd_ping_handler(const MsgHeader *hdr, const uint8_t *body, void *ud);
static void cmd_echo_handler(const MsgHeader *hdr, const uint8_t *body, void *ud);
static void cmd_ai_text_handler(const MsgHeader *hdr, const uint8_t *body, void *ud);
static void cmd_ai_stream_handler(const MsgHeader *hdr, const uint8_t *body, void *ud);
static void cmd_unknown_handler(const MsgHeader *hdr, const uint8_t *body, void *ud);

/* 业务命令静态注册表 */
static CmdEntry g_cmd_table[] = {
    {CMD_PING,       cmd_ping_handler,       "PING"},
    {CMD_ECHO,       cmd_echo_handler,       "ECHO"},
    {CMD_AI_TEXT,    cmd_ai_text_handler,    "AI_TEXT"},
    {CMD_AI_STREAM,  cmd_ai_stream_handler,  "AI_STREAM"},
};
static const uint32_t g_cmd_table_cnt = sizeof(g_cmd_table) / sizeof(g_cmd_table[0]);

/* 取当前服务上下文的推理池（实现见 net/master_worker.c） */
extern InferPool *svc_infer_pool(struct ServiceCtx *svc);

/* 发送错误包 */
static void send_err(TcpConn *conn, uint32_t cmd, uint32_t seq, ErrCode code)
{
    if (conn == NULL)
        return;
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%u:%d", cmd, (int)code);
    if (n <= 0)
        return;
    if (!tcp_conn_send_pkt(conn, CMD_ERR, seq, (const uint8_t *)buf, (uint32_t)n))
        LOG_WARN("send ERR pkt failed cmd=%u code=%d", cmd, (int)code);
}

/* ping命令处理，直接回包 */
static void cmd_ping_handler(const MsgHeader *hdr, const uint8_t *body, void *ud)
{
    HandlerCtx *hctx = (HandlerCtx *)ud;
    (void)body;
    if (hctx == NULL || hctx->conn == NULL)
        return;
    LOG_INFO("PING fd=%d seq=%u", hctx->conn->fd, hdr->seq);
    tcp_conn_send_pkt(hctx->conn, CMD_PING, hdr->seq, NULL, 0);
}

/* echo命令处理，原样返回包体 */
static void cmd_echo_handler(const MsgHeader *hdr, const uint8_t *body, void *ud)
{
    HandlerCtx *hctx = (HandlerCtx *)ud;
    if (hctx == NULL || hctx->conn == NULL)
        return;
    if (hdr->body_len == 0 || body == NULL)
    {
        LOG_WARN("ECHO body empty");
        send_err(hctx->conn, CMD_ECHO, hdr->seq, ERR_BAD_PROTO);
        return;
    }
    if (hdr->body_len > PKT_SAFE_BODY_LEN)
    {
        LOG_WARN("ECHO body too large %u", hdr->body_len);
        send_err(hctx->conn, CMD_ECHO, hdr->seq, ERR_OVERSIZE);
        return;
    }
    LOG_DEBUG("dispatch: handle ECHO, seq=%u, body_len=%u", hdr->seq, hdr->body_len);
    tcp_conn_send_pkt(hctx->conn, CMD_ECHO, hdr->seq, body, hdr->body_len);
}

/* 回复正文下发统一交给传输层：单帧 or CMD_AI_STREAM 分帧 */
static void deliver_reply(TcpConn *conn, uint32_t seq, const char *reply, uint32_t rlen)
{
    if (!tcp_conn_send_reply(conn, seq, reply, rlen))
        LOG_WARN("deliver_reply failed fd=%d seq=%u len=%u", conn->fd, seq, rlen);
}

/*
 * 回投任务：在连接所属 reactor 线程内执行，这里才允许碰 conn 与 fd。
 * 不持有 conn 裸指针：连接可能已在推理期间销毁，指针失效。
 */
static void ai_infer_done(InferReq *req, void *ud)
{
    HandlerCtx *hctx = (HandlerCtx *)ud;
    Reactor *r = req->owner;
    TcpConn *conn = NULL;

    if (r != NULL && req->fd >= 0 && req->fd < REACTOR_FD_MAP_SIZE)
    {
        ReactorFdEntry *ent = &r->fd_map[req->fd];
        if (ent->cb == reactor_io_cb && ent->ud != NULL)
        {
            TcpConn *c = (TcpConn *)ent->ud;
            if (c->reactor == r && c->fd == req->fd && c->conn_id == req->conn_id)
                conn = c;
        }
    }

    if (conn == NULL || conn->closed)
    {
        /* 连接已回收或 fd 已复用给新连接：结果作废，但会话计数要还 */
        LOG_INFO("infer result dropped: conn gone, fd=%d conn_id=%llu seq=%u",
                 req->fd, (unsigned long long)req->conn_id, req->seq);
        free(hctx);
        return;
    }

    if (hctx->sess_mgr != NULL && conn->sess != NULL)
        session_release_inflight(conn->sess);

    const char *reply = req->reply.text;
    uint32_t rlen = req->reply.len;
    if (rlen == 0)
    {
        reply = "AI未产出内容";
        rlen = (uint32_t)strlen(reply);
    }

    if (conn->sess != NULL)
        session_append_msg(conn->sess, false, reply);

    deliver_reply(conn, req->seq, reply, rlen);

    /* 元信息包：意图/置信度/耗时/命中档位，客户端可直接打印，便于观测 */
    char meta[160];
    int mn = snprintf(meta, sizeof(meta),
                      "intent=%s prob=%.2f tier=%s cost_us=%u kb=%d turn=%u",
                      tinyml_class_name(req->reply.intent), (double)req->reply.intent_prob,
                      ai_tier_name(req->reply.tier), req->reply.cost_us,
                      req->reply.kb_score_x1000, req->turn);
    if (mn > 0)
        tcp_conn_send_pkt(conn, CMD_AI_META, req->seq, (const uint8_t *)meta, (uint32_t)mn);

    LOG_INFO("AI reply sent fd=%d conn_id=%llu seq=%u len=%u tier=%s intent=%s cost_us=%u",
             conn->fd, (unsigned long long)conn->conn_id, req->seq, rlen,
             ai_tier_name(req->reply.tier), tinyml_class_name(req->reply.intent),
             req->reply.cost_us);
    free(hctx);
}

/* ai_text命令处理：只入队，立即返回 reactor 事件循环 */
static void cmd_ai_text_handler(const MsgHeader *hdr, const uint8_t *body, void *ud)
{
    HandlerCtx *hctx = (HandlerCtx *)ud;
    if (hctx == NULL || hctx->conn == NULL)
        return;
    TcpConn *conn = hctx->conn;
    SessionMgr *sess_mgr = hctx->sess_mgr;

    if (!hdr || body == NULL || hdr->body_len == 0)
    {
        LOG_WARN("AI_TEXT empty body");
        send_err(conn, CMD_AI_TEXT, hdr ? hdr->seq : 0, ERR_BAD_PROTO);
        return;
    }
    if (hdr->body_len > PKT_SAFE_BODY_LEN)
    {
        LOG_WARN("AI_TEXT body too large %u", hdr->body_len);
        send_err(conn, CMD_AI_TEXT, hdr->seq, ERR_OVERSIZE);
        return;
    }

    /* 会话优先用连接上的反向引用，取不到再兜底查表（兼容未走 session_create 的路径） */
    Session *sess = (conn->sess != NULL) ? conn->sess
                                         : session_find_by_conn(sess_mgr, conn);
    if (!sess)
    {
        LOG_WARN("no session for this conn fd=%d", conn->fd);
        send_err(conn, CMD_AI_TEXT, hdr->seq, ERR_NO_SESSION);
        return;
    }

    char user_msg[INFER_QUERY_MAX];
    uint32_t copy_len = hdr->body_len;
    if (copy_len >= sizeof(user_msg))
        copy_len = sizeof(user_msg) - 1;
    memcpy(user_msg, body, copy_len);
    user_msg[copy_len] = '\0';

    session_append_msg(sess, true, user_msg);
    uint32_t round = session_turn(sess);

    InferPool *pool = svc_infer_pool(hctx->svc_ctx);
    if (pool == NULL)
    {
        /* 未启用推理池时退回同步路径，保证功能可用 */
        AiReply rep;
        ai_backend_answer(user_msg, copy_len, round, &rep);
        session_append_msg(sess, false, rep.text);
        deliver_reply(conn, hdr->seq, rep.text, rep.len);
        return;
    }

    /* 单连接在途上限：不限制的话一个客户端就能把队列填满，别人全被 reject */
    if (!session_try_acquire_inflight(sess, SESSION_MAX_INFLIGHT))
    {
        LOG_WARN("conn fd=%d inflight limit %u reached", conn->fd, SESSION_MAX_INFLIGHT);
        send_err(conn, CMD_AI_TEXT, hdr->seq, ERR_QUEUE_FULL);
        return;
    }

    InferReq *req = infer_req_new(user_msg, copy_len, round, hdr->seq,
                                  conn->fd, conn->conn_id, conn->reactor);
    if (req == NULL)
    {
        session_release_inflight(sess);
        send_err(conn, CMD_AI_TEXT, hdr->seq, ERR_POOL_EXHAUSTED);
        return;
    }
    HandlerCtx *task_ctx = (HandlerCtx *)calloc(1, sizeof(HandlerCtx));
    if (task_ctx == NULL)
    {
        session_release_inflight(sess);
        infer_req_free(req);
        send_err(conn, CMD_AI_TEXT, hdr->seq, ERR_POOL_EXHAUSTED);
        return;
    }
    *task_ctx = *hctx;

    if (infer_pool_submit(pool, req, ai_infer_done, task_ctx) != 0)
    {
        session_release_inflight(sess);
        free(task_ctx);
        infer_req_free(req);
        send_err(conn, CMD_AI_TEXT, hdr->seq, ERR_QUEUE_FULL);
        return;
    }
    LOG_DEBUG("AI_TEXT queued fd=%d conn_id=%llu seq=%u len=%u",
              conn->fd, (unsigned long long)conn->conn_id, hdr->seq, copy_len);
}

/* AI_STREAM：客户端主动请求分帧下发（预留给真模型 token 流） */
static void cmd_ai_stream_handler(const MsgHeader *hdr, const uint8_t *body, void *ud)
{
    HandlerCtx *hctx = (HandlerCtx *)ud;
    if (hctx == NULL || hctx->conn == NULL)
        return;
    if (!hdr || body == NULL || hdr->body_len == 0)
    {
        send_err(hctx->conn, CMD_AI_STREAM, hdr ? hdr->seq : 0, ERR_BAD_PROTO);
        return;
    }
    /* 目前与 AI_TEXT 同链路，产出后按帧下发 */
    cmd_ai_text_handler(hdr, body, ud);
}

/* 未知命令处理 */
static void cmd_unknown_handler(const MsgHeader *hdr, const uint8_t *body, void *ud)
{
    (void)body;
    HandlerCtx *hctx = (HandlerCtx *)ud;
    LOG_WARN("dispatch: unknown cmd %u, seq=%u", hdr->cmd, hdr->seq);
    if (hctx != NULL && hctx->conn != NULL)
        send_err(hctx->conn, hdr->cmd, hdr->seq, ERR_UNKNOWN_CMD);
}

/* 分发入口，遍历命令表执行对应handler */
bool cmd_dispatch(const struct MsgHeader *hdr, const uint8_t *body, void *user_data)
{
    if (hdr == NULL || user_data == NULL)
    {
        LOG_ERROR("dispatch null pointer");
        return false;
    }
    for (uint32_t i = 0; i < g_cmd_table_cnt; i++)
    {
        if (g_cmd_table[i].cmd == hdr->cmd)
        {
            LOG_DEBUG("dispatch match cmd=%u [%s]", hdr->cmd, g_cmd_table[i].name);
            g_cmd_table[i].handler(hdr, body, user_data);
            return true;
        }
    }
    cmd_unknown_handler(hdr, body, user_data);
    return false;
}

/* 打印命令表就绪日志 */
void cmd_dispatch_register_table(void)
{
    for (uint32_t i = 0; i < g_cmd_table_cnt; i++)
    {
        /* 命令号必须落在 8 位内，否则落包静默截断（本轮就踩过 1002 -> 234） */
        if (g_cmd_table[i].cmd > 0xFFu)
            LOG_ERROR("cmd table entry %u [%s] exceeds uint8_t field",
                      g_cmd_table[i].cmd, g_cmd_table[i].name);
    }
    LOG_INFO("cmd dispatch table ready, total %u cmds", g_cmd_table_cnt);
}
