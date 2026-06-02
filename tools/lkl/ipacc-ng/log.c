#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <lkl_host.h>
#include "log.h"

static FILE *log_fp;
static int log_level = LOG_INFO;
static struct lkl_mutex *log_lock;

void ipacc_log_init(int level, const char *path)
{
	log_level = level;
	log_lock = lkl_host_ops.mutex_alloc(1);
	if (!log_lock)
		fprintf(stderr, "ipacc-log: mutex_alloc failed, logging disabled\n");

	if (path && path[0]) {
		log_fp = fopen(path, "a");
		if (!log_fp) {
			fprintf(stderr, "ipacc-log: cannot open %s, using stderr\n", path);
			log_fp = stderr;
		}
	} else {
		log_fp = stderr;
	}
}

void _ipacc_log(int level, const char *file, int line, const char *fmt, ...)
{
	va_list ap;
	uint64_t now_ns, now_ms, ms_frac;
	time_t sec;
	struct tm tm_info;
	char time_buf[80];
	/* Cache lock pointer before locking to avoid TOCTOU */
	struct lkl_mutex *lock = log_lock;

	if (!lock || !log_fp || level < log_level)
		return;

	{
		struct timespec ts;

		clock_gettime(CLOCK_REALTIME, &ts);
		now_ns = (uint64_t)ts.tv_sec * 1000000000ULL +
			 (uint64_t)ts.tv_nsec;
	}
	now_ms = now_ns / 1000000ULL;
	ms_frac = now_ms % 1000;
	sec = now_ms / 1000;

	localtime_r(&sec, &tm_info);
	snprintf(time_buf, sizeof(time_buf),
		 "%04d-%02d-%02dT%02d:%02d:%02d.%03llu",
		 tm_info.tm_year + 1900, tm_info.tm_mon + 1, tm_info.tm_mday,
		 tm_info.tm_hour, tm_info.tm_min, tm_info.tm_sec,
		 (unsigned long long)ms_frac);

	const char *level_str;
	switch (level) {
	case LOG_DEBUG: level_str = "DEBUG"; break;
	case LOG_INFO:  level_str = "INFO";  break;
	case LOG_WARN:  level_str = "WARN";  break;
	case LOG_ERR:   level_str = "ERR";   break;
	default:        level_str = "???";   break;
	}

	lkl_host_ops.mutex_lock(lock);

	fprintf(log_fp, "%s [%s] %s:%d: ", time_buf, level_str, file, line);
	va_start(ap, fmt);
	vfprintf(log_fp, fmt, ap);
	va_end(ap);
	fprintf(log_fp, "\n");
	fflush(log_fp);

	/* ERR messages also go to stderr */
	if (level == LOG_ERR && log_fp != stderr) {
		fprintf(stderr, "%s [%s] %s:%d: ", time_buf, level_str, file, line);
		va_start(ap, fmt);
		vfprintf(stderr, fmt, ap);
		va_end(ap);
		fprintf(stderr, "\n");
	}

	lkl_host_ops.mutex_unlock(lock);
}
