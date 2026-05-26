#ifndef IPACC_SESSION_H
#define IPACC_SESSION_H

#include <stdint.h>
#include <lkl_host.h>
#include "list.h"
#include "classify.h"
#include "rate_ctl.h"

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

/* MAC pending entry */
#define MAC_PENDING_MAX		256
#define MAC_PENDING_TTL_MS	5000

struct mac_pending_entry {
	uint32_t	  src_ip;
	uint32_t	  dst_ip;
	uint16_t	  src_port;
	uint16_t	  dst_port;
	uint8_t		  smac[6];
	uint8_t		  dmac[6];
	int		  has_vlan;
	uint16_t	  vlan_tpid;
	uint16_t	  vlan_tci;
	uint64_t	  timestamp;
	int		  used;
};

struct mac_pending_table {
	struct mac_pending_entry  entries[MAC_PENDING_MAX];
	int			  count;
	struct lkl_mutex	 *lock;
};

/* Session hash table (for O(1) lookup per egress packet) */
#define SESS_HASH_BUCKETS	4096
#define SESS_CACHE_ENTRIES	3

struct sess_hash_table {
	struct hlist_head  buckets[SESS_HASH_BUCKETS];
	struct {
		struct ipacc_session *sess;
		uint32_t	      src_ip, dst_ip;
		uint16_t	      src_port, dst_port;
		int		      lru_age;
	} cache[SESS_CACHE_ENTRIES];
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

	uint8_t		  orig_smac[6];
	uint8_t		  orig_dmac[6];
	int		  has_vlan;
	uint16_t	  orig_vlan_tpid;
	uint16_t	  orig_vlan_tci;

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
				    const struct rate_ctl_cfg *rate_cfg);
void session_free(struct session_registry *reg, struct ipacc_session *sess);

struct ipacc_session *session_lookup_by_fd(struct session_registry *reg,
					   int fd);
struct ipacc_session *session_lookup_by_tuple(struct session_registry *reg,
					      uint32_t src_ip,
					      uint16_t src_port,
					      uint32_t dst_ip,
					      uint16_t dst_port);

/*
 * session_lookup_and_fill_mac - lock-safe lookup that copies MAC/VLAN data
 * while holding the registry lock.  Caller never dereferences a session
 * pointer outside the lock — avoids TOCTOU race with session_timeout_scan().
 * Returns 1 if found (fills smac/dmac/vlan fields), 0 if not found.
 */
int session_lookup_and_fill_mac(struct session_registry *reg,
				uint32_t src_ip, uint16_t src_port,
				uint32_t dst_ip, uint16_t dst_port,
				uint8_t smac[6], uint8_t dmac[6],
				int *has_vlan, uint16_t *vlan_tpid,
				uint16_t *vlan_tci);

void session_hash_insert(struct session_registry *reg,
			 struct ipacc_session *sess);
void session_hash_remove(struct session_registry *reg,
			 struct ipacc_session *sess);

/* Timeout scan */
struct ipacc_ctx;
void session_timeout_scan(struct ipacc_ctx *ctx,
			  int connect_timeout_ms,
			  int keepalive_timeout_ms);

/* Buffer operations */
int  session_buffer_append(struct ipacc_session *sess, int dir,
			   const uint8_t *data, int len);
int  session_buffer_drain(struct ipacc_session *sess, int dir, int fd);
void session_buffer_reset(struct sess_buf *buf);

/* Session epoll helper */
void session_epoll_mod(struct ipacc_ctx *ctx, struct ipacc_session *sess,
		       int fd, uint32_t events);

/* MAC pending table */
void mac_pending_init(struct mac_pending_table *tbl);
void mac_pending_destroy(struct mac_pending_table *tbl);
int  mac_pending_store(struct mac_pending_table *tbl,
		       const struct five_tuple *tuple,
		       const uint8_t *smac, const uint8_t *dmac,
		       int has_vlan, uint16_t vlan_tpid,
		       uint16_t vlan_tci);
void mac_pending_timeout(struct mac_pending_table *tbl, uint64_t now);
int  mac_pending_lookup_tx(struct mac_pending_table *tbl,
			   uint32_t dst_ip, uint16_t dst_port,
			   uint8_t *smac, uint8_t *dmac,
			   int *has_vlan, uint16_t *vlan_tpid,
			   uint16_t *vlan_tci);

#endif /* IPACC_SESSION_H */
