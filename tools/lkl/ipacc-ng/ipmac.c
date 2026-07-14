#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <lkl_host.h>
#include "ipmac.h"
#include "main.h"
#include "log.h"

static inline uint32_t ipmac_hash(uint32_t ip)
{
	/* Multiplicative hash: top 8 bits → 256 buckets.
	 * Use 32-bit unsigned (U) not unsigned-long (UL) so the multiply
	 * stays 32-bit on LP64 platforms (x86-64, ARM64, RISC-V 64, etc.),
	 * keeping the result in [0, 255].
	 */
	return (uint32_t)(ip * 0x9e370001U) >> 24;
}

void ipmac_table_init(struct ipmac_table *tbl)
{
	int i;

	for (i = 0; i < IPMAC_HASH_BUCKETS; i++)
		INIT_HLIST_HEAD(&tbl->buckets[i]);

	for (i = 0; i < IPMAC_CACHE_SIZE; i++)
		tbl->cache.e[i] = NULL;

	tbl->cache.clock_hand = 0;
	tbl->count = 0;
}

void ipmac_table_destroy(struct ipmac_table *tbl)
{
	int i;

	for (i = 0; i < IPMAC_HASH_BUCKETS; i++) {
		struct hlist_node *n = tbl->buckets[i].first;

		while (n) {
			struct ipmac_entry *e = hlist_entry(n,
				struct ipmac_entry, hnode);

			n = n->next;
			hlist_del(&e->hnode);
			free(e);
		}
	}
	tbl->count = 0;
}

/*
 * ipmac_upsert - lock-free insert or update one (ip, mac) binding.
 * Entries are never deleted; in-place updates and head insertions
 * are naturally atomic on x86 for aligned fields.  A reader may
 * transiently miss a newly-inserted entry or see a partially-
 * updated MAC, both of which are harmless for L2 address rewriting.
 */
static void ipmac_upsert(struct ipmac_table *tbl, uint32_t ip,
			 const uint8_t *mac, int has_vlan,
			 uint16_t vlan_tpid, uint16_t vlan_tci)
{
	uint32_t bucket = ipmac_hash(ip);
	struct ipmac_entry *e;

	hlist_for_each_entry(e, &tbl->buckets[bucket], hnode) {
		if (e->ip == ip) {
			memcpy(e->mac, mac, 6);
			e->has_vlan = has_vlan;
			e->vlan_tpid = vlan_tpid;
			e->vlan_tci = vlan_tci;
			return;
		}
	}

	/* Not found: allocate and insert at head.  Fully initialise the
	 * entry before making it visible via hlist_add_head() so that a
	 * concurrent lock-free lookup never sees a partially-built node.
	 */
	e = calloc(1, sizeof(*e));
	if (!e)
		return;

	INIT_HLIST_NODE(&e->hnode);
	e->ip = ip;
	memcpy(e->mac, mac, 6);
	e->has_vlan = has_vlan;
	e->vlan_tpid = vlan_tpid;
	e->vlan_tci = vlan_tci;

	/*
	 * Full memory barrier: guarantee all initialisation stores above
	 * are visible to every CPU before hlist_add_head publishes the
	 * entry.  Without this, a concurrent reader on a weakly-ordered
	 * CPU (ARM) may see ip==0 / mac==00:... which causes ipmac_lookup
	 * to miss or return a garbage MAC.
	 */
	__sync_synchronize();
	hlist_add_head(&e->hnode, &tbl->buckets[bucket]);
	/*
	 * Second full barrier: guarantee that hlist_add_head's internal
	 * stores (n->next, h->first) are flushed from the store buffer
	 * before this function returns.  On ARM, without this barrier a
	 * concurrent ipmac_lookup reader may see the new head pointer
	 * but a stale (NULL) next pointer, causing the hash-bucket walk
	 * to terminate early and miss all entries that were already in
	 * the bucket.
	 */
	__sync_synchronize();
	tbl->count++;
}

