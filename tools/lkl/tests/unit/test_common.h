#ifndef TEST_COMMON_H
#define TEST_COMMON_H

/*
 * test_common.h — Shared mock/stub infrastructure for ipacc-ng unit tests
 *
 * IMPORTANT: This file must be included BEFORE any ipacc-ng module headers.
 * It blocks the real LKL kernel headers (_LKL_H, _LKL_HOST_H,
 * _ASM_UAPI_LKL_HOST_OPS_H) and provides minimal stub types + mock syscalls,
 * so unit tests can link against ipacc-ng module .o files without a running
 * LKL kernel instance.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <pthread.h>
#include <errno.h>
#include <arpa/inet.h>

/* ================================================================
 * Phase 1 — Minimal LKL type stubs
 * ================================================================ */

/* struct lkl_mutex — wrapping pthread for test use */
struct lkl_mutex {
	pthread_mutex_t m;
};

/* Opaque forward declarations (real defs not needed by ipacc-ng modules) */
struct lkl_sem;
struct lkl_tls_key;
struct lkl_dev_pci_ops;

typedef unsigned long lkl_thread_t;

struct lkl_jmp_buf {
	unsigned long buf[128];
};

enum lkl_prot {
	LKL_PROT_NONE = 0,
	LKL_PROT_READ = 1,
	LKL_PROT_WRITE = 2,
	LKL_PROT_EXEC = 4,
};

/* Forward declaration needed by lkl_dev_net_ops */
struct lkl_netdev;

/*
 * Mirror the LKL netdev types that netio.h references.
 * These match the real definitions in lkl_host.h byte-for-byte.
 */
struct lkl_dev_net_ops {
	int (*tx)(struct lkl_netdev *nd, struct iovec *iov, int cnt);
	int (*rx)(struct lkl_netdev *nd, struct iovec *iov, int cnt);
	int (*poll)(struct lkl_netdev *nd);
	void (*poll_hup)(struct lkl_netdev *nd);
	void (*free)(struct lkl_netdev *nd);
};

struct lkl_netdev {
	struct lkl_dev_net_ops *ops;
	int id;
	uint8_t has_vnet_hdr: 1;
	uint8_t mac[6];
};

/* struct lkl_sockaddr — matches lkl/asm/syscalls.h */
struct lkl_sockaddr {
	unsigned short int sa_family;
	char sa_data[14];
};

/* struct lkl_epoll_event — matches lkl/linux/eventpoll.h */
struct lkl_epoll_event {
	unsigned int events;
	unsigned long long data;
} __attribute__((packed));

/*
 * Full struct lkl_host_operations — must match
 * arch/lkl/include/uapi/asm/host_ops.h exactly so that the
 * designated initializer for lkl_host_ops is ABI-compatible.
 */
struct lkl_host_operations {
	const char *virtio_devices;

	void (*print)(const char *str, int len);
	void (*panic)(void);

	struct lkl_sem* (*sem_alloc)(int count);
	void (*sem_free)(struct lkl_sem *sem);
	void (*sem_up)(struct lkl_sem *sem);
	void (*sem_down)(struct lkl_sem *sem);

	struct lkl_mutex *(*mutex_alloc)(int recursive);
	void (*mutex_free)(struct lkl_mutex *mutex);
	void (*mutex_lock)(struct lkl_mutex *mutex);
	void (*mutex_unlock)(struct lkl_mutex *mutex);

	lkl_thread_t (*thread_create)(void (*f)(void *), void *arg);
	void (*thread_detach)(void);
	void (*thread_exit)(void);
	int (*thread_join)(lkl_thread_t tid);
	lkl_thread_t (*thread_self)(void);
	int (*thread_equal)(lkl_thread_t a, lkl_thread_t b);
	void *(*thread_stack)(unsigned long *size);

	struct lkl_tls_key *(*tls_alloc)(void (*destructor)(void *));
	void (*tls_free)(struct lkl_tls_key *key);
	int (*tls_set)(struct lkl_tls_key *key, void *data);
	void *(*tls_get)(struct lkl_tls_key *key);

