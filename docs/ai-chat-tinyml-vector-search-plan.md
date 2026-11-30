AI 聊天服务端进度评估与 TinyML 推理、向量检索扩展实施方案

评估对象：C 语言 master-worker 多 reactor epoll 聊天服务（含二进制协议网关与规则 AI）

报告日期：2026 年 11 月 29 日　　版本：v1.0　　结论性质：代码走查 + 实施路线

目　录

**一、进度总览 3**

（一）模块完成度 3

（二）已具备的可扩展条件 5

**二、代码走查发现的关键问题 5**

（一）P0：阻断 TinyML 与向量检索落地的四项 5

（二）P1：正确性与健壮性 8

（三）P2：工程质量 9

**三、扩展总体架构 10**

（一）能力分层与后端抽象 10

（二）线程模型与一次请求的完整流转 11

（三）内存与容量规划 12

（四）目录结构建议 13

**四、TinyML 推理落地路线 13**

（一）先界定概念边界 13

（二）模型选型建议 13

（三）三条集成路径对比 14

（四）量化与性能要点 14

（五）构建集成与降级路径 15

（六）可观测性埋点 15

**五、向量检索落地路线 16**

（一）按知识库规模选索引 16

（二）索引文件格式与内存布局 16

（三）并发与热更新（RCU 换索引，不阻塞 reactor） 17

（四）离线建库流水线 18

（五）RAG 组装与命中阈值 18

（六）与现有内存池的配合 19

**六、协议与客户端改造 19**

（一）命令扩展 19

（二）长回复的流式分帧 19

（三）错误码约定 20

（四）client.c 侧改造 20

**七、里程碑与工时 21**

**八、测试与验收方案 21**

（一）正确性 21

（二）性能压测矩阵 22

（三）效果指标 22

（四）稳定性 22

**九、本周即可落地的改动清单 23**

**附录　证据边界与说明 23**

本报告对已提供的 10 个源文件（core/log.\[ch\]、core/mempool.\[ch\]、net/reactor.c、net/master_worker.\[ch\]、dispatch/cmd_dispatch.\[ch\]、client.c）逐行走查后形成，先给进度结论，再给可执行的扩展路线。走查口径：网络框架（reactor、master-worker、命令分发、内存池、协议客户端）已达可演示状态；AI 侧目前只是 cmd_ai_text_handler 中 snprintf 拼出的 Mock 回复，TinyML 推理与向量检索的实际接入点尚不存在，需要先补 4 项地基（跨线程共享无同步、handler 内同步执行、回复体尺寸链路不匹配、生产构建日志被整体编译掉），再按 R0 到 R1 到 R2 三级能力渐进落地。

一、进度总览

（一）模块完成度

下表按可核验的代码事实给出各模块完成度。标注未提供源码的模块以调用点推断，不作为质量结论依据。

| **模块**                                             | **已实现要点（代码事实）**                                                                                                                   | **主要缺口 / 风险**                                                                                                                                                                                                        | **完成度** |
| ---------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ---------- |
| core/log                                             | 四级等级过滤、时间戳加文件行号、LOG_VAR 用 C11 \_Generic 做类型自适应打印                                                                    | log.h 中 #else 分支把 LOG_INFO/WARN/ERROR 全定义成 ((void)0)，非 DEBUG 构建无日志；log_write 直接 fprintf 到 stdout 且用 localtime()（静态缓冲区），多线程交错与竞争                                                       | 90%        |
| core/mempool                                         | 固定 1024B 块加空闲链表、O(1) 分配归还、used 标志检测重复释放、stat 统计、多实例支持                                                         | 无锁：mp->free_list 经 svc_ctx->mp 被多 reactor 线程共享即数据竞争；单块 1024B 不足以承载 embedding 与模型回复；无对齐保证                                                                                                 | 85%        |
| net/reactor                                          | epoll_wait 100ms 循环、fd_map 回调表、add/mod/del、eventfd 唤醒退出、is_self 防自等待死锁、收到退出事件立即 break                            | 无 timerfd 或时间轮（会话过期回收无驱动源）；未处理 EPOLLERR/EPOLLHUP；fd 越界时事件被静默丢弃；EPOLLET 下无 EPOLLOUT 挂载与发送高水位                                                                                     | 85%        |
| net/master_worker                                    | 监听加非阻塞加 REUSEADDR、accept4(SOCK_NONBLOCK)、轮询派发 worker、MAX_ONLINE_CONN 上限、连接销毁回调回收会话                                | session_create 与 online_conn_cnt++ 在 master 线程执行，连接 IO 却在 worker 线程，跨线程共享同一 sess_mgr 与 mempool；worker_num 未校验是否小于等于 MAX_WORKER；未设 TCP keepalive；master_worker_run 为空实现，无优雅退出 | 75%        |
| dispatch/cmd_dispatch                                | 静态命令表（PING/ECHO/AI_TEXT）加线性查表加未知命令兜底、HandlerCtx 携带 svc_ctx/conn/sess_mgr                                               | handler 同步执行且直接回包（阻塞 reactor 线程）；ai_reply\[256\] 与 1KB 块、1KB 收包缓冲构成尺寸天花板；无错误码、无限流与鉴权                                                                                             | 80%        |
| client                                               | 复用 parser 解析应答、后台收包线程、build_pkt 直接组 MsgHeader 并 packet_hton                                                                | g_seq 为 uint16_t 却写入 uint32_t seq；recv 返回 0 与小于 0 不区分（EINTR 当断线并 exit(0)）；rbuf 1024B 限制应答尺寸；无心跳与重连                                                                                        | 70%        |
| protocol / session / tcp_conn / service_ctx / server | 本次未提供源码，仅有头文件包含关系与调用点（parser_input、packet_hton、session_find_by_conn、tcp_conn_send_pkt、SESSION_MSG_CONTENT_LEN 等） | 无法核验粘包分包边界、包头字节序与结构体对齐、会话过期回收实现；client.c 直接把缓冲区强转为 MsgHeader 指针，若包头含位域且未加 packed 属性，存在跨端布局不一致风险                                                         | 未验证     |

