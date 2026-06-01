# Makefile for ipacc-ng unit tests
#
# Compiles and runs individual unit test binaries for each module.
# Tests are designed to fail where implementation does not yet match
# the design specification (expected: all tests fail).
#
# Usage:
#   make all          - build all test binaries
#   make run          - run all tests and show summary
#   make clean        - remove built files
#   make <target>     - build specific test (e.g., make test_classify)

CC       = gcc
CFLAGS   = -Wall -Wextra -Wno-unused-parameter -g -O0
CFLAGS  += -D_GNU_SOURCE
CFLAGS  += -DLKL_HOST_CONFIG_IPACC_TEST_MODE

# Include paths
IPACC_DIR  = ../../ipacc-ng
INCLUDE_DIR = ../../include
LKL_INCLUDE = $(INCLUDE_DIR)/lkl

INCLUDES  = -I$(IPACC_DIR)
INCLUDES += -I$(INCLUDE_DIR)
INCLUDES += -I.

# Source modules (compiled from ipacc-ng/ directory)
MODULE_SRCS  = $(IPACC_DIR)/classify.c
MODULE_SRCS += $(IPACC_DIR)/config.c
MODULE_SRCS += $(IPACC_DIR)/log.c
MODULE_SRCS += $(IPACC_DIR)/session.c
MODULE_SRCS += $(IPACC_DIR)/pacing.c
MODULE_SRCS += $(IPACC_DIR)/tcp_hook.c
MODULE_SRCS += $(IPACC_DIR)/lkl_proxy.c
MODULE_SRCS += $(IPACC_DIR)/stats.c

MODULE_OBJS = $(MODULE_SRCS:.c=.o)

# Test targets
TEST_TARGETS  = test_classify
TEST_TARGETS += test_config
TEST_TARGETS += test_session
TEST_TARGETS += test_pacing
TEST_TARGETS += test_log
TEST_TARGETS += test_stats
TEST_TARGETS += test_proxy
TEST_TARGETS += test_scps

# Link flags
LDFLAGS  = -lpthread
LDFLAGS += -lm

.PHONY: all clean run

all: $(TEST_TARGETS)

# Build module objects
$(IPACC_DIR)/%.o: $(IPACC_DIR)/%.c
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

# Individual test targets
test_classify: test_classify.c test_common.h $(IPACC_DIR)/classify.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(IPACC_DIR)/classify.o $(LDFLAGS)

test_config: test_config.c test_common.h $(IPACC_DIR)/config.o $(IPACC_DIR)/log.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(IPACC_DIR)/config.o $(IPACC_DIR)/log.o $(LDFLAGS)

test_session: test_session.c test_common.h $(IPACC_DIR)/session.o $(IPACC_DIR)/log.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(IPACC_DIR)/session.o $(IPACC_DIR)/log.o $(LDFLAGS)

test_pacing: test_pacing.c test_common.h $(IPACC_DIR)/pacing.o $(IPACC_DIR)/log.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(IPACC_DIR)/pacing.o $(IPACC_DIR)/log.o $(LDFLAGS)

test_log: test_log.c test_common.h $(IPACC_DIR)/log.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(IPACC_DIR)/log.o $(LDFLAGS)

test_stats: test_stats.c test_common.h $(IPACC_DIR)/stats.o $(IPACC_DIR)/lkl_proxy.o $(IPACC_DIR)/session.o $(IPACC_DIR)/pacing.o $(IPACC_DIR)/log.o $(IPACC_DIR)/ipmac.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(IPACC_DIR)/stats.o $(IPACC_DIR)/lkl_proxy.o $(IPACC_DIR)/session.o $(IPACC_DIR)/pacing.o $(IPACC_DIR)/log.o $(IPACC_DIR)/ipmac.o $(LDFLAGS)

test_proxy: test_proxy.c test_common.h $(IPACC_DIR)/tcp_hook.o $(IPACC_DIR)/lkl_proxy.o $(IPACC_DIR)/session.o $(IPACC_DIR)/pacing.o $(IPACC_DIR)/log.o $(IPACC_DIR)/ipmac.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(IPACC_DIR)/tcp_hook.o $(IPACC_DIR)/lkl_proxy.o $(IPACC_DIR)/session.o $(IPACC_DIR)/pacing.o $(IPACC_DIR)/log.o $(IPACC_DIR)/ipmac.o $(LDFLAGS)

test_scps: test_scps.c test_common.h $(IPACC_DIR)/config.o $(IPACC_DIR)/lkl_proxy.o $(IPACC_DIR)/session.o $(IPACC_DIR)/stats.o $(IPACC_DIR)/log.o $(IPACC_DIR)/pacing.o $(IPACC_DIR)/ipmac.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(IPACC_DIR)/config.o $(IPACC_DIR)/lkl_proxy.o $(IPACC_DIR)/session.o $(IPACC_DIR)/stats.o $(IPACC_DIR)/log.o $(IPACC_DIR)/pacing.o $(IPACC_DIR)/ipmac.o $(LDFLAGS)

# Run all tests
run: all
	@echo "============================================"
	@echo "Running all ipacc-ng unit tests"
	@echo "============================================"
	@echo ""
	@FAILED=0; TOTAL=0; \
	for t in $(TEST_TARGETS); do \
		TOTAL=$$((TOTAL+1)); \
		if [ -x ./$$t ]; then \
			./$$t; ret=$$?; \
			if [ $$ret -ne 0 ]; then \
				FAILED=$$((FAILED+1)); \
			fi; \
		else \
			echo "SKIP $$t (not built)"; \
		fi; \
		echo ""; \
	done; \
	echo "============================================"; \
	echo "Overall: $$TOTAL suites, $$FAILED failed"; \
	echo "============================================"

clean:
	rm -f $(TEST_TARGETS)
	rm -f $(IPACC_DIR)/*.o
	rm -f /tmp/ipacc_test_*.log /tmp/ipacc_test_*.conf

help:
	@echo "ipacc-ng Unit Tests"
	@echo "  make all    - build all test binaries"
	@echo "  make run    - build and run all tests"
	@echo "  make clean  - remove built files"
	@echo "  make <name> - build specific test (e.g., make test_classify)"