	void* (*mem_alloc)(unsigned long);
	void (*mem_free)(void *);
	void* (*page_alloc)(unsigned long size);
	void (*page_free)(void *addr, unsigned long size);

	unsigned long long (*time)(void);

	void* (*timer_alloc)(void (*fn)(void));
	int (*timer_set_oneshot)(void *timer, unsigned long delta);
	void (*timer_free)(void *timer);

	void* (*ioremap)(long addr, int size);
	int (*iomem_access)(const volatile void *addr, void *val, int size,
			    int write);

	void (*jmp_buf_set)(struct lkl_jmp_buf *jmpb, void (*f)(void));
	void (*jmp_buf_longjmp)(struct lkl_jmp_buf *jmpb, int val);

	void* (*memcpy)(void *dest, const void *src, unsigned long count);
	void* (*memset)(void *s, int c, unsigned long count);
	void* (*memmove)(void *dest, const void *src, unsigned long count);

	void* (*mmap)(void *addr, unsigned long size, enum lkl_prot prot);
	int (*munmap)(void *addr, unsigned long size);

	void (*shmem_init)(unsigned long size);
	void *(*shmem_mmap)(void *addr, unsigned long pg_off, unsigned long size,
				enum lkl_prot prot);

	struct lkl_dev_pci_ops *pci_ops;
};

/* ================================================================
 * Phase 2 — Block real LKL headers
 * ================================================================ */

#define _ASM_UAPI_LKL_HOST_OPS_H
#define _LKL_HOST_H
#define _LKL_H
#define _LKL_LIBC_COMPAT_H

/*
 * Rename main.h's 'main' declaration to avoid conflict with test runners.
 * Each test file must #undef main before its own main() function.
 */
#define main ipacc_main_entry

/* ================================================================
 * Phase 3 — Mock lkl_host_ops implementations
 * ================================================================ */

static struct lkl_mutex *mock_mutex_alloc(int recursive)
{
	struct lkl_mutex *m = calloc(1, sizeof(*m));
	if (!m)
		return NULL;
	pthread_mutexattr_t attr;

	pthread_mutexattr_init(&attr);
	if (recursive)
		pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&m->m, &attr);
	pthread_mutexattr_destroy(&attr);
	return m;
}

static void mock_mutex_free(struct lkl_mutex *m)
{
	if (m) {
		pthread_mutex_destroy(&m->m);
		free(m);
	}
}

static void mock_mutex_lock(struct lkl_mutex *m)
{
	if (m)
		pthread_mutex_lock(&m->m);
}

static void mock_mutex_unlock(struct lkl_mutex *m)
{
	if (m)
		pthread_mutex_unlock(&m->m);
}

static void mock_panic(void) { abort(); }

/* mock thread: creates POSIX threads for unit tests */
static lkl_thread_t mock_thread_create(void (*f)(void *), void *arg)
{
	pthread_t thread;
	int ret = pthread_create(&thread, NULL,
				 (void *(*)(void *))f, arg);
	(void)ret;
	return (lkl_thread_t)thread;
}

static int mock_thread_join(lkl_thread_t tid)
{
	return pthread_join((pthread_t)tid, NULL);
}

static lkl_thread_t mock_thread_self(void)
{
	return (lkl_thread_t)pthread_self();
}

static int mock_thread_equal(lkl_thread_t a, lkl_thread_t b)
{
	return pthread_equal((pthread_t)a, (pthread_t)b);
}

/* mock time: starts at 0, manually advanced by tests */
static unsigned long long _mock_time_ns;

static unsigned long long mock_time_ns(void)
{
	return _mock_time_ns;
}

static inline void mock_time_advance_ms(uint64_t ms)
{
	_mock_time_ns += ms * 1000000ULL;
}

static inline void mock_time_set_ms(uint64_t ms)
{
	_mock_time_ns = ms * 1000000ULL;
}

/*
 * The global lkl_host_ops — ipacc-ng modules dereference this directly.
 * Only the 6 fields actually used by ipacc-ng are filled; the rest stay NULL
 * (zero-initialized by the designated initializer).  Tests and modules that
 * call an unset op will segfault — this is intentional, so missing mocks are
 * caught immediately.
 */