（二）已具备的可扩展条件

· 命令表驱动：新增 AI 能力只需在 g_cmd_table 增加 CmdEntry，不动分发主流程；表项少于 16 条时线性查表开销可忽略。

· HandlerCtx 已带 svc_ctx：推理后端句柄、向量索引句柄、任务队列句柄可直接挂在 ServiceCtx 上，无需改动分发链路。

· Session 已带对话历史链表与 msg_cnt，RAG 拼接上下文时可直接取最近 N 轮。

· mempool 提供 mempool_get_stat，可直接做队列水位与内存泄漏埋点。

· reactor 已具备 eventfd 跨线程唤醒的机制雏形，为推理线程池回投 reactor 写包提供接入点（但见 3.2 的 efd 复用坑）。

二、代码走查发现的关键问题

（一）P0：阻断 TinyML 与向量检索落地的四项

1\. 跨线程共享状态无同步

master_accept_cb 在 master reactor 线程内执行 session_create(mw->sess_mgr, conn) 与 mw->online_conn_cnt++；随后该连接的读写在某个 worker reactor 线程完成（reactor_io_cb 到 cmd_dispatch 到 session_find_by_conn 与 session_append_msg）。同一个 SessionMgr 链表、同一个 mempool 的 free_list 以及 online_conn_cnt 被多线程无保护读写，轻则链表撕裂、计数错乱，重则同一块内存被两次分配给不同连接。

推荐方案 A：会话与内存池按 worker 归属，master 只做 accept 与 fd 移交，session_create 移到 worker 线程首次事件里执行；方案 B：sess_mgr 按 fd 分桶加轻量锁，每 worker 独占一个 mempool 实例。方案 A 改动小且无锁竞争，适合当前代码形态。

```
// 方案A要点：连接归属确定后，会话在该 worker 线程内创建
// master 线程：只做 accept、轮询选 worker、移交 fd
TcpConn *conn = tcp_conn_create(cfd, mw->svc_ctx,
                                wr->mp /* 该 worker 独占池 */, ...);
conn->owner = wr;                      // 记录归属 reactor
reactor_add(wr, conn->fd, EPOLLIN|EPOLLET, reactor_io_cb, conn);
```

```
// worker 线程首次可读事件内：session_create(wr->sess, conn);
// 在线连接数改为每 worker 独立计数 + 原子汇总，避免共享自增
```

2\. AI 处理在 reactor 线程内同步完成

cmd_ai_text_handler 当前是一气呵成：取 body、写历史、snprintf 回复、tcp_conn_send_pkt。Mock 是微秒级所以看不出问题；换成真实链路后单请求耗时为 embedding 1 至 5 毫秒、向量检索 1 至 10 毫秒、小模型生成 30 至 500 毫秒，期间该 worker reactor 上所有连接的事件都不再被处理；由于连接使用 EPOLLET 边缘触发，拖延期间内核不会补发通知，表现为整批连接同时卡顿甚至超时雪崩。

结论：任何超过 1 毫秒的 AI 计算都必须离开 reactor 线程。接入方式见第三章线程模型，handler 只做解析、入队、立即返回。

3\. 回复体尺寸链路不匹配

| **位置**       | **当前取值**                                          | **问题**                                          |
| -------------- | ----------------------------------------------------- | ------------------------------------------------- |
| cmd_dispatch.c | char ai_reply\[256\]                                  | 真实模型回复极易超过 256 字节，snprintf 直接截断  |
| mempool.h      | MEMPOOL_BLOCK_SIZE 1024，注释为与 parser 最大包体对齐 | embedding 单条 512 维 fp32 即 2KB；长回复无处安放 |
| client.c       | uint8_t rbuf\[1024\] 与 uint8_t buf\[512\]            | 超过 1KB 的应答会被截断或触发 parser 协议错误     |
| protocol       | 最大包体上限未在本次材料中给出                        | 必须与上面三处显式对齐，否则静默丢包              |

