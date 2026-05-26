# Makefile for ipacc-ng integration tests
#
# Integration tests verify cross-module interaction contracts
# defined in the detailed design document (§3.1.6 I/O data flow, §9 key sequences).
#
# Usage:
#   make all          - build all integration test binaries
#   make run          - build and run all tests
#   make clean        - remove built files

CC       = gcc
CFLAGS   = -Wall -Wextra -Wno-unused-parameter -g -O0
CFLAGS  += -D_GNU_SOURCE
CFLAGS  += -DLKL_HOST_CONFIG_IPACC_TEST_MODE

# Include paths
IPACC_DIR  = ../../ipacc-ng
INCLUDE_DIR = ../../include
UNIT_DIR    = ../unit

INCLUDES  = -I$(IPACC_DIR)
INCLUDES += -I$(INCLUDE_DIR)
INCLUDES += -I$(UNIT_DIR)

# Module objects (built in unit/ directory)
MODULE_OBJ_DIR = ../unit
MODULE_OBJS  = $(MODULE_OBJ_DIR)/$(IPACC_DIR)/classify.o
MODULE_OBJS += $(MODULE_OBJ_DIR)/$(IPACC_DIR)/session.o
MODULE_OBJS += $(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o
MODULE_OBJS += $(MODULE_OBJ_DIR)/$(IPACC_DIR)/config.o
MODULE_OBJS += $(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o
MODULE_OBJS += $(MODULE_OBJ_DIR)/$(IPACC_DIR)/stats.o

# Integration test targets
INTEG_TARGETS  = test_classify_session
INTEG_TARGETS += test_mac_pending
INTEG_TARGETS += test_session_rate
INTEG_TARGETS += test_data_path
INTEG_TARGETS += test_classify_adapter

LDFLAGS  = -lpthread -lm

.PHONY: all clean run

all: $(INTEG_TARGETS)

# Build module objects (reuse from unit tests)
$(MODULE_OBJ_DIR)/$(IPACC_DIR)/%.o:
	$(MAKE) -C $(UNIT_DIR) $(IPACC_DIR)/$*.o

# test_classify_session: classify + session integration
test_classify_session: test_classify_session.c $(MODULE_OBJ_DIR)/$(IPACC_DIR)/classify.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/session.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/classify.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/session.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o $(LDFLAGS)

# test_mac_pending: classify + MAC pending integration
test_mac_pending: test_mac_pending.c $(MODULE_OBJ_DIR)/$(IPACC_DIR)/classify.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/session.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/classify.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/session.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o $(LDFLAGS)

# test_session_rate: session + rate_ctl integration
test_session_rate: test_session_rate.c $(MODULE_OBJ_DIR)/$(IPACC_DIR)/session.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/session.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o $(LDFLAGS)

# test_data_path: classify + session + buffer data path integration
test_data_path: test_data_path.c $(MODULE_OBJ_DIR)/$(IPACC_DIR)/classify.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/session.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/classify.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/session.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o $(LDFLAGS)

# test_classify_adapter: classify + rate_ctl + stats (non-TCP forwarding path)
test_classify_adapter: test_classify_adapter.c $(MODULE_OBJ_DIR)/$(IPACC_DIR)/classify.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o $(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/classify.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/rate_ctl.o \
		$(MODULE_OBJ_DIR)/$(IPACC_DIR)/log.o $(LDFLAGS)

run: all
	@echo "============================================"
	@echo "Running all ipacc-ng integration tests"
	@echo "============================================"
	@echo ""
	@FAILED=0; TOTAL=0; \
	for t in $(INTEG_TARGETS); do \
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
	rm -f $(INTEG_TARGETS)

help:
	@echo "ipacc-ng Integration Tests"
	@echo "  make all    - build all integration test binaries"
	@echo "  make run    - build and run all integration tests"
	@echo "  make clean  - remove built files"
