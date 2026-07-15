#ifndef IPACC_SESSION_H
#define IPACC_SESSION_H

#include <stdint.h>
#include <lkl_host.h>
#include "list.h"
#include "classify.h"
#include "config.h"

/* Convenience wrappers for host mutex ops — used throughout ipacc-ng modules */
#define lkl_mutex_alloc(rec)	lkl_host_ops.mutex_alloc(rec)
#define lkl_mutex_free(m)	lkl_host_ops.mutex_free(m)
#define lkl_mutex_lock(m)	lkl_host_ops.mutex_lock(m)
#define lkl_mutex_unlock(m)	lkl_host_ops.mutex_unlock(m)

/* Buffer bounds: 2*BDP clamped to [64KB, 256MB] */
#define SESS_BUF_MIN		(64 * 1024)
#define SESS_BUF_MAX		(256ULL * 1024 * 1024)

/* Session states */
enum sess_state {
	SESS_FREE = 0,
	SESS_ACCEPTING,
	SESS_CONNECTING,
	SESS_ESTABLISHED,
	SESS_HALF_CLOSE,
	SESS_CLOSED,
};

/* Directions */
#define DIR_LAN2WAN  0
#define DIR_WAN2LAN  1

/* Per-direction buffer */
struct sess_buf {
	uint8_t  *data;
	int       len;
	int       cap;
	int       offset;
};

/*
 * SYN pending table — stores the original 4-tuple of SYN packets so that
 * proxy_accept() can recover the real destination after LKL's TCP hook
 * rewrites it.  Entries are removed once a session is created; the
 * timeout only fires for abandoned half-open connections.
 */
#define SYN_PENDING_MAX		256

/* Expiry threshold: RTT×8, floored at 5 s. */
#define SYN_PENDING_EXPIRE_MS(_rtt_ms) \
	(((_rtt_ms) * 8) > 5000 ? ((_rtt_ms) * 8) : 5000)

struct syn_pending_entry {
	uint32_t	  src_ip;
	uint32_t	  dst_ip;
	uint16_t	  src_port;
	uint16_t	  dst_port;
	uint64_t	  timestamp;
	int		  used;
};

struct syn_pending_table {
	struct syn_pending_entry  entries[SYN_PENDING_MAX];
	int			  count;
	int			  expire_ms;
	struct lkl_mutex	 *lock;
};

/* Session hash table (for O(1) lookup per egress packet) */
#define SESS_HASH_BUCKETS	4096

struct sess_hash_table {
	struct hlist_head  buckets[SESS_HASH_BUCKETS];
};

/* Proxy roles */
#define ACCEPT_ON_LAN  0
#define ACCEPT_ON_WAN  1

struct ipacc_session {
	struct list_head  list;
	struct hlist_node hnode;

	int		  lan_fd;
	int		  wan_fd;

	enum sess_state   state;
	int		  role;

	uint32_t	  orig_src_ip;
	uint32_t	  orig_dst_ip;
	uint16_t	  orig_src_port;
	uint16_t	  orig_dst_port;

	uint64_t	  create_time;
	uint64_t	  last_activity;
	uint64_t	  connect_start;

	struct sess_buf   buf[2];

	uint64_t	  bytes_lan2wan;
	uint64_t	  bytes_wan2lan;
	uint32_t	  pkts_lan2wan;
	uint32_t	  pkts_wan2lan;
};

struct session_registry {
	struct list_head	sessions;
	struct sess_hash_table	hash;
	int			count;
	int			max_sessions;
	uint64_t		total_created;
	uint64_t		total_failed;
	struct lkl_mutex	*lock;
};

/* Session registry */
void session_registry_init(struct session_registry *reg, int max_sessions);
void session_registry_destroy(struct session_registry *reg);

struct ipacc_session *session_alloc(struct session_registry *reg,
				    const struct ipacc_cfg_qdisc *qdisc);
void session_free(struct session_registry *reg, struct ipacc_session *sess);

struct ipacc_session *session_lookup_by_fd(struct session_registry *reg,
					   int fd);
struct ipacc_session *session_lookup_by_tuple(struct session_registry *reg,
					      uint32_t src_ip,
					      uint16_t src_port,
					      uint32_t dst_ip,
					      uint16_t dst_port);


void session_hash_insert(struct session_registry *reg,
			 struct ipacc_session *sess);
void session_hash_remove(struct session_registry *reg,
			 struct ipacc_session *sess);

/* Timeout scan */
struct ipacc_ctx;
void session_timeout_scan(struct ipacc_ctx *ctx,
			  int connect_timeout_ms,
			  int half_close_timeout_ms);

/* Buffer operations */
int  session_buffer_append(struct ipacc_session *sess, int dir,
			   const uint8_t *data, int len);
int  session_buffer_drain(struct ipacc_session *sess, int dir, int fd);
void session_buffer_reset(struct sess_buf *buf);

/* Session epoll helper */
void session_epoll_mod(struct ipacc_ctx *ctx, struct ipacc_session *sess,
		       int fd, uint32_t events);

/* SYN pending table — remembers the original 4-tuple of pending TCP SYNs */
void syn_pending_init(struct syn_pending_table *tbl, int expire_ms);
void syn_pending_destroy(struct syn_pending_table *tbl);
int  syn_pending_store(struct syn_pending_table *tbl,
		       const struct five_tuple *tuple);
int  syn_pending_remove(struct syn_pending_table *tbl,
			uint32_t src_ip, uint16_t src_port);
void syn_pending_timeout(struct syn_pending_table *tbl, uint64_t now);

#endif /* IPACC_SESSION_H */
