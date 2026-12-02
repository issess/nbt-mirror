/* Thread-safe logging to stderr with an optional second sink (the phone app). */
#ifndef NBT_LOG_H
#define NBT_LOG_H

enum { LOG_ERROR = 0, LOG_WARN = 1, LOG_INFO = 2, LOG_DEBUG = 3 };

typedef void (*log_sink_fn)(int level, const char *line, void *ctx);

void log_set_level(int level);
int log_get_level(void);
/* The sink is called with the log lock held; it must not block or log. */
void log_set_sink(log_sink_fn fn, void *ctx);
void log_msg(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#define LOGE(...) log_msg(LOG_ERROR, __VA_ARGS__)
#define LOGW(...) log_msg(LOG_WARN, __VA_ARGS__)
#define LOGI(...) log_msg(LOG_INFO, __VA_ARGS__)
#define LOGD(...) log_msg(LOG_DEBUG, __VA_ARGS__)

#endif