建议把 MAX_BODY 统一提到 8KB 并在 packet.h 以宏暴露，mempool 块尺寸、发送队列、客户端缓冲全部引用同一宏；生成类长回复走流式分帧（见第六章），不要靠加大单包解决。

4\. 生产构建没有日志，且日志本身非线程安全

log.h 的 #ifdef DEBUG 与 #else 分支把 LOG_DEBUG、LOG_INFO、LOG_WARN、LOG_ERROR 四个宏全部替换成 ((void)0)，而 log.c 已经实现运行时 g_log_level 过滤，两套机制冲突：不带 -DDEBUG 的构建跑起来完全没有输出，扩展期最需要的推理耗时、命中率、队列深度全部看不到。同时 log_write 每条日志多次 fprintf 到 stdout，多 reactor 加推理线程并发下必然交错；localtime() 返回静态缓冲区，多线程下不安全。

```
// log.h 建议：编译期只裁 LOG_DEBUG，其余交给运行时等级
#ifdef DEBUG
#define LOG_DEBUG(fmt, ...) log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#else
#define LOG_DEBUG(fmt, ...) ((void)0)
#endif
#define LOG_INFO(fmt, ...)  log_write(LOG_LEVEL_INFO,  __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)  log_write(LOG_LEVEL_WARN,  __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) log_write(LOG_LEVEL_ERROR, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
```

```
// log.c 建议：一次 snprintf 到线程局部缓冲后 fwrite，并用 localtime_r
static __thread char s_buf[512];
struct tm tm_buf; localtime_r(&now, &tm_buf);
```

（二）P1：正确性与健壮性

· 连接断开即销毁会话：conn_close_cb 里直接 session_destroy，对话历史随 TCP 断开清零，与会话管理与对话历史链表的设计目标冲突。需把连接级会话与用户级会话拆开：历史按 uid 或 session_id 保存，由过期回收器淘汰，而不是由断线触发。

· 会话过期回收无驱动源：reactor 只有 epoll_wait 的 100 毫秒轮询，没有 timerfd 或时间轮。建议每 reactor 挂一个 timerfd（1 秒 tick），顺带承担 AI 任务超时扫描与心跳检测。

· 发送侧无反压：未见每连接发送缓冲上限，大回复加慢客户端会把待发数据无界堆积。建议每连接高水位（如 256KB）超限即记日志并主动关连接；EPOLLET 下必须正确处理部分写，EAGAIN 后挂 EPOLLOUT。

· EPOLLERR 与 EPOLLHUP 未处理：对端半关时事件仍会到达，回调若只判 EPOLLIN 会空转或被忽略，需在 reactor_io_cb 显式判错并关闭连接。

· master_worker_init 缺参数校验：worker_num 未与 MAX_WORKER 取限（workers 数组会越界写）；reactor_add 返回值未检查；listen backlog 固定 128；未开 SO_KEEPALIVE 与 TCP_KEEPIDLE，半开连接会长期占满 MAX_ONLINE_CONN（当前仅 64）。

· 无优雅退出：master_worker_run 是空实现，SIGINT 与 SIGTERM 未接管。建议用 signalfd 注册进 master reactor：收到信号则关监听、通知 worker 排空、reactor_stop 后销毁。master_worker_destroy 中先关 listen、再停 worker、最后 session_mgr_destroy 的顺序是正确的，保留。

· client 细节：g_seq 类型与包头 seq 不一致；recv 未区分 EINTR；收包线程直接 exit(0) 终止进程，绕过 main 的收尾逻辑。

（三）P2：工程质量

· 缺单元测试：parser 的粘包分包半头边界、mempool 双重释放与耗尽、cmd_dispatch 未知命令与空 body，是最该固化的三个用例。

· 缺 sanitizer 构建目标：跨线程问题只有 -fsanitize=thread 与 address 能稳定暴露，建议在 CMake 加 tsan、asan 两个 option。

· 缺压测基线：没有并发、QPS、延迟基线数据，扩展后无法判断是否退化。

· 缺模型与索引的版本管理：无 model_hash、built_at 与维度校验，加载时不校验会导致越界读取。

三、扩展总体架构

（一）能力分层与后端抽象

把 AI 回复从 handler 里的一行 snprintf 抽成可替换后端，按能力分四级，逐档替换而不推翻骨架：

| **档位** | **能力**                                   | **单请求耗时（参考）** | **外部依赖**             | **落地期** |
| -------- | ------------------------------------------ | ---------------------- | ------------------------ | ---------- |
| R0       | 规则或模板回复（当前 Mock 的正式版）       | 小于 0.1 毫秒          | 无                       | P1         |
| R1       | 向量检索加模板填充（RAG-lite，无生成模型） | 2 至 10 毫秒           | 无（自研 flat 索引）     | P2         |
| R2       | R1 加本地 int8 embedding 与生成小模型      | 30 至 500 毫秒         | onnxruntime 或 llama.cpp | P3/P4      |
| R3       | 远端大模型 API 旁路（可选）                | 300 毫秒至 2 秒        | 网络与密钥               | 按需       |