struct lkl_host_operations lkl_host_ops = {
	.thread_create	= mock_thread_create,
	.thread_join	= mock_thread_join,
	.thread_self	= mock_thread_self,
	.thread_equal	= mock_thread_equal,
	.mutex_alloc	= mock_mutex_alloc,
	.mutex_free	= mock_mutex_free,
	.mutex_lock	= mock_mutex_lock,
	.mutex_unlock	= mock_mutex_unlock,
	.panic		= mock_panic,
	.time		= mock_time_ns,
};

/* ================================================================
 * Phase 4 — Mock LKL syscalls
 * ================================================================ */

#define MOCK_MAX_FDS 256
static int _mock_fd_alloced[MOCK_MAX_FDS];
static int _mock_next_fd = 100;

long lkl_sys_socket(int family, int type, int protocol)
{
	int fd = _mock_next_fd++;
	if (fd >= MOCK_MAX_FDS)
		return -24; /* EMFILE */
	_mock_fd_alloced[fd] = 1;
	return fd;
}

long lkl_sys_close(int fd)
{
	if (fd >= 0 && fd < MOCK_MAX_FDS)
		_mock_fd_alloced[fd] = 0;
	return 0;
}

long lkl_sys_shutdown(int fd, int how)
{
	(void)fd; (void)how;
	return 0;
}

long lkl_sys_write(int fd, const char *buf, long len)
{
	(void)fd; (void)buf;
	return len;
}

long lkl_sys_read(int fd, char *buf, long len)
{
	(void)fd; (void)buf; (void)len;
	return 0;
}

/* Opt-in setsockopt call counter for socket option verification */
static int _mock_setsockopt_call_count;

static inline void mock_setsockopt_reset(void)
{
	_mock_setsockopt_call_count = 0;
}

static inline int mock_setsockopt_count(void)
{
	return _mock_setsockopt_call_count;
}

long lkl_sys_setsockopt(int fd, int level, int optname,
			const char *optval, int optlen)
{
	(void)fd; (void)level; (void)optname; (void)optval; (void)optlen;
	_mock_setsockopt_call_count++;
	return 0;
}

long lkl_sys_getsockopt(int fd, int level, int optname,
			char *optval, int *optlen)
{
	(void)fd;
	if (level == 6 /* SOL_TCP */ && optname == 13 /* TCP_CONGESTION */) {
		if (optval && optlen && *optlen >= 4) {
			strncpy(optval, "bbr", *optlen);
			*optlen = 4;
		}
		return 0;
	}
	if (level == 1 /* SOL_SOCKET */ && (optname == 7 || optname == 8)) {
		if (optval && optlen && *optlen >= (int)sizeof(int)) {
			*(int *)optval = 12 * 1024 * 1024;
			*optlen = sizeof(int);
		}
		return 0;
	}
	return 0;
}

long lkl_sys_bind(int fd, const struct lkl_sockaddr *addr, int addrlen)
{
	(void)fd; (void)addr; (void)addrlen;
	return 0;
}

long lkl_sys_listen(int fd, int backlog)
{
	(void)fd; (void)backlog;
	return 0;
}

long lkl_sys_accept(int fd, struct lkl_sockaddr *addr, int *addrlen)
{
	(void)fd; (void)addr; (void)addrlen;
	int new_fd = _mock_next_fd++;
	if (new_fd >= MOCK_MAX_FDS)
		return -24;
	_mock_fd_alloced[new_fd] = 1;
	return new_fd;
}

long lkl_sys_connect(int fd, const struct lkl_sockaddr *addr, int addrlen)
{
	(void)fd; (void)addr; (void)addrlen;
	return 0;
}

long lkl_sys_epoll_create(int size)
{
	(void)size;
	return _mock_next_fd++;
}

long lkl_sys_epoll_ctl(int epfd, int op, int fd, struct lkl_epoll_event *ev)
{
	(void)epfd; (void)op; (void)fd; (void)ev;
	return 0;
}

long lkl_sys_epoll_wait(int epfd, struct lkl_epoll_event *evs,
			int maxevents, int timeout)
{
	(void)epfd; (void)evs; (void)maxevents; (void)timeout;
	return 0;
}