void ipmac_update(struct ipmac_table *tbl,
		  uint32_t src_ip, const uint8_t *smac,
		  uint32_t dst_ip, const uint8_t *dmac,
		  int has_vlan, uint16_t vlan_tpid, uint16_t vlan_tci)
{
	ipmac_upsert(tbl, src_ip, smac, has_vlan, vlan_tpid, vlan_tci);
	ipmac_upsert(tbl, dst_ip, dmac, has_vlan, vlan_tpid, vlan_tci);
}

int ipmac_lookup(struct ipmac_table *tbl, uint32_t ip,
		 uint8_t *mac, int *has_vlan,
		 uint16_t *vlan_tpid, uint16_t *vlan_tci)
{
	struct ipmac_cache *cache = (struct ipmac_cache *)&tbl->cache;
	struct ipmac_entry *e;
	uint32_t bucket;
	int i;

	/* 1. CLOCK cache scan (8 int compares, lock-free) */
	for (i = 0; i < IPMAC_CACHE_SIZE; i++) {
		e = cache->e[i];
		if (e && e->ip == ip) {
			cache->ref[i] = 1;
			goto found;
		}
	}

	/* 2. Cache miss: walk hash bucket (lock-free, entries never deleted) */
	bucket = ipmac_hash(ip);
	hlist_for_each_entry(e, &tbl->buckets[bucket], hnode) {
		if (e->ip == ip) {
			/* 3. Fill cache via CLOCK replacement */
			int hand = cache->clock_hand;

			while (cache->ref[hand]) {
				cache->ref[hand] = 0;
				hand = (hand + 1) % IPMAC_CACHE_SIZE;
			}
			cache->e[hand] = e;
			cache->ref[hand] = 1;
			cache->clock_hand = (hand + 1) % IPMAC_CACHE_SIZE;
			goto found;
		}
	}

	/* Miss: dump bucket contents for diagnosis */
	{
		uint32_t _ip = ntohl(ip);
		struct ipmac_entry *d;
		int n = 0;

		ipacc_log(LOG_WARN,
			  "ipmac miss: ip=%u.%u.%u.%u bucket=%u tbl_count=%d",
			  (_ip >> 24) & 0xff, (_ip >> 16) & 0xff,
			  (_ip >> 8) & 0xff, _ip & 0xff,
			  bucket, tbl->count);

		hlist_for_each_entry(d, &tbl->buckets[bucket], hnode) {
			uint32_t dip = ntohl(d->ip);
			ipacc_log(LOG_WARN,
				  "  bucket[%u] #%d: ip=%u.%u.%u.%u mac=%02x:%02x:%02x:%02x:%02x:%02x",
				  bucket, n,
				  (dip >> 24) & 0xff, (dip >> 16) & 0xff,
				  (dip >> 8) & 0xff, dip & 0xff,
				  d->mac[0], d->mac[1], d->mac[2],
				  d->mac[3], d->mac[4], d->mac[5]);
			n++;
		}
		ipacc_log(LOG_WARN, "  bucket[%u] total=%d entries", bucket, n);

		ipacc_log(LOG_WARN, "ipmac cache: clock_hand=%d",
			  cache->clock_hand);
		for (i = 0; i < IPMAC_CACHE_SIZE; i++) {
			d = cache->e[i];
			if (d) {
				uint32_t dip = ntohl(d->ip);
				ipacc_log(LOG_WARN,
					  "  cache[%d] ref=%d ip=%u.%u.%u.%u",
					  i, cache->ref[i],
					  (dip >> 24) & 0xff,
					  (dip >> 16) & 0xff,
					  (dip >> 8) & 0xff, dip & 0xff);
			} else {
				ipacc_log(LOG_WARN,
					  "  cache[%d] ref=%d empty", i, cache->ref[i]);
			}
		}
	}
	return 0;

found:
	/*
	 * Full memory barrier: prevent the CPU from observing stale or
	 * speculatively-loaded field values on weakly-ordered CPUs.
	 * Paired with the barrier in ipmac_upsert() before hlist_add_head.
	 */
	__sync_synchronize();
	memcpy(mac, e->mac, 6);
	*has_vlan = e->has_vlan;
	*vlan_tpid = e->vlan_tpid;
	*vlan_tci = e->vlan_tci;
	return 1;
}
