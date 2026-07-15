#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <arpa/inet.h>
#include <lkl.h>
#include <lkl_host.h>
#include <lkl/linux/eventpoll.h>
#include "session.h"
#include "main.h"
#include "log.h"

/* Compute symmetric hash so forward and reverse tuples land in the same bucket */
static inline uint32_t sess_hash(uint32_t src_ip, uint32_t dst_ip,
				 uint16_t src_port, uint16_t dst_port)
{
	return (src_ip ^ dst_ip ^ (uint32_t)(src_port ^ dst_port)) %
		SESS_HASH_BUCKETS;
}

/* Helper: clamp val to [lo, hi] */
static inline uint64_t clamp_u64(uint64_t val, uint64_t lo, uint64_t hi)
{
	if (val < lo)
		return lo;
	if (val > hi)
		return hi;
	return val;
}

/* Forward declaration */
struct ipacc_ctx;

void session_registry_init(struct session_registry *reg, int max_sessions)
{
	int i;

	INIT_LIST_HEAD(&reg->sessions);
	for (i = 0; i < SESS_HASH_BUCKETS; i++)
		INIT_HLIST_HEAD(&reg->hash.buckets[i]);
	reg->count = 0;
	reg->max_sessions = max_sessions;
	reg->total_created = 0;
	reg->total_failed = 0;
	reg->lock = lkl_mutex_alloc(0);
	if (!reg->lock)
		ipacc_log(LOG_ERR, "session_registry: lkl_mutex_alloc failed");
}

void session_registry_destroy(struct session_registry *reg)
{
	if (reg->lock)
		lkl_mutex_free(reg->lock);
}

struct ipacc_session *session_alloc(struct session_registry *reg,
				    const struct ipacc_cfg_qdisc *qdisc)
{
	struct ipacc_session *sess;
	uint64_t bdp;
	int buf_size;

	lkl_mutex_lock(reg->lock);

	if (reg->count >= reg->max_sessions) {
		lkl_mutex_unlock(reg->lock);
		return NULL;
	}

	sess = calloc(1, sizeof(*sess));
	if (!sess)
		goto fail_unlock;

	/* Compute BDP and derive per-direction buffer size:
	 * buf_size = clamp(2 * BDP, SESS_BUF_MIN, SESS_BUF_MAX)
	 */
	bdp = BDP_BYTES(qdisc->wan_bandwidth_bps, qdisc->wan_rtt_ms);
	buf_size = (int)clamp_u64(2ULL * bdp, SESS_BUF_MIN, SESS_BUF_MAX);

	sess->buf[DIR_LAN2WAN].data = calloc(1, buf_size);
	sess->buf[DIR_WAN2LAN].data = calloc(1, buf_size);

	if (!sess->buf[DIR_LAN2WAN].data || !sess->buf[DIR_WAN2LAN].data)
		goto fail_buf;

	sess->buf[DIR_LAN2WAN].cap = buf_size;
	sess->buf[DIR_WAN2LAN].cap = buf_size;

	INIT_LIST_HEAD(&sess->list);
	INIT_HLIST_NODE(&sess->hnode);
	sess->lan_fd = -1;
	sess->wan_fd = -1;

	list_add_tail(&sess->list, &reg->sessions);
	reg->count++;
	reg->total_created++;

	lkl_mutex_unlock(reg->lock);
	return sess;

fail_buf:
	free(sess->buf[DIR_LAN2WAN].data);
	free(sess->buf[DIR_WAN2LAN].data);
	free(sess);
fail_unlock:
	lkl_mutex_unlock(reg->lock);
	return NULL;
}

void session_free(struct session_registry *reg, struct ipacc_session *sess)
{
	lkl_mutex_lock(reg->lock);

	/* Remove from hash table if still linked */
	if (!hlist_unhashed(&sess->hnode))
		hlist_del(&sess->hnode);

	/* Remove from session list */
	list_del(&sess->list);

	reg->count--;

	lkl_mutex_unlock(reg->lock);

	/* Close fds outside the lock */
	if (sess->lan_fd >= 0)
		lkl_sys_close(sess->lan_fd);
	if (sess->wan_fd >= 0)
		lkl_sys_close(sess->wan_fd);

	/* Free buffers */
	free(sess->buf[DIR_LAN2WAN].data);
	free(sess->buf[DIR_WAN2LAN].data);

	/* Free session struct */
	free(sess);
}

void session_hash_insert(struct session_registry *reg,
			 struct ipacc_session *sess)
{
	uint32_t hash;

	lkl_mutex_lock(reg->lock);
	hash = sess_hash(sess->orig_src_ip, sess->orig_dst_ip,
			 sess->orig_src_port, sess->orig_dst_port);
	hlist_add_head(&sess->hnode, &reg->hash.buckets[hash]);
	lkl_mutex_unlock(reg->lock);
}

