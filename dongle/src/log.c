#include "log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>

#include "util.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_level = LOG_INFO;
static log_sink_fn g_sink;
static void *g_sink_ctx;

void log_set_level(int level)
{
    g_level = level;
}

int log_get_level(void)
{
    return g_level;
}

void log_set_sink(log_sink_fn fn, void *ctx)
{
    pthread_mutex_lock(&g_lock);
    g_sink = fn;
    g_sink_ctx = ctx;
    pthread_mutex_unlock(&g_lock);
}

void log_msg(int level, const char *fmt, ...)
{
    static const char tags[] = "EWID";
    char line[512];
    va_list ap;

    if (level > g_level)
        return;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    uint64_t t = now_us();
    pthread_mutex_lock(&g_lock);
    fprintf(stderr, "%6llu.%03llu %c %s\n", (unsigned long long)(t / 1000000u),
            (unsigned long long)(t / 1000u % 1000u), tags[level & 3], line);
    if (g_sink)
        g_sink(level, line, g_sink_ctx);
    pthread_mutex_unlock(&g_lock);
}