所有档位实现同一组接口，cmd_dispatch 只认接口不认实现；任何一档失败都能降级回 R0，保证服务不因模型问题整体不可用。

```
// src/ai/ai_backend.h
typedef struct AiReply {
    uint32_t code;        // 0 成功, 其余见错误码表
    uint32_t hit_cnt;     // 检索命中条数
    float    top_score;   // 最高相似度, 用于埋点与客户端展示
    char    *text;        // 由任务池分配, 框架负责释放
    uint32_t text_len;
} AiReply;
```

```
typedef struct AiBackend {
    int   (*init)(struct AiBackend *be, const char *model_dir);
    void  (*destroy)(struct AiBackend *be);
    int   (*embed)(struct AiBackend *be, const char *text, float *vec, uint32_t dim);
    int   (*answer)(struct AiBackend *be, const char *hist, const char *q, AiReply *out);
    void  *priv;          // 模型 session 与索引句柄
    uint32_t embed_dim;
    int      ready;       // 0 表示加载失败, 上层走 R0
} AiBackend;
```

（二）线程模型与一次请求的完整流转

目标形态：master reactor 只负责 accept；N 个 worker reactor 只做协议解析与收发；M 个推理线程做 embedding、检索与生成。M 与 N 解耦，建议 N 取 CPU 核数、M 取 CPU 核数的一半（模型自身吃满核时再多线程只会互相抢）。

1\. reactor_io_cb 收到 EPOLLIN，parser 解出一个完整包；

2\. cmd_dispatch 命中 CMD_AI_CHAT：把 body 与 conn、sess、seq 拷进 AiTask（专用内存池），入全局任务队列，handler 立即返回，reactor 线程不被占用；

3\. 推理线程出队，依次执行 embed(query)、vec_search(top-k)、拼 prompt、backend->answer() 得到 AiReply；

4\. 结果连同 conn 指针投进 conn->owner 的完成队列（每 reactor 一个 MPSC 队列），随后 write 该 reactor 的 notify_efd；

5\. worker reactor 在自己的线程里被唤醒，从完成队列取出并 tcp_conn_send_pkt 回包（可能多帧）。

**说明　关键坑：现有 reactor->efd 已被退出语义占用，reactor_thread_entry 里一旦 fd 等于 r->efd 就置 running=false 并 break。若把推理完成通知写到同一个 efd，第一次任务完成就会把这个 worker 线程关掉。必须为每个 reactor 新增 notify_efd（或统一用 eventfd 的 64 位值区分：低 32 位为退出标志、高 32 位为任务计数），并把 notify_efd 一起 reactor_add 进 epoll 注册回调。**

```
// reactor 扩展：双 eventfd 加完成队列
typedef struct Reactor {
    int epfd;
    int efd;         // 退出唤醒, 保持原语义
    int notify_efd;  // 跨线程完成唤醒, 新增
    struct FinishQueue fq;   // 推理线程投递, reactor 线程消费
    pthread_mutex_t fq_lock;
    /* ... */
} Reactor;
```

```
static void reactor_notify_cb(int fd, uint32_t rev, void *ud) {
    Reactor *r = ud; uint64_t n; (void)read(fd, &n, sizeof(n));
    AiTask *t;
    while ((t = fq_pop(&r->fq)) != NULL) {   // 仅在本 reactor 线程内执行
        tcp_conn_send_pkt(t->conn, CMD_AI_CHAT, t->seq, t->body, t->len);
        mempool_free(g_ai_pool, t);
    }
}
```

（三）内存与容量规划

| **对象**         | **建议尺寸**                               | **说明**                                                              |
| ---------------- | ------------------------------------------ | --------------------------------------------------------------------- |
| AI 任务池        | 块 4KB，数量等于队列容量（如 256）         | 与业务 mempool 分离，避免抢占 1024B 块；池满即回 QUEUE_FULL，天然限流 |
| embedding 缓冲   | dim 乘 4 字节，64B 对齐                    | 每推理线程一份 arena，不入池，检索热路径零分配                        |
| 模型权重         | mmap 只读，进程内共享一份                  | 严禁每线程复制权重；small 级 int8 模型约 25 至 30MB                   |
| activation arena | 每线程 4 至 16MB 独立                      | 多数推理库的 session 非线程安全，一线程一 arena                       |
| 回复缓冲         | 不小于 2KB，与 MAX_BODY 8KB 对齐           | 长回复走流式分帧                                                      |
| 索引内存         | 10 万条 512 维 fp32 约 200MB，int8 约 50MB | 超预算改用 IVF-PQ 或降维                                              |

（四）目录结构建议

```
src/
  ai/
    ai_backend.h      // 统一接口, R0 至 R2 实现同一组函数指针
    backend_rule.c    // R0 规则
    backend_rag.c     // R1/R2 组合: embed, search, assemble
    embed_onnx.c      // ONNX Runtime C API 封装
    ai_taskq.[ch]     // 任务队列与推理线程池
    vecstore.[ch]     // flat/IVF 索引, mmap 加载, RCU 切换
    kb_builder/       // 离线建库, 产出 .vidx 与 .texts
  protocol/  net/  session/  dispatch/  server/  client/
```

