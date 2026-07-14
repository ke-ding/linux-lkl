#ifndef IPACC_LOG_H
#define IPACC_LOG_H

#define LOG_TRACE	(-1)
#define LOG_DEBUG	0
#define LOG_INFO	1
#define LOG_WARN	2
#define LOG_ERR		3

void ipacc_log_init(int level, int dedup_level, const char *path);

/* logging macro */
#define ipacc_log(level, fmt, ...) \
	_ipacc_log(level, __FILE__, __LINE__, fmt, ##__VA_ARGS__)

void _ipacc_log(int level, const char *file, int line,
		const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));

#endif /* IPACC_LOG_H */
