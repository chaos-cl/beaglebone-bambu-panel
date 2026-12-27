/* Shared timestamped logging (captured by journald under systemd). */
#include "log.h"

#include <stdio.h>
#include <stdarg.h>
#include <time.h>

static int s_verbose;

void log_set_verbose(int v) { s_verbose = v; }

void app_log(char level, const char *fmt, ...)
{
    if (level == 'D' && !s_verbose) return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    char stamp[16];
    strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
    FILE *out = (level == 'E' || level == 'W') ? stderr : stdout;
    fprintf(out, "%s %c ", stamp, level);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    fputc('\n', out);
    fflush(out);
}