四、TinyML 推理落地路线

（一）先界定概念边界

严格意义的 TinyML 面向 Cortex-M 级单片机（几十 KB RAM），与本工程（Linux 服务端 TCP 服务）不是同一目标平台。本项目要继承的是 TinyML 的方法论：小参数量模型、整型量化、静态内存分配、C 语言 API、可降级。因此第一期目标定为：单核 CPU 上单条请求 10 毫秒内产出可用的检索式回复；第二期再引入本地生成小模型。

（二）模型选型建议

| **用途**       | **候选模型**                      | **维度与体积**                     | **单条耗时（x86 单核参考）**             | **备注**                         |
| -------------- | --------------------------------- | ---------------------------------- | ---------------------------------------- | -------------------------------- |
| 文本 embedding | bge-small-zh-v1.5                 | 512 维；fp32 约 95MB，int8 约 28MB | 2 至 5 毫秒                              | 中文检索首选，归一化后点积即余弦 |
| 文本 embedding | all-MiniLM-L6-v2                  | 384 维；fp32 约 90MB，int8 约 25MB | 2 至 4 毫秒                              | 中英混合语料可选                 |
| 生成（二期）   | Qwen2.5-0.5B-Instruct GGUF q4_k_m | 约 0.4GB                           | 首 token 30 至 80 毫秒，10 至 25 token/s | 质量与体积的折中起点             |
| 生成（二期）   | TinyLlama-1.1B q4                 | 约 0.7GB                           | 更慢                                     | 以英文为主，中文不稳定           |
| 生成（演示）   | 自训 100 至 300M 对话小模型       | 0.2 至 0.6GB                       | 较快                                     | 质量有限，仅用于打通链路         |

（三）三条集成路径对比

| **路径**           | **接入方式**                                                  | **优点**                                            | **代价**                                       | **建议**                          |
| ------------------ | ------------------------------------------------------------- | --------------------------------------------------- | ---------------------------------------------- | --------------------------------- |
| ONNX Runtime C API | onnxruntime 动态库加 OrtSession、OrtRun                       | 算子全、int8 动态量化简单、session 可多线程并发 Run | 依赖约 50MB，需链接库                          | embedding 首选                    |
| TFLite Micro       | 模型转 tflite 后按文件或字节数组加载，C++ API 包一层 extern C | 静态 arena、无运行时依赖、内存确定                  | 动态 shape 与部分算子缺失，Bert 类需自定义算子 | 仅在要严格静态内存或移植 MCU 时选 |
| llama.cpp 与 GGML  | GGUF 文件加官方 C API（llama_decode、llama_sample）           | 生成质量最好、量化成熟、天然流式 token              | 内存与 CPU 占用高，context 不可并发            | 二期生成模型首选                  |

（四）量化与性能要点

· 先做动态范围量化（权重 int8、激活 fp32）即可拿到约 3 至 4 倍体积压缩与约 2 倍加速；LayerNorm、softmax 等敏感层回退 fp16 或 fp32。

· 用 500 条真实对话语料做校准集，量化前后输出向量余弦相似度不低于 0.995、检索 top5 重合率不低于 95% 才允许上线。

· embedding 输出做 L2 归一化，检索侧只算点积，省掉开方与除法，也便于 SIMD 展开。

· 生成侧限制 max_new_tokens 不超过 128，并分别统计 prefill 与 decode：对外报告首 token 延迟 TTFT 与 token/s 两个指标，混在一起会掩盖问题。

· 线程安全差异必须写进封装：ONNX Runtime 的 session 可并发 Run（要把 intra_op_threads 显式设为 1，否则与推理线程池争抢 CPU）；llama.cpp 的 context 不可并发，必须一线程一 context 或加锁串行。

```
// 归一化后的余弦等价于点积，可被编译器自动向量化
float vec_dot(const float *a, const float *b, uint32_t n) {
    float s = 0.0f;
    #pragma GCC optimize("O3")
    for (uint32_t i = 0; i < n; i++) s += a[i] * b[i];
    return s;                 /* AVX2 下 512 维约 0.2 至 0.4 微秒 */
}
```

（五）构建集成与降级路径

```
# CMakeLists.txt 片段
find_library(ORT onnxruntime PATHS /usr/local/lib REQUIRED)
add_library(ai STATIC ai/embed_onnx.c ai/backend_rag.c
                      ai/vecstore.c ai/ai_taskq.c)
target_link_libraries(ai ${ORT} pthread m ${CMAKE_DL_LIBS})
target_compile_options(server PRIVATE -O3 -march=x86-64-v3)
# 调试目标
add_library(san INTERFACE)  # -fsanitize=thread / address 单独构建树
```

