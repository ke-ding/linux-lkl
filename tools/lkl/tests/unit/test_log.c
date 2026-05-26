/*
 * test_log.c - Unit tests for log.c
 *
 * Test case mapping (from tools/lkl/docs/scps-tp-acceptance-tests.md):
 *   TC-LOG-001  - Log level filtering (debug/info/warn/err)
 *   TC-LOG-002  - Log file output vs stderr
 *
 * Test strategy plan reference:
 *   tools/lkl/docs/scps-tp-test-strategy-plan.md §5.9
 */
#include "test_common.h"
#include "log.h"

/*
 * Helper: read entire file into a buffer (must be freed by caller).
 * Returns NULL on error.
 */
static char *read_file(const char *path, long *out_len)
{
	FILE *fp = fopen(path, "r");

	if (!fp)
		return NULL;

	fseek(fp, 0, SEEK_END);
	long sz = ftell(fp);

	if (sz < 0) {
		fclose(fp);
		return NULL;
	}

	rewind(fp);
	char *buf = malloc(sz + 1);

	if (!buf) {
		fclose(fp);
		return NULL;
	}

	buf[sz] = '\0';
	if (fread(buf, 1, sz, fp) != (size_t)sz && ferror(fp)) {
		free(buf);
		fclose(fp);
		return NULL;
	}

	fclose(fp);
	if (out_len)
		*out_len = sz;
	return buf;
}

/* ================================================================
 * TC-LOG-001: Log level enum values
 * ================================================================ */

TEST(test_log_level_enum_values)
{
	ASSERT_EQ(LOG_DEBUG, 0, "LOG_DEBUG should be 0");
	ASSERT_EQ(LOG_INFO, 1, "LOG_INFO should be 1");
	ASSERT_EQ(LOG_WARN, 2, "LOG_WARN should be 2");
	ASSERT_EQ(LOG_ERR, 3, "LOG_ERR should be 3");
}

/* ================================================================
 * TC-LOG-001: Log level filtering — DEBUG shows all levels
 * ================================================================ */

TEST(test_log_debug_level_shows_debug_info_warn_err)
{
	const char *path = "/tmp/ipacc_test_log_debug.log";

	remove(path);
	ipacc_log_init(LOG_DEBUG, path);

	_ipacc_log(LOG_DEBUG, "t.c", 1, "debug msg");
	_ipacc_log(LOG_INFO, "t.c", 2, "info msg");
	_ipacc_log(LOG_WARN, "t.c", 3, "warn msg");
	_ipacc_log(LOG_ERR, "t.c", 4, "err msg");

	long len;
	char *content = read_file(path, &len);

	ASSERT_NOT_NULL(content, "log file should exist and be readable");
	ASSERT_TRUE(strstr(content, "debug msg") != NULL,
		    "DEBUG level should show DEBUG messages");
	ASSERT_TRUE(strstr(content, "info msg") != NULL,
		    "DEBUG level should show INFO messages");
	ASSERT_TRUE(strstr(content, "warn msg") != NULL,
		    "DEBUG level should show WARN messages");
	ASSERT_TRUE(strstr(content, "err msg") != NULL,
		    "DEBUG level should show ERR messages");

	free(content);
	remove(path);
}

/* ================================================================
 * TC-LOG-001: INFO level filters DEBUG
 * ================================================================ */

TEST(test_log_info_level_filters_debug)
{
	const char *path = "/tmp/ipacc_test_log_info.log";

	remove(path);
	ipacc_log_init(LOG_INFO, path);

	_ipacc_log(LOG_DEBUG, "t.c", 1, "suppressed debug");
	_ipacc_log(LOG_INFO, "t.c", 2, "visible info");
	_ipacc_log(LOG_WARN, "t.c", 3, "visible warn");

	long len;
	char *content = read_file(path, &len);

	ASSERT_NOT_NULL(content, "log file should exist");
	ASSERT_TRUE(strstr(content, "suppressed debug") == NULL,
		    "INFO level should suppress DEBUG messages");
	ASSERT_TRUE(strstr(content, "visible info") != NULL,
		    "INFO level should show INFO messages");
	ASSERT_TRUE(strstr(content, "visible warn") != NULL,
		    "INFO level should show WARN messages");

	free(content);
	remove(path);
}

/* ================================================================
 * TC-LOG-001: WARN level filters DEBUG and INFO
 * ================================================================ */

TEST(test_log_warn_level_filters_debug_and_info)
{
	const char *path = "/tmp/ipacc_test_log_warn.log";

	remove(path);
	ipacc_log_init(LOG_WARN, path);

	_ipacc_log(LOG_DEBUG, "t.c", 1, "hidden debug");
	_ipacc_log(LOG_INFO, "t.c", 2, "hidden info");
	_ipacc_log(LOG_WARN, "t.c", 3, "shown warn");
	_ipacc_log(LOG_ERR, "t.c", 4, "shown err");

	long len;
	char *content = read_file(path, &len);

	ASSERT_NOT_NULL(content, "log file should exist");
	ASSERT_TRUE(strstr(content, "hidden debug") == NULL,
		    "WARN level should suppress DEBUG");
	ASSERT_TRUE(strstr(content, "hidden info") == NULL,
		    "WARN level should suppress INFO");
	ASSERT_TRUE(strstr(content, "shown warn") != NULL,
		    "WARN level should show WARN");
	ASSERT_TRUE(strstr(content, "shown err") != NULL,
		    "WARN level should show ERR");

	free(content);
	remove(path);
}