int lkl_netdev_get_ifindex(int nd_id)
{
	if (nd_id >= 0)
		return nd_id + 1;
	return -1;
}

int lkl_tcp_hook_register_by_index(int ifindex)
{
	/* Mock: return 0 for valid ifindex, -ENODEV otherwise */
	if (ifindex > 0)
		return 0;
	return -19; /* -ENODEV */
}

void lkl_tcp_hook_unregister_by_index(int ifindex)
{
	(void)ifindex;
	/* Mock: no-op, always succeeds */
}

long lkl_sys_fcntl(int fd, int cmd, long arg)
{
	(void)fd; (void)cmd; (void)arg;
	return 0;
}

long lkl_sys_ioctl(int fd, int req, long arg)
{
	(void)fd; (void)req; (void)arg;
	return 0;
}

/*
 * lkl_syscall — kernel syscall dispatcher.
 * Module .o files compiled with real LKL headers may call this via
 * static-inline wrappers.  Provide a trivial mock so the linker
 * doesn't fail; real LKL kernel integration tests use the actual
 * implementation.
 */
long lkl_syscall(long no, long *params)
{
	/*
	 * Unit tests verify logic, not kernel behaviour.
	 * Return 0 (success) so socket setup calls in
	 * wan_socket_setup() etc. proceed without error.
	 * Real kernel integration is tested in E2E tests.
	 */
	(void)no;
	(void)params;
	return 0;
}

/* lkl_strerror — returns a static string for the given error code */
const char *lkl_strerror(int err)
{
	(void)err;
	return "mock error";
}

/* ================================================================
 * Phase 5 — Simple test framework
 * ================================================================ */

static int _tests_run;
static int _tests_passed;
static int _tests_failed;
static const char *_current_test;

#define TEST(name) \
	static void name(void); \
	static void name(void)

#define RUN_TEST(name) do { \
	_current_test = #name; \
	_tests_run++; \
	printf("  RUN  %s ... ", _current_test); \
	fflush(stdout); \
	name(); \
	printf("PASS\n"); \
	_tests_passed++; \
} while (0)

#define ASSERT_TRUE(cond, msg) do { \
	if (!(cond)) { \
		printf("FAIL\n    %s:%d: ASSERT_TRUE(%s) failed: %s\n", \
		       __FILE__, __LINE__, #cond, msg); \
		_tests_failed++; \
		return; \
	} \
} while (0)

#define ASSERT_FALSE(cond, msg) ASSERT_TRUE(!(cond), msg)

#define ASSERT_EQ(a, b, msg) do { \
	int64_t _a = (int64_t)(a); \
	int64_t _b = (int64_t)(b); \
	if (_a != _b) { \
		printf("FAIL\n    %s:%d: ASSERT_EQ(%s==%lld, %s==%lld) failed: %s\n", \
		       __FILE__, __LINE__, #a, (long long)_a, #b, (long long)_b, msg); \
		_tests_failed++; \
		return; \
	} \
} while (0)

#define ASSERT_NEQ(a, b, msg) do { \
	int64_t _a = (int64_t)(a); \
	int64_t _b = (int64_t)(b); \
	if (_a == _b) { \
		printf("FAIL\n    %s:%d: ASSERT_NEQ(%s==%lld) failed: %s\n", \
		       __FILE__, __LINE__, #a, (long long)_a, msg); \
		_tests_failed++; \
		return; \
	} \
} while (0)

#define ASSERT_GT(a, b, msg) do { \
	int64_t _a = (int64_t)(a); \
	int64_t _b = (int64_t)(b); \
	if (!(_a > _b)) { \
		printf("FAIL\n    %s:%d: ASSERT_GT(%s==%lld > %s==%lld) failed: %s\n", \
		       __FILE__, __LINE__, #a, (long long)_a, #b, (long long)_b, msg); \
		_tests_failed++; \
		return; \
	} \
} while (0)

#define ASSERT_NULL(p, msg) do { \
	if ((p) != NULL) { \
		printf("FAIL\n    %s:%d: ASSERT_NULL(%s) failed: %s\n", \
		       __FILE__, __LINE__, #p, msg); \
		_tests_failed++; \
		return; \
	} \
} while (0)