降级要求（必须实现）：backend 的 ready 为 0 时退化为 R0 规则实现，应答 code 置 AI_MODEL_UNAVAILABLE；任务队列满回 AI_QUEUE_FULL；任务超时按 embedding 200 毫秒、生成 2 秒两档设置，由 reactor 的 timerfd tick 扫描后回 AI_TIMEOUT。

（六）可观测性埋点

在 AiTask 内记录 5 个时间戳（入队、出队、embed 完成、检索完成、生成完成），回包后异步打一行结构化日志；并新增 CMD_STAT 命令（在现有命令表加一行即可）返回 QPS、队列深度、P50 与 P95 与 P99 分段耗时、检索命中率、top_score 分布、mempool_get_stat 水位与 RSS。扩展期的所有性能判断都以这几行为准。

五、向量检索落地路线

（一）按知识库规模选索引

| **知识库规模** | **索引**             | **关键参数**                          | **单 query 延迟（AVX2 单线程参考）** | **内存**               | **实施难度** |
| -------------- | -------------------- | ------------------------------------- | ------------------------------------ | ---------------------- | ------------ |
| 1 万条以内     | Flat 暴力精确        | 无                                    | 1 至 3 毫秒（512 维）                | 约 20MB                | 低           |
| 1 万至 10 万条 | IVF-Flat             | nlist 约为 4 倍根号 N，nprobe 8 至 32 | 2 至 6 毫秒                          | 向量段同上另加倒排开销 | 中           |
| 10 万条以上    | HNSW                 | M=16，efConstruction=200，efSearch=64 | 3 至 10 毫秒                         | 额外约 40% 图结构内存  | 中高         |
| 百万条以上     | IVF-PQ 或 HNSW 加 PQ | 子量化数 m=32 至 64                   | 5 至 20 毫秒                         | 量化后大幅下降         | 高           |

建议一期只做 Flat 加 AVX2：万级库 1 至 3 毫秒已足够，零外部依赖、结果精确（recall 为 1.0）、最容易排查问题；在 vecstore.h 把 search 抽象成接口，规模上来后替换 IVF 或 HNSW 实现，上层 RAG 代码不动。

（二）索引文件格式与内存布局

```
// .vidx：定长头加对齐段，mmap 后零拷贝使用
typedef struct VidxHead {           /* 64 字节, static_assert 校验 */
    uint32_t magic;                 // 'VIDX'
    uint16_t ver;                   // 布局版本
    uint16_t metric;                // 0 为归一化点积, 1 为 L2
    uint32_t dim;                   // 512
    uint32_t count;                 // 向量条数
    uint32_t kind;                  // 0 flat, 1 ivf, 2 hnsw
    uint32_t vec_off, id_off, meta_off, texts_off;
    uint64_t model_hash;            // 与模型绑定, 不一致直接拒绝加载
} VidxHead;
```

· 向量段按 64 字节 cache line 对齐，元素类型由 head 声明，避免热路径上的运行时分支。

· id 段存 doc_id，meta 段存 doc_id、chunk_no、offset、len 四元组，原文统一放 .texts 字符串池，命中后按 offset 与 len 直接返回，无二次 IO。

· 加载即校验：magic、ver、dim 必须与 AiBackend 的 embed_dim 一致，model_hash 必须匹配当前模型；任一不符则拒绝加载并降级 R0，绝不允许带着错维度进入检索热路径。

（三）并发与热更新（RCU 换索引，不阻塞 reactor）

```
// 检索只读，可多推理线程并行；换索引靠原子指针加引用计数
typedef struct VecIdx {
    void   *map; size_t len; uint32_t count;
    _Atomic uint32_t refcnt;
} VecIdx;
static _Atomic(VecIdx *) g_idx;
```

```
VecIdx *idx_acquire(void) {
    VecIdx *p = atomic_load(&g_idx); atomic_fetch_add(&p->refcnt, 1); return p;
}
void idx_release(VecIdx *p) {
    if (atomic_fetch_sub(&p->refcnt, 1) == 1) idx_unmap(p);
}
// 重建线程：加载新索引后 atomic_exchange(&g_idx, new)，旧索引等 refcnt 归零再 unmap
```

两个要点：检索永远在推理线程里做，绝不在 reactor 线程做，即便 Flat 只要 1 毫秒，高 QPS 下也会吃掉整个 reactor；换索引期间旧索引靠引用计数保命，不做即时 munmap，避免正在读的线程访问野指针。

（四）离线建库流水线

1\. 文档切块：中文按 300 至 500 字、重叠 60 字切，保留 doc_id、chunk_no、标题路径等元数据；

2\. 批量 embedding：离线可用 fp32 甚至更大模型，产出 id 与向量的二进制文件；

3\. 建索引：生成 .vidx、.texts 与 meta.json（version、built_at、doc_cnt、chunk_cnt、model、dim）；

4\. 发布：服务端启动时 mmap 加载；更新走全量重建（10 万条重建小于 1 分钟），新增 CMD_KB_RELOAD 触发换索引，不做在线插入，省掉并发写索引的复杂度。