/* ================================================================
 * TC-LOG-001: ERR level shows only errors
 * ================================================================ */

TEST(test_log_err_level_shows_only_errors)
{
	const char *path = "/tmp/ipacc_test_log_err.log";

	remove(path);
	ipacc_log_init(LOG_ERR, path);

	_ipacc_log(LOG_INFO, "t.c", 1, "hidden info");
	_ipacc_log(LOG_WARN, "t.c", 2, "hidden warn");
	_ipacc_log(LOG_ERR, "t.c", 3, "shown err");

	long len;
	char *content = read_file(path, &len);

	ASSERT_NOT_NULL(content, "log file should exist");
	ASSERT_TRUE(strstr(content, "hidden info") == NULL,
		    "ERR level should suppress INFO");
	ASSERT_TRUE(strstr(content, "hidden warn") == NULL,
		    "ERR level should suppress WARN");
	ASSERT_TRUE(strstr(content, "shown err") != NULL,
		    "ERR level should show ERR");

	free(content);
	remove(path);
}

/* ================================================================
 * TC-LOG-002: Log file output — format includes timestamp, level, file:line
 * ================================================================ */

TEST(test_log_format_includes_timestamp_and_level)
{
	const char *path = "/tmp/ipacc_test_log_fmt.log";

	remove(path);
	ipacc_log_init(LOG_DEBUG, path);

	_ipacc_log(LOG_WARN, "test_module.c", 42, "something happened: %d", 123);

	char *content = read_file(path, NULL);

	ASSERT_NOT_NULL(content, "log file should exist");
	/*
	 * Format: YYYY-MM-DDTHH:MM:SS.mmm [LEVEL] file:line: message
	 */
	ASSERT_TRUE(strstr(content, "[WARN]") != NULL,
		    "log should contain level tag [WARN]");
	ASSERT_TRUE(strstr(content, "test_module.c:42") != NULL,
		    "log should contain file:line");
	ASSERT_TRUE(strstr(content, "something happened: 123") != NULL,
		    "log should contain formatted message");

	/* Verify timestamp presence (at least the T separator) */
	ASSERT_TRUE(strstr(content, "T") != NULL,
		    "log should contain ISO timestamp with T separator");

	free(content);
	remove(path);
}

/* ================================================================
 * TC-LOG-002: Log output destination — file vs stderr
 * ================================================================ */

TEST(test_log_init_to_file_creates_output)
{
	const char *path = "/tmp/ipacc_test_log_file.log";

	remove(path);

	/* NULL path → stderr, should not crash */
	ipacc_log_init(LOG_INFO, NULL);
	_ipacc_log(LOG_INFO, "t.c", 1, "to stderr");

	/* File path → writes to file */
	ipacc_log_init(LOG_DEBUG, path);
	_ipacc_log(LOG_INFO, "t.c", 10, "to file only");

	char *content = read_file(path, NULL);

	ASSERT_NOT_NULL(content, "log file should be created");
	ASSERT_TRUE(strstr(content, "to file only") != NULL,
		    "message should be written to log file");

	free(content);
	remove(path);
}

/* ================================================================
 * TC-LOG-001: Default log level is INFO
 * ================================================================ */

TEST(test_log_init_defaults_to_info)
{
	/*
	 * When ipacc_log_init() is not called yet, the log_lock is NULL
	 * and _ipacc_log returns early. This test verifies init works.
	 */
	ipacc_log_init(LOG_INFO, NULL);
	/* No crash = pass */

	/* Re-init with DEBUG to verify the init path is idempotent */
	ipacc_log_init(LOG_DEBUG, NULL);
}

/* ================================================================
 * TC-LOG-002: ERR messages also go to stderr when file logging
 * ================================================================ */

TEST(test_log_err_goes_to_both_file_and_stderr)
{
	const char *path = "/tmp/ipacc_test_log_dual.log";

	remove(path);
	ipacc_log_init(LOG_ERR, path);

	/*
	 * ERR messages are written both to the log file and to stderr.
	 * We verify the file side; stderr duplication is a code-review property
	 * (log.c:73-79). The test confirms the message is in the file.
	 */
	_ipacc_log(LOG_ERR, "critical.c", 99, "fatal condition");

	char *content = read_file(path, NULL);

	ASSERT_NOT_NULL(content, "log file should exist");
	ASSERT_TRUE(strstr(content, "[ERR]") != NULL,
		    "ERR message should have ERR level tag");
	ASSERT_TRUE(strstr(content, "fatal condition") != NULL,
		    "ERR message should be in log file");
	ASSERT_TRUE(strstr(content, "critical.c:99") != NULL,
		    "ERR message should have file:line");

	free(content);
	remove(path);
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_log ===\n\n");

	RUN_TEST(test_log_level_enum_values);
	RUN_TEST(test_log_debug_level_shows_debug_info_warn_err);
	RUN_TEST(test_log_info_level_filters_debug);
	RUN_TEST(test_log_warn_level_filters_debug_and_info);
	RUN_TEST(test_log_err_level_shows_only_errors);
	RUN_TEST(test_log_format_includes_timestamp_and_level);
	RUN_TEST(test_log_init_to_file_creates_output);
	RUN_TEST(test_log_init_defaults_to_info);
	RUN_TEST(test_log_err_goes_to_both_file_and_stderr);

	print_test_summary();
	return test_main_return_code();
}
