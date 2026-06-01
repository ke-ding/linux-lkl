#ifndef IPACC_MAIN_H
#define IPACC_MAIN_H

#include <signal.h>
#include "config.h"
#include "netio.h"
#include "session.h"
#include "ipmac.h"
#include "pacing.h"
#include "stats.h"

#define IPACC_MAX_SESSIONS_DEFAULT  4096
#define IPACC_LAN_IDX  0
#define IPACC_WAN_IDX  1
#define IPACC_NUM_NETDEV  2
#define IPACC_MAX_FRAME    1522

/* Signal flags — all are volatile sig_atomic_t for safe access from handlers */
struct ipacc_sig {
	volatile sig_atomic_t terminate;
	volatile sig_atomic_t stats;
	volatile sig_atomic_t running;
	volatile sig_atomic_t shutting_down;
};

/* Error codes */
#define ERR_GENERIC        -1
#define ERR_CFG_PARSE      -2
#define ERR_CFG_VALIDATE   -3
#define ERR_NETIO_OPEN     -4
#define ERR_NETIO_IO       -5
#define ERR_LKL_INIT       -6
#define ERR_LKL_NETDEV     -7
#define ERR_LKL_SOCKET     -8
#define ERR_SESSION_FULL   -9
#define ERR_TCP_HOOK       -10
#define ERR_PACING         -11
#define ERR_MEMORY         -12
#define ERR_EPOLL          -13
#define ERR_TEST_SETUP     -14

struct ipacc_ctx {
	/* Configuration */
	struct ipacc_cfg	 cfg;

	/* Physical I/O */
	struct ipacc_netio	*lan_netio;
	struct ipacc_netio	*wan_netio;

	/* LKL netdev ids */
	int			 lan_nd_id;
	int			 wan_nd_id;

	/* LKL state */
	int			 lkl_ready;

	/* Proxy */
	int			 lan_listen_fd;
	int			 wan_listen_fd;
	int			 epoll_fd;
	struct session_registry  sessions;
	struct mac_pending_table mac_pending;
	struct ipmac_table	 ipmac;

	/* Derived BDP values (computed once in ipacc_init) */
	uint64_t		 per_socket_buf;

	/* Pacing */
	struct pacing		 pacing;

	/* Statistics */
	struct ipacc_stats	 stats;

	/* Signals */
	struct ipacc_sig	 sig;
};

extern struct ipacc_ctx *g_ctx;

/* main.c functions */
void ipacc_sig_handler(int signo);
int  main(int argc, char **argv);
int  ipacc_init(struct ipacc_ctx *ctx);
void ipacc_run(struct ipacc_ctx *ctx);
void ipacc_shutdown(struct ipacc_ctx *ctx);

/* Time helper - lkl_host_ops.time() returns ns, we need ms */
static inline uint64_t ipacc_time_ms(void)
{
	return lkl_host_ops.time() / 1000000ULL;
}

#endif /* IPACC_MAIN_H */