（五）RAG 组装与命中阈值

· top-k 取 5；max(top_score) 低于阈值视为未命中，直接走 R0 并回 AI_NO_HIT。中文 bge 类模型的经验起点是 0.55 至 0.65，必须用自有语料标定后固定下来。

· 候选去重：同一 doc_id 最多取 2 个 chunk，片段间相似度超过 0.7 视为重复；有预算再上 MMR 提升多样性。

· prompt 组成：最近 3 轮对话加命中片段（合计不超过 1.5KB，按 score 降序截断）加指令模板。R0 档把同样片段填进话术模板即可产出可用回复，这也是先做 R1 就能显著提升的原因。

· 回复里带 \[1\]\[2\] 引用编号，应答帧头回传 hit_cnt 与 top_score，客户端可展示依据几条知识库条目，便于线上排查。

（六）与现有内存池的配合

原文片段长度可变，1024B 固定块不够用，且检索热路径不应出现 malloc。两种做法：一是把 .texts 字符串池 mmap 后直接返回只读指针（推荐，零拷贝零分配）；二是新建 4KB 块的 AI 专用池并按需多块链。现有 mempool 的 used 标志与双重释放检测值得保留，建议把统计接口接进 CMD_STAT 输出，用于观察扩展后的内存抖动。

六、协议与客户端改造

（一）命令扩展

| **cmd**          | **名称**       | **请求 body**              | **应答 body**                          |
| ---------------- | -------------- | -------------------------- | -------------------------------------- |
| CMD_PING（已有） | 探活           | 空                         | 时间戳                                 |
| CMD_AI_CHAT      | 对话主入口     | UTF-8 问题文本，不超过 2KB | AiRespHead 加回复文本，可分帧          |
| CMD_KB_SEARCH    | 纯检索调试接口 | 问题文本加 topk            | AiRespHead 加 doc_id、score、text 列表 |
| CMD_KB_RELOAD    | 热更新索引     | 空                         | 新索引版本与 chunk_cnt                 |
| CMD_STAT         | 运行指标       | 空                         | 定长指标结构或 JSON                    |

（二）长回复的流式分帧

```
typedef struct AiRespHead {      /* 置于 body 起始, 网络序 */
    uint16_t code;               // 见错误码表
    uint16_t flag;               // bit0: 0 为中间帧, 1 为末帧 FIN
    uint32_t frame;              // 帧序号, 从 0 递增
    uint32_t total_len;          // 全文长度, 客户端可预分配
} AiRespHead;
```

不建议用 MsgHeader 的 reserved 位表达流式语义：包头是全局约束，加语义会牵连 protocol 层与所有既有命令。把 12 字节帧头放进 body 起始，客户端 parser 解包后判 flag 即可，PING、ECHO 等旧命令完全不受影响。

（三）错误码约定

| **值** | **名称**             | **含义与处理**                                   |
| ------ | -------------------- | ------------------------------------------------ |
| 0      | AI_OK                | 正常                                             |
| 1      | AI_BAD_BODY          | body 为空或超限，客户端应缩小输入                |
| 2      | AI_NO_SESSION        | 会话不存在或已过期，客户端重连后重发             |
| 3      | AI_QUEUE_FULL        | 推理队列满，客户端退避重试，服务端已保护 reactor |
| 4      | AI_TIMEOUT           | 推理超时，服务端已丢弃该任务                     |
| 5      | AI_MODEL_UNAVAILABLE | 模型未就绪，已降级为规则回复                     |
| 6      | AI_NO_HIT            | 知识库未命中，返回兜底话术                       |

（四）client.c 侧改造

· seq 类型统一为 uint32_t；收包线程与主线程共用序号时用原子递增或加锁。

· recv 循环区分 n 等于 0（对端关闭）与 n 小于 0（EINTR 继续、EAGAIN 重试、其余退出），不要在 EINTR 时 exit(0)。

· rbuf 提升到 8KB；按 AiRespHead 的 frame 聚合分帧并流式打印，收到 FIN 后换行回到输入提示符。

· 用现成的 CMD_PING 做 30 秒心跳，兼做 NAT 保活与半开检测。

七、里程碑与工时

