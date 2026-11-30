/**
 * log实现
 * 打印时间、文件名行号，低于等级直接丢弃
 *
 * 修复点（原实现问题 4）：
 *   a) localtime() 返回静态缓冲区，master/worker/推理线程并发调用会互相覆盖
 *      -> 改 localtime_r() 线程安全版本；
 *   b) 多条 fprintf 分次写 stdout，多线程下同一行日志会被其他线程的输出撕开
 *      -> 先在栈上 snprintf 成完整一行，再单次 fwrite 输出，并用一把日志锁
 *         保证「一行一条、顺序完整」；
 *   c) 无锁时 stdout 的 FILE 内部锁只保证单次调用原子，不保证整条日志原子。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "core/log.h"
#include "core/lock.h"
#include <stdarg.h>
#include <time.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>
#include <pthread.h>

LogLevel g_log_level = LOG_LEVEL_INFO;

static FILE *g_log_fp = NULL;
static pthread_mutex_t g_log_mtx = PTHREAD_MUTEX_INITIALIZER;
static __thread char g_log_linebuf[1024];

void log_set_level(LogLevel lvl)
{
    MTX_LOCK(&g_log_mtx);
    g_log_level = lvl;
    MTX_UNLOCK(&g_log_mtx);
}

void log_set_output(FILE *fp)
{
    MTX_LOCK(&g_log_mtx);
    g_log_fp = fp ? fp : stdout;
    MTX_UNLOCK(&g_log_mtx);
}

int log_debug_on(void)
{
#ifdef DEBUG
    return LOG_LEVEL(LOG_LEVEL_DEBUG);
#else
    return 0;
#endif
}

void log_write(LogLevel level, const char *file, int line, const char *fmt, ...)
{
    if (level < g_log_level)
    {
        return;
    }
    /* 去掉 ./src/ 前缀，日志更短 */
    const char *shortfile = file;
    if (strncmp(shortfile, "./", 2) == 0)
    {
        shortfile += 2;
    }
    static const char *level_str[] = {
        "DEBUG",
        "INFO ",
        "WARN ",
        "ERROR",
        "NONE "
    };
    if ((int)level < 0 || (int)level > (int)LOG_LEVEL_NONE)
    {
        level = LOG_LEVEL_ERROR;
    }

    char ts[40];
    struct timeval tv;
    struct tm tm_buf;
    gettimeofday(&tv, NULL);
    /* 修复：localtime 非线程安全，必须用 localtime_r */
    localtime_r(&tv.tv_sec, &tm_buf);
    snprintf(ts, sizeof(ts),
             "%04d-%02d-%02d %02d:%02d:%02d.%03d",
             tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
             tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
             (int)(tv.tv_usec / 1000));

    int off = snprintf(g_log_linebuf, sizeof(g_log_linebuf),
                       "%s [%s] [tid=%lu] %s:%d | ",
                       ts, level_str[level],
                       (unsigned long)pthread_self(), shortfile, line);
    if (off < 0)
    {
        return;
    }
    if ((size_t)off >= sizeof(g_log_linebuf))
    {
        off = (int)sizeof(g_log_linebuf) - 1;
    }

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_log_linebuf + off, sizeof(g_log_linebuf) - (size_t)off, fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)(off + n) < sizeof(g_log_linebuf))
    {
        off += n;
    }
    else
    {
        /* 超长截断，显式标记，避免丢换行导致下一条日志粘连 */
        off = (int)sizeof(g_log_linebuf) - 2;
        g_log_linebuf[off] = '+';
        off++;
    }
    g_log_linebuf[off] = 10; /* newline */
    g_log_linebuf[off + 1] = 0;

    MTX_LOCK(&g_log_mtx);
    FILE *fp = g_log_fp ? g_log_fp : stdout;
    fwrite(g_log_linebuf, 1, (size_t)off + 1, fp);
    fflush(fp);
    MTX_UNLOCK(&g_log_mtx);
}
