// Log file with a timestamp and a part tag per line (X-3), rotated by size; events (S-3).
#include "l4.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <mach/mach_time.h>

#define L4_LOG_MAX (5 * 1024 * 1024)

static FILE* g_log = NULL;
static char g_path[1024];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_last_event[256] = "";

double l4_now(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;
}

void l4_log_open(const char* path) {
    snprintf(g_path, sizeof g_path, "%s", path);
    g_log = fopen(path, "a");
}

static void rotate_if_needed(void) {
    if (!g_log) return;
    long sz = ftell(g_log);
    if (sz < L4_LOG_MAX) return;
    fclose(g_log);
    char old[1100]; snprintf(old, sizeof old, "%s.1", g_path);
    rename(g_path, old);
    g_log = fopen(g_path, "a");
}

static void vlog(const char* part, const char* fmt, va_list ap) {
    char msg[1024]; vsnprintf(msg, sizeof msg, fmt, ap);
    struct timeval tv; gettimeofday(&tv, NULL);
    struct tm tm; localtime_r(&tv.tv_sec, &tm);
    char ts[32]; strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    pthread_mutex_lock(&g_lock);
    if (g_log) { fprintf(g_log, "%s.%03d %-5s %s\n", ts, (int)(tv.tv_usec / 1000), part, msg); fflush(g_log); rotate_if_needed(); }
    if (isatty(2) || !g_log) fprintf(stderr, "%s.%03d %-5s %s\n", ts, (int)(tv.tv_usec / 1000), part, msg);
    pthread_mutex_unlock(&g_lock);
}

void l4_log(const char* part, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); vlog(part, fmt, ap); va_end(ap);
}

void l4_event(const char* name, const char* fmt, ...) {
    char detail[512] = "";
    if (fmt) { va_list ap; va_start(ap, fmt); vsnprintf(detail, sizeof detail, fmt, ap); va_end(ap); }
    pthread_mutex_lock(&g_lock);
    snprintf(g_last_event, sizeof g_last_event, "%s%s%s", name, detail[0] ? " " : "", detail);
    pthread_mutex_unlock(&g_lock);
    l4_log("event", "%s%s%s", name, detail[0] ? " " : "", detail);
}

const char* l4_last_event(void) { return g_last_event; }