| **阶段**          | **目标**                             | **主要交付物**                                                               | **验收标准**                                           | **工时（单人）** |
| ----------------- | ------------------------------------ | ---------------------------------------------------------------------------- | ------------------------------------------------------ | ---------------- |
| P0 地基修复       | 消除阻塞扩展的正确性问题             | per-worker 会话与内存池、运行时日志、timerfd、发送高水位、优雅退出、参数校验 | TSan 与 ASan 干净跑通 1 万轮收发；Release 构建有日志   | 1.0 周           |
| P1 后端抽象       | 把 Mock 换成可替换后端与推理线程池   | ai_backend.h、ai_taskq、notify_efd 完成回投、R0 规则后端                     | 异步回包链路打通；压测 500 QPS 时 reactor 无阻塞       | 1.0 周           |
| P2 向量检索       | Flat 加 mmap 加 RCU 换索引加离线建库 | vecstore.\[ch\]、kb_builder 脚本、vidx 格式                                  | 1 万条库检索 P99 小于 3 毫秒；换索引期间零错误         | 1.2 周           |
| P3 embedding 接入 | int8 模型跑通并达标                  | embed_onnx.c、量化模型、校准报告                                             | 余弦相似度不低于 0.995；单条 embedding P95 小于 6 毫秒 | 1.5 周           |
| P4 RAG 组装       | 检索加历史加模板填充端到端           | backend_rag.c、流式分帧、阈值标定                                            | 50 条人工评测可用率不低于 85%；未命中正确拒答          | 1.0 周           |
| P5 生成与升级     | 二期能力                             | llama.cpp 接入或 IVF/HNSW 替换、CMD_STAT 指标                                | recall@5 掉幅不超过 3%；TTFT P95 小于 200 毫秒         | 1.5 周           |

P0 至 P2 结束即可对外演示检索式 AI 回复，此时链路里还没有任何模型依赖，风险最低；P3 之后才引入 TinyML 式推理，符合渐进扩展的目标。

八、测试与验收方案

（一）正确性

· 单测：parser（半头、半 body、一次多包、body_len 越界）、mempool（耗尽、双重释放、stat 配平）、dispatch（未知 cmd、空 body、超长 body）。

· 并发：TSan 跑 1000 连接乘以 100 条消息；ASan 跑同规模；换索引（CMD_KB_RELOAD）与检索并发压测，验证引用计数无野指针。

· 降级演练：模型文件缺失、模型维度改错、队列打满、推理线程全忙四种场景，验证服务仍可用且错误码正确。

（二）性能压测矩阵

| **维度**   | **取值**                                                            |
| ---------- | ------------------------------------------------------------------- |
| 并发连接   | 64 / 256 / 1024                                                     |
| 消息长度   | 64B / 512B / 2KB                                                    |
| 知识库规模 | 1 千 / 1 万 / 10 万条                                               |
| 后端档位   | R0 / R1 / R2                                                        |
| 采集指标   | QPS、P50 与 P95 与 P99 分段耗时、RSS、CPU、队列深度、丢弃数、命中率 |

（三）效果指标

· 检索质量：自建 200 条标注问答对，top1 命中不低于 85%，recall@5 不低于 0.95；Flat 作为基线，换 IVF 或 HNSW 后掉幅不超过 3%。

· 回复质量：50 条人工评分（相关性、准确性、无臆造）可用率不低于 85%，未命中必须走兜底话术。

· 量化保真：量化前后 top5 重合率不低于 95%。

（四）稳定性

24 小时 soak：RSS 不增长；mempool_get_stat 的 alloc_cnt 与 free_cnt 差值稳定在队列容量量级；fd 数无泄漏；无因 EPOLLHUP 未处理导致的空转线程；断线重连 1000 次后会话与历史恢复正常。

九、本周即可落地的改动清单

| **序号** | **改动**                                                                         | **涉及文件**                           | **风险**                              |
| -------- | -------------------------------------------------------------------------------- | -------------------------------------- | ------------------------------------- |
| 1        | 日志改为运行时等级控制，宏只裁 LOG_DEBUG；log_write 用线程局部缓冲与 localtime_r | core/log.\[ch\]                        | 极低                                  |
| 2        | 会话与内存池按 worker 归属，master 只 accept 与移交 fd                           | net/master_worker.c                    | 中：需同步改 conn_close_cb            |
| 3        | Reactor 新增 notify_efd 与完成队列，efd 仅保留退出语义                           | net/reactor.\[ch\]                     | 中：注意 fd 上限与销毁顺序            |
| 4        | MAX_BODY 定为 8KB 并在 packet.h 暴露，mempool 增加 4KB 的 AI 专用池实例          | protocol/packet.h、core/mempool.\[ch\] | 低                                    |
| 5        | 新增 ai_backend.h 与 R0 后端，handler 改为入队加立即返回，AI_TEXT 暂由 R0 承接   | dispatch/cmd_dispatch.c、src/ai        | 中：改变回包时机，客户端需按 seq 匹配 |
| 6        | 加 timerfd 做会话过期回收与任务超时扫描，加 signalfd 实现优雅退出                | net/reactor.c、server/main.c           | 低                                    |

附录　证据边界与说明

本次材料未包含以下文件，报告中涉及其内部实现处均已标注为未验证或依调用点推断，不作为质量结论依据：protocol/packet.h、protocol/parser.\[ch\]、net/reactor.h、net/tcp_conn.\[ch\]、net/service_ctx.h、session/session.\[ch\]、server/main.c，以及 Makefile 或 CMakeLists.txt。若需对粘包分包实现、会话过期回收逻辑与包头布局做同等深度走查，请补齐上述文件后再出一节。

文中的延迟与体积数字，是 x86 单核、AVX2、常见开源模型的公开经验量级，用于排期与选型判断；上线前须以第八章压测矩阵的实测数据替换，不作为验收承诺值。