void session_hash_remove(struct session_registry *reg,
			 struct ipacc_session *sess)
{
	lkl_mutex_lock(reg->lock);
	if (!hlist_unhashed(&sess->hnode))
		hlist_del(&sess->hnode);
	lkl_mutex_unlock(reg->lock);
}

struct ipacc_session *session_lookup_by_tuple(struct session_registry *reg,
					      uint32_t src_ip,
					      uint16_t src_port,
					      uint32_t dst_ip,
					      uint16_t dst_port)
{
	struct ipacc_session *sess;
	uint32_t hash;

	lkl_mutex_lock(reg->lock);

	hash = sess_hash(src_ip, dst_ip, src_port, dst_port);
	hlist_for_each_entry(sess, &reg->hash.buckets[hash], hnode) {
		if (sess->orig_src_ip == src_ip &&
		    sess->orig_dst_ip == dst_ip &&
		    sess->orig_src_port == src_port &&
		    sess->orig_dst_port == dst_port) {
			lkl_mutex_unlock(reg->lock);
			return sess;
		}
		if (sess->orig_src_ip == dst_ip &&
		    sess->orig_dst_ip == src_ip &&
		    sess->orig_src_port == dst_port &&
		    sess->orig_dst_port == src_port) {
			lkl_mutex_unlock(reg->lock);
			return sess;
		}
	}

	lkl_mutex_unlock(reg->lock);
	return NULL;
}

struct ipacc_session *session_lookup_by_fd(struct session_registry *reg, int fd)
{
	struct ipacc_session *sess;

	lkl_mutex_lock(reg->lock);

	list_for_each_entry(sess, &reg->sessions, list) {
		if (sess->lan_fd == fd || sess->wan_fd == fd) {
			lkl_mutex_unlock(reg->lock);
			return sess;
		}
	}

	lkl_mutex_unlock(reg->lock);
	return NULL;
}

void session_timeout_scan(struct ipacc_ctx *ctx,
			  int connect_timeout_ms,
			  int half_close_timeout_ms)
{
	struct session_registry *reg = &ctx->sessions;
	struct ipacc_session *sess, *tmp;
	struct list_head dead_list;
	uint64_t now;

	INIT_LIST_HEAD(&dead_list);

	lkl_mutex_lock(reg->lock);

	now = ipacc_time_ms();

	list_for_each_entry_safe(sess, tmp, &reg->sessions, list) {
		int timed_out = 0;

		if (sess->state == SESS_CONNECTING &&
		    now - sess->connect_start > (uint64_t)connect_timeout_ms)
			timed_out = 1;
		else if (sess->state == SESS_HALF_CLOSE &&
			 now - sess->last_activity > (uint64_t)half_close_timeout_ms)
			timed_out = 1;

		if (!timed_out)
			continue;

		/* Remove from hash and list, move to dead list */
		if (!hlist_unhashed(&sess->hnode))
			hlist_del(&sess->hnode);
		list_del(&sess->list);

		list_add_tail(&sess->list, &dead_list);
		reg->count--;
		reg->total_failed++;
		ctx->stats.sessions_failed++;
		ctx->stats.sessions_timeout++;
	}

	lkl_mutex_unlock(reg->lock);

	/* Close timed-out sessions outside the lock */
	list_for_each_entry_safe(sess, tmp, &dead_list, list) {
		list_del(&sess->list);

		/* Aggregate per-session byte counters to global stats */
		ctx->stats.bytes_tcp_lan2wan += sess->bytes_lan2wan;
		ctx->stats.bytes_tcp_wan2lan += sess->bytes_wan2lan;

		ipacc_log(LOG_INFO,
			  "session timeout: src=%08x:%d dst=%08x:%d state=%d",
			  sess->orig_src_ip, ntohs(sess->orig_src_port),
			  sess->orig_dst_ip, ntohs(sess->orig_dst_port),
			  sess->state);

		/* Remove from epoll, then shutdown and close */
		if (sess->lan_fd >= 0) {
			lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL,
					  sess->lan_fd, NULL);
			lkl_sys_shutdown(sess->lan_fd, 2 /* SHUT_RDWR */);
			lkl_sys_close(sess->lan_fd);
		}
		if (sess->wan_fd >= 0) {
			lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL,
					  sess->wan_fd, NULL);
			lkl_sys_shutdown(sess->wan_fd, 2 /* SHUT_RDWR */);
			lkl_sys_close(sess->wan_fd);
		}

		/* Free buffers */
		free(sess->buf[DIR_LAN2WAN].data);
		free(sess->buf[DIR_WAN2LAN].data);

		free(sess);
	}
}

int session_buffer_append(struct ipacc_session *sess, int dir,
			  const uint8_t *data, int len)
{
	struct sess_buf *buf = &sess->buf[dir];

	if (buf->offset + buf->len + len > buf->cap) {
		ipacc_log(LOG_WARN,
			  "session buffer overflow: dir=%d len=%d cap=%d",
			  dir, buf->len + len, buf->cap);
		return -1;
	}

	memcpy(buf->data + buf->offset + buf->len, data, len);
	buf->len += len;
	return 0;
}

