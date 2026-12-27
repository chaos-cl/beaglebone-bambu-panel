#ifndef LOG_H
#define LOG_H
/* Simple timestamped logging to stdout (captured by journald under systemd). */
#include <stdarg.h>

void app_log(char level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void log_set_verbose(int v);   /* enable LOGD output */

#define LOGE(...) app_log('E', __VA_ARGS__)
#define LOGW(...) app_log('W', __VA_ARGS__)
#define LOGI(...) app_log('I', __VA_ARGS__)
#define LOGD(...) app_log('D', __VA_ARGS__)

#endif
