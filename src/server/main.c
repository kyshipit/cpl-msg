/**
 * main
 * 服务程序入口，解析命令行参数，注册信号处理（对齐版）
 *
 * 启动顺序修复：
 *   1) signal(SIGPIPE, SIG_IGN) 必须在任何写 socket 之前，否则对端已关时
 *      第一次 send 直接杀死进程（原来只在 master_worker_run 里注册，
 *      而 master_worker_run 又可能在别的路径被跳过）。
 *   2) ai_backend_init() 在起线程之前：索引与模型预热由主线程完成，
 *      避免第一个请求承担构建开销（原来首个请求 cost_us 是后续的几十倍）。
 *   3) 推理池规模通过 -i/-q 可调，且在 master_worker_init 之前生效。
 *   4) 信号处理只置位 + write 自管道，回收在主线程做（见 service_ctx.c）。
 */
#include "net/service_ctx.h"
#include "net/master_worker.h"
#include "net/tcp_conn.h"
#include "dispatch/cmd_dispatch.h"
#include "ai/ai_backend.h"
#include "ai/infer_pool.h"
#include "core/log.h"
#include <stdio.h>
#include <stdlib.h>
#include <getopt.h>
#include <signal.h>
#include <unistd.h>
#include <string.h>

// 信号处理：仅设置退出标志，异步信号安全
static void sigint_handler(int sig)
{
    (void)sig;
    service_ctx_notify_exit();
}

// 打印帮助信息
static void usage(const char *argv0)
{
    printf("Usage: %s [-p port] [-w worker] [-i infer_threads] [-q queue] [-t idle_sec] [-l level] [-f logfile]\n", argv0);
    printf("  -p port          listen port (default 8888)\n");
    printf("  -w worker        worker reactor count, 1..%d (default 2)\n", MAX_WORKER);
    printf("  -i infer_threads inference thread pool size, 1..%d (default 3)\n", INFER_MAX_THREADS);
    printf("  -q queue         inference queue depth, 16..8192 (default 256)\n");
    printf("  -t idle_sec      idle connection timeout seconds (default %u)\n",
           TCP_CONN_HEARTBEAT_TIMEOUT_SEC);
    printf("  -l level         log level: debug|info|warn|error|none (default info)\n");
    printf("  -e expire_sec    session idle recycle seconds (default 300)\n");
    printf("  -f logfile       redirect log to file (default stdout)\n");
    printf("  -h               show this help\n");
}

static bool parse_level(const char *s, LogLevel *out)
{
    if (strcmp(s, "debug") == 0) *out = LOG_LEVEL_DEBUG;
    else if (strcmp(s, "info") == 0) *out = LOG_LEVEL_INFO;
    else if (strcmp(s, "warn") == 0) *out = LOG_LEVEL_WARN;
    else if (strcmp(s, "error") == 0) *out = LOG_LEVEL_ERROR;
    else if (strcmp(s, "none") == 0) *out = LOG_LEVEL_NONE;
    else return false;
    return true;
}

int main(int argc, char **argv)
{
    uint16_t port = 8888;
    uint32_t worker_num = 2;
    uint32_t infer_threads = 3;
    uint32_t infer_queue = 256;
    uint32_t idle_sec = TCP_CONN_HEARTBEAT_TIMEOUT_SEC;
    uint32_t sess_expire_sec = 0;
    LogLevel level = LOG_LEVEL_INFO;
    const char *logfile = NULL;
    int opt;

    while ((opt = getopt(argc, argv, "hp:w:i:q:t:e:l:f:")) != -1)
    {
        switch (opt)
        {
            case 'p': {
                long v = atol(optarg);
                if (v <= 0 || v > 65535)
                {
                    fprintf(stderr, "invalid port: %s\n", optarg);
                    return 1;
                }
                port = (uint16_t)v;
                break;
            }
            case 'w':
                worker_num = (uint32_t)atoi(optarg);
                break;
            case 'i':
                infer_threads = (uint32_t)atoi(optarg);
                break;
            case 'q':
                infer_queue = (uint32_t)atoi(optarg);
                break;
            case 't':
                idle_sec = (uint32_t)atoi(optarg);
                break;
            case 'e':
                sess_expire_sec = (uint32_t)atoi(optarg);
                break;
            case 'l':
                if (!parse_level(optarg, &level))
                {
                    fprintf(stderr, "invalid log level: %s\n", optarg);
                    return 1;
                }
                break;
            case 'f':
                logfile = optarg;
                break;
            case 'h':
                usage(argv[0]);
                return 0;
            default:
                usage(argv[0]);
                return 1;
        }
    }

    /* 参数区间校验：原来 atoi 出来的值直接进循环，0 或超上限都能把服务起歪 */
    if (worker_num == 0 || worker_num > MAX_WORKER)
    {
        fprintf(stderr, "worker num must be 1..%d\n", MAX_WORKER);
        return 1;
    }
    if (infer_threads == 0 || infer_threads > INFER_MAX_THREADS)
    {
        fprintf(stderr, "infer threads must be 1..%d\n", INFER_MAX_THREADS);
        return 1;
    }
    if (infer_queue < 16 || infer_queue > 8192)
    {
        fprintf(stderr, "infer queue must be 16..8192\n");
        return 1;
    }

    log_set_level(level);
    if (logfile != NULL)
    {
        FILE *fp = fopen(logfile, "ae");    /* 追加 + 行缓冲；NULL 时 log_set_output 保留 stdout */
        if (fp == NULL)
        {
            fprintf(stderr, "open logfile fail: %s\n", logfile);
            return 1;
        }
        log_set_output(fp);
    }

    /* 对端关闭后再写不再杀进程 */
    signal(SIGPIPE, SIG_IGN);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigint_handler;
    sa.sa_flags = 0;                  /* 不加 SA_RESTART：让 poll 能被唤醒后立刻走退出分支 */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGCHLD, SIG_IGN);

    /* 先建索引/预热模型，再起线程：否则第一个请求承担全部构建开销 */
    if (ai_backend_init() != 0)
    {
        LOG_ERROR("ai backend init failed");
        return 1;
    }
    cmd_dispatch_register_table();

    ServiceCtx ctx;
    service_ctx_set_infer(&ctx, infer_threads, infer_queue);
    service_ctx_set_idle_timeout(&ctx, idle_sec);
    service_ctx_set_session_expire(&ctx, sess_expire_sec);
    if (!service_ctx_init(&ctx, port, worker_num))
    {
        LOG_ERROR("service ctx init failed");
        return 1;
    }

    LOG_INFO("MiniMsg AI server start, port=%u worker=%u infer=%u/%u level=%d",
             port, worker_num, infer_threads, infer_queue, (int)level);
    service_ctx_run(&ctx);
    service_ctx_destroy(&ctx);
    LOG_INFO("service exit clean");
    return 0;
}