int session_buffer_drain(struct ipacc_session *sess, int dir, int fd)
{
	struct sess_buf *buf = &sess->buf[dir];
	long ret;

	ret = lkl_sys_write(fd, (const char *)(buf->data + buf->offset), buf->len);

	if (ret == buf->len) {
		/* Fully written */
		buf->offset = 0;
		buf->len = 0;
	} else if (ret > 0) {
		/* Partially written */
		buf->offset += (int)ret;
		buf->len -= (int)ret;
	}

	return (int)ret;
}

void session_buffer_reset(struct sess_buf *buf)
{
	buf->offset = 0;
	buf->len = 0;
}

void session_epoll_mod(struct ipacc_ctx *ctx, struct ipacc_session *sess,
		       int fd, uint32_t events)
{
	struct lkl_epoll_event ev;

	(void)sess; /* reserved for future per-session epoll tuning */

	memset(&ev, 0, sizeof(ev));
	ev.events = events;
	ev.data = fd;

	if (lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_MOD, fd, &ev) < 0)
		ipacc_log(LOG_WARN, "session_epoll_mod: epoll mod failed fd=%d", fd);
}

void syn_pending_init(struct syn_pending_table *tbl, int expire_ms)
{
	memset(tbl->entries, 0, sizeof(tbl->entries));
	tbl->count = 0;
	tbl->expire_ms = expire_ms;
	tbl->lock = lkl_mutex_alloc(0);
	if (!tbl->lock)
		ipacc_log(LOG_ERR, "syn_pending: mutex_alloc failed");
}

void syn_pending_destroy(struct syn_pending_table *tbl)
{
	if (tbl->lock) {
		lkl_mutex_free(tbl->lock);
		tbl->lock = NULL;
	}
}

int syn_pending_store(struct syn_pending_table *tbl,
		      const struct five_tuple *tuple)
{
	int i;
	int free_slot = -1;

	lkl_mutex_lock(tbl->lock);

	for (i = 0; i < SYN_PENDING_MAX; i++) {
		if (!tbl->entries[i].used) {
			if (free_slot < 0)
				free_slot = i;
			continue;
		}

		if (tbl->entries[i].src_ip == tuple->src_ip &&
		    tbl->entries[i].dst_ip == tuple->dst_ip &&
		    tbl->entries[i].src_port == tuple->src_port &&
		    tbl->entries[i].dst_port == tuple->dst_port) {
			/* Full 4-tuple match: update timestamp */
			tbl->entries[i].timestamp = ipacc_time_ms();
			lkl_mutex_unlock(tbl->lock);
			return 0;
		}

		if (tbl->entries[i].src_ip == tuple->src_ip &&
		    tbl->entries[i].src_port == tuple->src_port) {
			tbl->entries[i].dst_ip = tuple->dst_ip;
			tbl->entries[i].dst_port = tuple->dst_port;
			tbl->entries[i].timestamp = ipacc_time_ms();
			lkl_mutex_unlock(tbl->lock);
			return 0;
		}
	}

	if (free_slot < 0 || tbl->count >= SYN_PENDING_MAX) {
		lkl_mutex_unlock(tbl->lock);
		return -1;
	}

	tbl->entries[free_slot].src_ip = tuple->src_ip;
	tbl->entries[free_slot].dst_ip = tuple->dst_ip;
	tbl->entries[free_slot].src_port = tuple->src_port;
	tbl->entries[free_slot].dst_port = tuple->dst_port;
	tbl->entries[free_slot].timestamp = ipacc_time_ms();
	tbl->entries[free_slot].used = 1;
	tbl->count++;

	lkl_mutex_unlock(tbl->lock);
	return 0;
}

int syn_pending_remove(struct syn_pending_table *tbl,
		       uint32_t src_ip, uint16_t src_port)
{
	int i;

	lkl_mutex_lock(tbl->lock);

	for (i = 0; i < SYN_PENDING_MAX; i++) {
		if (!tbl->entries[i].used)
			continue;

		if (tbl->entries[i].src_ip == src_ip &&
		    tbl->entries[i].src_port == src_port) {
			tbl->entries[i].used = 0;
			tbl->count--;
			lkl_mutex_unlock(tbl->lock);
			return 0;
		}
	}

	lkl_mutex_unlock(tbl->lock);
	return -1;
}

void syn_pending_timeout(struct syn_pending_table *tbl, uint64_t now)
{
	int i;

	lkl_mutex_lock(tbl->lock);

	for (i = 0; i < SYN_PENDING_MAX; i++) {
		if (!tbl->entries[i].used)
			continue;

		if (now - tbl->entries[i].timestamp > tbl->expire_ms) {
			tbl->entries[i].used = 0;
			tbl->count--;
		}
	}

	lkl_mutex_unlock(tbl->lock);
}
