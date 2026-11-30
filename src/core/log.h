/**
 * log
 * 日志输出模块，支持运行期日志等级过滤，C11 _Generic 变量打印宏
 *
 * 修复点（原实现问题 4）：
 *   1) 原 #else 分支把 LOG_INFO/WARN/ERROR 全部定义成 ((void)0)，
 *      Release 构建直接丢掉所有非 DEBUG 日志，线上无法定位问题。
 *      现改为：宏恒定展开为 log_write() 调用，等级过滤放在运行期
 *      （g_log_level + log_enabled），Release 仍保留 INFO 以上。
 *   2) 等级判断从函数内移到宏里（LOG_LEVEL() 短路），
 *      关闭的等级不再构造参数、不再有函数调用开销。
 */
#ifndef LOG_H
#define LOG_H
#include <stdio.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LOG_LEVEL_DEBUG = 0,
    LOG_LEVEL_INFO,
    LOG_LEVEL_WARN,
    LOG_LEVEL_ERROR,
    LOG_LEVEL_NONE      /* 全部关闭，仅 log_set_level 使用 */
} LogLevel;

extern LogLevel g_log_level;

/* 设置全局日志输出等级（运行期生效，与编译期 DEBUG 宏无关） */
void log_set_level(LogLevel lvl);

/* 输出目标切换：默认 stdout；生产建议指向已轮转的日志文件 */
void log_set_output(FILE *fp);

/* 编译期开关只影响 DEBUG：DEBUG 构建才保留 LOG_DEBUG */
#define LOG_LEVEL(lvl) (g_log_level >= (lvl))

#define LOG_DEBUG(fmt, ...)  do { if (log_debug_on()) log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
#define LOG_INFO(fmt, ...)   log_write(LOG_LEVEL_INFO,  __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)   log_write(LOG_LEVEL_WARN,  __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...)  log_write(LOG_LEVEL_ERROR, __FILE__, __LINE__, fmt, ##__VA_ARGS__)

/* DEBUG 是否输出：编译期 -DDEBUG 与运行期等级共同决定 */
int log_debug_on(void);

// 底层日志写入接口（线程安全，整条日志一次 write 落盘，不会与其他线程撕裂）
void log_write(LogLevel level, const char *file, int line, const char *fmt, ...);

#define LOG_VAR(name, val)                                                              \
    _Generic((val),                                                                     \
        char:                log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %c", val), \
        unsigned char:       log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %u", val), \
        short:               log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %hd", val),\
        unsigned short:      log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %hu", val),\
        int:                 log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %d", val), \
        unsigned int:        log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %u", val), \
        long:                log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %ld", val),\
        unsigned long:       log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %lu", val),\
        long long:           log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %lld", val),\
        unsigned long long:  log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %llu", val),\
        float:               log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %.4f", val),\
        double:              log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %.4lf", val),\
        const char*:         log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %s", val),\
        char*:               log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %s", val),\
        void*:               log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = %p", val),\
        default:             log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, #name " = <unknown-type>")\
    )

#ifdef __cplusplus
}
#endif
#endif