#define ASSERT_NOT_NULL(p, msg) do { \
	if ((p) == NULL) { \
		printf("FAIL\n    %s:%d: ASSERT_NOT_NULL(%s) failed: %s\n", \
		       __FILE__, __LINE__, #p, msg); \
		_tests_failed++; \
		return; \
	} \
} while (0)

#define ASSERT_STREQ(a, b, msg) do { \
	if (strcmp((a), (b)) != 0) { \
		printf("FAIL\n    %s:%d: ASSERT_STREQ('%s' vs '%s') failed: %s\n", \
		       __FILE__, __LINE__, (a), (b), msg); \
		_tests_failed++; \
		return; \
	} \
} while (0)

static void print_test_summary(void)
{
	printf("\n========================================\n");
	printf("Test Summary: %d run, %d passed, %d failed\n",
	       _tests_run, _tests_passed, _tests_failed);
	printf("========================================\n");
}

static int test_main_return_code(void)
{
	return (_tests_failed > 0) ? 1 : 0;
}

/* ================================================================
 * Phase 7: helper — build minimal Ethernet / IP / TCP frame
 * ================================================================ */

__attribute__((unused))
static void build_test_frame(uint8_t *buf, int *len,
			     const uint8_t *smac, const uint8_t *dmac,
			     uint32_t src_ip, uint32_t dst_ip,
			     uint16_t src_port, uint16_t dst_port,
			     int syn, int ack, int is_ipv4)
{
	struct ethhdr {
		uint8_t  h_dest[6];
		uint8_t  h_source[6];
		uint16_t h_proto;
	} __attribute__((packed)) *eth;

	struct iphdr {
		uint8_t  ihl:4, version:4;
		uint8_t  tos;
		uint16_t tot_len;
		uint16_t id;
		uint16_t frag_off;
		uint8_t  ttl;
		uint8_t  protocol;
		uint16_t check;
		uint32_t saddr;
		uint32_t daddr;
	} __attribute__((packed)) *iph;

	struct tcphdr {
		uint16_t source;
		uint16_t dest;
		uint32_t seq;
		uint32_t ack_seq;
		uint16_t res1:4, doff:4, fin:1, syn:1, rst:1, psh:1, ack:1,
			 urg:1, ece:1, cwr:1;
		uint16_t window;
		uint16_t check;
		uint16_t urg_ptr;
	} __attribute__((packed)) *tcph;

	int offset = 0;

	/* Ethernet */
	eth = (struct ethhdr *)(buf + offset);
	memcpy(eth->h_dest, dmac, 6);
	memcpy(eth->h_source, smac, 6);
	eth->h_proto = htons(0x0800); /* IPv4 */
	offset += 14;

	/* IP */
	iph = (struct iphdr *)(buf + offset);
	iph->version = 4;
	iph->ihl = 5;
	iph->tos = 0;
	iph->tot_len = htons(20 + 20); /* IP + TCP headers */
	iph->id = 0;
	iph->frag_off = 0;
	iph->ttl = 64;
	iph->protocol = 6; /* TCP */
	iph->saddr = src_ip;
	iph->daddr = dst_ip;
	iph->check = 0;
	offset += 20;

	/* TCP */
	tcph = (struct tcphdr *)(buf + offset);
	tcph->source = htons(src_port);
	tcph->dest = htons(dst_port);
	tcph->seq = htonl(1000);
	tcph->ack_seq = htonl(0);
	tcph->res1 = 0;
	tcph->doff = 5;
	tcph->fin = 0;
	tcph->syn = syn ? 1 : 0;
	tcph->rst = 0;
	tcph->psh = 0;
	tcph->ack = ack ? 1 : 0;
	tcph->urg = 0;
	tcph->ece = 0;
	tcph->cwr = 0;
	tcph->window = htons(65535);
	tcph->check = 0;
	tcph->urg_ptr = 0;
	offset += 20;

	*len = offset;
	(void)is_ipv4;
}

#endif /* TEST_COMMON_H */
