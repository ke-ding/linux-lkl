# IP-to-MAC Mapping Table Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Replace the redundant MAC address flow (SYN→pending→session→TX lookup) with a global IP→MAC hash table + CLOCK cache shared directly between RX and TX paths.

**Architecture:** New `ipmac_table` (256-bucket hash + 8-entry CLOCK pointer cache) in `ipmac.c/h`. RX SYN updates the table; TX egress looks up src_IP and dst_IP lock-free. Slim pending table retains only 5-tuple for `proxy_accept` dst recovery. Session MAC fields and `session_lookup_and_fill_mac` deleted.

**Tech Stack:** C, LKL host ops (mutex), kernel-style hlist, multiplicative hash

---

### Task 1: Create ipmac.h — data structures and API

**Files:**
- Create: `tools/lkl/ipacc-ng/ipmac.h`

- [ ] **Step 1: Write ipmac.h**

```c
#ifndef IPACC_IPMAC_H
#define IPACC_IPMAC_H

#include <stdint.h>
#include "list.h"

#define IPMAC_CACHE_SIZE   8
#define IPMAC_HASH_BUCKETS 256

struct ipmac_entry {
	struct hlist_node hnode;
	uint32_t          ip;           /* network byte order */
	uint8_t           mac[6];
	int               has_vlan;
	uint16_t          vlan_tpid;
	uint16_t          vlan_tci;
};

struct ipmac_cache {
	struct ipmac_entry *e[IPMAC_CACHE_SIZE];
	uint8_t             ref[IPMAC_CACHE_SIZE];
	int                 clock_hand;
};

struct ipmac_table {
	struct hlist_head buckets[IPMAC_HASH_BUCKETS];
	struct ipmac_cache cache;
	struct lkl_mutex  *lock;
	int               count;
};

void ipmac_table_init(struct ipmac_table *tbl);
void ipmac_table_destroy(struct ipmac_table *tbl);

/* RX: update on TCP SYN. Caller holds no locks. */
void ipmac_update(struct ipmac_table *tbl,
		  uint32_t src_ip, const uint8_t *smac,
		  uint32_t dst_ip, const uint8_t *dmac,
		  int has_vlan, uint16_t vlan_tpid, uint16_t vlan_tci);

/* TX: lookup IP -> MAC. Lock-free. Returns 1 if found, 0 if not. */
int ipmac_lookup(struct ipmac_table *tbl, uint32_t ip,
		 uint8_t *mac, int *has_vlan,
		 uint16_t *vlan_tpid, uint16_t *vlan_tci);

#endif /* IPACC_IPMAC_H */
```

- [ ] **Step 2: Commit**

```bash
git add tools/lkl/ipacc-ng/ipmac.h
git commit -m "ipacc-ng: add ipmac.h - IP-to-MAC mapping table API"
```

---

### Task 2: Create ipmac.c — implementation

**Files:**
- Create: `tools/lkl/ipacc-ng/ipmac.c`

- [ ] **Step 1: Write ipmac.c**

```c
#include <stdlib.h>
#include <string.h>
#include <lkl_host.h>
#include "ipmac.h"
#include "main.h"
#include "log.h"

static inline uint32_t ipmac_hash(uint32_t ip)
{
	/* Multiplicative hash: top 8 bits → 256 buckets */
	return (ip * 0x9e370001UL) >> 24;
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

	tbl->lock = lkl_mutex_alloc(0);
	if (!tbl->lock)
		ipacc_log(LOG_ERR, "ipmac: lkl_mutex_alloc failed");
}

void ipmac_table_destroy(struct ipmac_table *tbl)
{
	int i;

	if (tbl->lock) {
		/* Free all entries */
		lkl_mutex_lock(tbl->lock);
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
		lkl_mutex_unlock(tbl->lock);
		lkl_mutex_free(tbl->lock);
		tbl->lock = NULL;
	}
}

/*
 * ipmac_upsert - insert or update one (ip, mac) binding.  Caller holds lock.
 */
static void ipmac_upsert(struct ipmac_table *tbl, uint32_t ip,
			 const uint8_t *mac, int has_vlan,
			 uint16_t vlan_tpid, uint16_t vlan_tci)
{
	uint32_t bucket = ipmac_hash(ip);
	struct ipmac_entry *e;

	hlist_for_each_entry(e, &tbl->buckets[bucket], hnode) {
		if (e->ip == ip) {
			/* In-place update: cache pointers auto-see new MAC */
			memcpy(e->mac, mac, 6);
			e->has_vlan = has_vlan;
			e->vlan_tpid = vlan_tpid;
			e->vlan_tci = vlan_tci;
			return;
		}
	}

	/* Not found: allocate and insert at head */
	e = calloc(1, sizeof(*e));
	if (!e)
		return;

	INIT_HLIST_NODE(&e->hnode);
	e->ip = ip;
	memcpy(e->mac, mac, 6);
	e->has_vlan = has_vlan;
	e->vlan_tpid = vlan_tpid;
	e->vlan_tci = vlan_tci;

	hlist_add_head(&e->hnode, &tbl->buckets[bucket]);
	tbl->count++;
}

void ipmac_update(struct ipmac_table *tbl,
		  uint32_t src_ip, const uint8_t *smac,
		  uint32_t dst_ip, const uint8_t *dmac,
		  int has_vlan, uint16_t vlan_tpid, uint16_t vlan_tci)
{
	lkl_mutex_lock(tbl->lock);
	ipmac_upsert(tbl, src_ip, smac, has_vlan, vlan_tpid, vlan_tci);
	ipmac_upsert(tbl, dst_ip, dmac, has_vlan, vlan_tpid, vlan_tci);
	lkl_mutex_unlock(tbl->lock);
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

	return 0;

found:
	memcpy(mac, e->mac, 6);
	*has_vlan = e->has_vlan;
	*vlan_tpid = e->vlan_tpid;
	*vlan_tci = e->vlan_tci;
	return 1;
}
```


- [ ] **Step 2: Commit**

```bash
git add tools/lkl/ipacc-ng/ipmac.c
git commit -m "ipacc-ng: add ipmac.c - IP-to-MAC hash table with CLOCK cache"
```

---

### Task 3: Add ipmac.o to Build

**Files:**
- Modify: `tools/lkl/ipacc-ng/Build:1`

- [ ] **Step 1: Add ipmac.o to the object list**

```diff
-ipacc-ng-y := main.o netio.o classify.o lkl_proxy.o \
+ipacc-ng-y := main.o netio.o classify.o lkl_proxy.o ipmac.o \
```

- [ ] **Step 2: Commit**

```bash
git add tools/lkl/ipacc-ng/Build
git commit -m "ipacc-ng: add ipmac.o to build"
```

---

### Task 4: Simplify session.h — remove MAC fields from session and pending table

**Files:**
- Modify: `tools/lkl/ipacc-ng/session.h`

- [ ] **Step 1: Remove MAC/VLAN fields from mac_pending_entry**

In `struct mac_pending_entry` (lines 46-58), remove `smac`, `dmac`, `has_vlan`, `vlan_tpid`, `vlan_tci` fields:

```diff
 struct mac_pending_entry {
 	uint32_t	  src_ip;
 	uint32_t	  dst_ip;
 	uint16_t	  src_port;
 	uint16_t	  dst_port;
-	uint8_t		  smac[6];
-	uint8_t		  dmac[6];
-	int		  has_vlan;
-	uint16_t	  vlan_tpid;
-	uint16_t	  vlan_tci;
 	uint64_t	  timestamp;
 	int		  used;
 };
```

- [ ] **Step 2: Remove 3-entry LRU cache from sess_hash_table**

```diff
-/* Session hash table (for O(1) lookup per egress packet) */
 #define SESS_HASH_BUCKETS	4096
-#define SESS_CACHE_ENTRIES	3

 struct sess_hash_table {
 	struct hlist_head  buckets[SESS_HASH_BUCKETS];
-	struct {
-		struct ipacc_session *sess;
-		uint32_t	      src_ip, dst_ip;
-		uint16_t	      src_port, dst_port;
-		int		      lru_age;
-	} cache[SESS_CACHE_ENTRIES];
 };
```

- [ ] **Step 3: Remove MAC/VLAN fields from ipacc_session**

```diff
-	uint8_t		  orig_smac[6];
-	uint8_t		  orig_dmac[6];
-	int		  has_vlan;
-	uint16_t	  orig_vlan_tpid;
-	uint16_t	  orig_vlan_tci;
```

- [ ] **Step 4: Remove session_lookup_and_fill_mac declaration and mac_pending_lookup_tx declaration**

```diff
-int session_lookup_and_fill_mac(struct session_registry *reg,
-				uint32_t src_ip, uint16_t src_port,
-				uint32_t dst_ip, uint16_t dst_port,
-				uint8_t smac[6], uint8_t dmac[6],
-				int *has_vlan, uint16_t *vlan_tpid,
-				uint16_t *vlan_tci);
```

```diff
-int  mac_pending_lookup_tx(struct mac_pending_table *tbl,
-			   uint32_t dst_ip, uint16_t dst_port,
-			   uint8_t *smac, uint8_t *dmac,
-			   int *has_vlan, uint16_t *vlan_tpid,
-			   uint16_t *vlan_tci);
```

- [ ] **Step 5: Update mac_pending_store signature — remove MAC/VLAN params**

```diff
 int  mac_pending_store(struct mac_pending_table *tbl,
-		       const struct five_tuple *tuple,
-		       const uint8_t *smac, const uint8_t *dmac,
-		       int has_vlan, uint16_t vlan_tpid,
-		       uint16_t vlan_tci);
+		       const struct five_tuple *tuple);
```

- [ ] **Step 6: Commit**

```bash
git add tools/lkl/ipacc-ng/session.h
git commit -m "ipacc-ng: remove MAC fields from session and pending table structs"
```

---

### Task 5: Simplify session.c — remove dead MAC code

**Files:**
- Modify: `tools/lkl/ipacc-ng/session.c`

- [ ] **Step 1: In session_registry_init, remove cache init loop**

```diff
-	for (i = 0; i < SESS_CACHE_ENTRIES; i++)
-		reg->hash.cache[i].sess = NULL;
```

- [ ] **Step 2: In session_free, remove cache cleanup loop**

```diff
-	/* Remove from LRU cache (clear any slot pointing to this session) */
-	for (i = 0; i < SESS_CACHE_ENTRIES; i++) {
-		if (reg->hash.cache[i].sess == sess)
-			reg->hash.cache[i].sess = NULL;
-	}
```

- [ ] **Step 3: In session_lookup_by_tuple, remove cache code**

Remove the LRU cache scan and cache_insert logic. Keep only the hash bucket walk. The function becomes:

```c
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
```

- [ ] **Step 4: Delete session_lookup_and_fill_mac entirely**

Remove the entire function (lines 251-341).

- [ ] **Step 5: In session_timeout_scan, remove cache cleanup**

```diff
-		/* Clear LRU cache entries pointing to this session */
-		for (i = 0; i < SESS_CACHE_ENTRIES; i++) {
-			if (reg->hash.cache[i].sess == sess)
-				reg->hash.cache[i].sess = NULL;
-		}
```

- [ ] **Step 6: Simplify mac_pending_store — remove MAC/VLAN writes**

Update `mac_pending_store` signature and body to not accept/store MAC/VLAN params:

```c
int mac_pending_store(struct mac_pending_table *tbl,
		      const struct five_tuple *tuple)
{
	int i;
	int free_slot = -1;

	lkl_mutex_lock(tbl->lock);

	for (i = 0; i < MAC_PENDING_MAX; i++) {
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

	if (free_slot < 0 || tbl->count >= MAC_PENDING_MAX) {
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
```

- [ ] **Step 7: Delete mac_pending_lookup_tx entirely**

Remove the entire function (lines 599-632 of the current file).

- [ ] **Step 8: Commit**

```bash
git add tools/lkl/ipacc-ng/session.c
git commit -m "ipacc-ng: remove session MAC lookup and pending MAC fields"
```

---

### Task 6: Update netio.c — use ipmac in adapter_tx and adapter_rx

**Files:**
- Modify: `tools/lkl/ipacc-ng/netio.c`

- [ ] **Step 1: Add ipmac.h include**

```diff
+#include "ipmac.h"
```

- [ ] **Step 2: Replace adapter_tx MAC lookup (lines 70-215)**

Replace the entire `session_lookup_and_fill_mac` + `mac_pending_lookup_tx` block with two `ipmac_lookup` calls. The key change is in lines 112-177: replace the existing dual-lookup logic.

Old code (lines 112-177):
```c
		if (!session_lookup_and_fill_mac(&adp->ctx->sessions,
						info.tuple.src_ip, info.tuple.src_port,
						info.tuple.dst_ip, info.tuple.dst_port,
						smac, dmac,
						&has_vlan, &vlan_tpid, &vlan_tci)) {
			if (mac_pending_lookup_tx(&adp->ctx->mac_pending,
						  info.tuple.dst_ip,
						  info.tuple.dst_port,
						  smac, dmac,
						  &has_vlan, &vlan_tpid,
						  &vlan_tci) < 0) {
				/* ... stale_drop logging ... */
				return 0;
			}
		}
```

New code:
```c
	{
		uint32_t _sip = ntohl(info.tuple.src_ip);
		uint32_t _dip = ntohl(info.tuple.dst_ip);

		if (!ipmac_lookup(&adp->ctx->ipmac, info.tuple.src_ip,
				  smac, &has_vlan, &vlan_tpid, &vlan_tci)) {
			ipacc_log(LOG_WARN,
				  "tx ipmac miss src role=%s syn=%d "
				  "%u.%u.%u.%u:%u -> %u.%u.%u.%u:%u",
				  adp->role == NETIO_ROLE_LAN ? "LAN" : "WAN",
				  info.is_syn,
				  (_sip >> 24) & 0xff, (_sip >> 16) & 0xff,
				  (_sip >> 8) & 0xff, _sip & 0xff,
				  ntohs(info.tuple.src_port),
				  (_dip >> 24) & 0xff, (_dip >> 16) & 0xff,
				  (_dip >> 8) & 0xff, _dip & 0xff,
				  ntohs(info.tuple.dst_port));
			return 0;
		}
		if (!ipmac_lookup(&adp->ctx->ipmac, info.tuple.dst_ip,
				  dmac, &has_vlan, &vlan_tpid, &vlan_tci)) {
			ipacc_log(LOG_WARN,
				  "tx ipmac miss dst role=%s syn=%d "
				  "%u.%u.%u.%u:%u -> %u.%u.%u.%u:%u",
				  adp->role == NETIO_ROLE_LAN ? "LAN" : "WAN",
				  info.is_syn,
				  (_sip >> 24) & 0xff, (_sip >> 16) & 0xff,
				  (_sip >> 8) & 0xff, _sip & 0xff,
				  ntohs(info.tuple.src_port),
				  (_dip >> 24) & 0xff, (_dip >> 16) & 0xff,
				  (_dip >> 8) & 0xff, _dip & 0xff,
				  ntohs(info.tuple.dst_port));
			return 0;
		}
	}
```

Note: Remove the `tx_stale_drop` stats counters since the ipmac miss logging replaces them. Keep the `adp->ctx->stats.tx_stale_drop` increment for now (or we can add a new counter later).

Actually, per the design: on miss, log a warning and drop. No need for stale_drop counter — the WARNING log is sufficient. Remove the `tx_stale_drop` increment.

Also remove the debug logging around SYN MAC from session/pending (lines 158-177).

- [ ] **Step 3: Replace adapter_rx MAC store (lines 265-291)**

Replace `mac_pending_store()` call with `ipmac_update()` call. The old code stores MAC into pending; new code stores into ipmac AND still stores the 5-tuple into pending (for proxy_accept dst recovery):

```diff
 			if (info.is_syn) {
 				int ret;

-				ret = mac_pending_store(
-					&adp->ctx->mac_pending, &info.tuple,
-					info.smac, info.dmac,
-					info.has_vlan, info.vlan_tpid,
-					info.vlan_tci);
+				/* Update IP->MAC mapping for TX path */
+				ipmac_update(&adp->ctx->ipmac,
+					     info.tuple.src_ip, info.smac,
+					     info.tuple.dst_ip, info.dmac,
+					     info.has_vlan, info.vlan_tpid,
+					     info.vlan_tci);
+
+				/* Store 5-tuple in pending for proxy_accept dst recovery */
+				ret = mac_pending_store(&adp->ctx->mac_pending,
+							&info.tuple);
 				if (ret < 0) {
```

Note: there's no need for a separate VLAN mismatch check — `ipmac_update` upserts both src and dst independently. The VLAN info on each entry is what was seen when that IP's SYN was received. On TX, the lookups for src_IP and dst_IP each return their own VLAN info. If they differ (unlikely for a transparent bridge on the same segment), the last lookup (dst_IP) wins for the outgoing frame's VLAN tagging. This matches the existing behavior.

- [ ] **Step 4: Commit**

```bash
git add tools/lkl/ipacc-ng/netio.c
git commit -m "ipacc-ng: use ipmac_lookup in adapter_tx, ipmac_update in adapter_rx"
```

---

### Task 7: Update lkl_proxy.c — simplify proxy_accept and mac_pending_lookup_by_src

**Files:**
- Modify: `tools/lkl/ipacc-ng/lkl_proxy.c`

- [ ] **Step 1: Remove mac_pending_lookup_by_src forward declaration and function**

Remove the forward declaration (lines 57-62) and the function definition (lines 80-111). Replace with a slim version that only recovers dst_ip/dst_port (no MAC):

```c
static int mac_pending_lookup_by_src(struct mac_pending_table *tbl,
				     uint32_t src_ip, uint16_t src_port,
				     uint32_t *dst_ip, uint16_t *dst_port)
{
	int i;

	lkl_mutex_lock(tbl->lock);

	for (i = 0; i < MAC_PENDING_MAX; i++) {
		struct mac_pending_entry *e = &tbl->entries[i];

		if (!e->used)
			continue;
		if (e->src_ip == src_ip && e->src_port == src_port) {
			*dst_ip = e->dst_ip;
			*dst_port = e->dst_port;
			lkl_mutex_unlock(tbl->lock);
			return 0;
		}
	}

	lkl_mutex_unlock(tbl->lock);
	return -1;
}
```

- [ ] **Step 2: Update proxy_accept — remove MAC variables and session MAC writes**

In `proxy_accept()` (lines 601-760):

Remove local MAC/VLAN vars:
```diff
-	uint8_t smac[6], dmac[6];
-	int has_vlan = 0;
-	uint16_t vlan_tpid = 0, vlan_tci = 0;
```

Update `mac_pending_lookup_by_src` call:
```diff
 	ret = mac_pending_lookup_by_src(&ctx->mac_pending, orig_src_ip,
-					orig_src_port, &orig_dst_ip,
-					&orig_dst_port, smac, dmac,
-					&has_vlan, &vlan_tpid, &vlan_tci);
+					orig_src_port, &orig_dst_ip,
+					&orig_dst_port);
```

Remove session MAC/VLAN writes (lines 678-682):
```diff
-	memcpy(sess->orig_smac, smac, 6);
-	memcpy(sess->orig_dmac, dmac, 6);
-	sess->has_vlan = has_vlan;
-	sess->orig_vlan_tpid = vlan_tpid;
-	sess->orig_vlan_tci = vlan_tci;
```

- [ ] **Step 3: In lkl_proxy_shutdown, add ipmac_table_destroy**

```diff
+	ipmac_table_destroy(&ctx->ipmac);
```

- [ ] **Step 4: In lkl_proxy_init, add ipmac_table_init**

After `mac_pending_init(&ctx->mac_pending)` (line 583), add:
```c
	/* Initialize IP->MAC mapping table */
	ipmac_table_init(&ctx->ipmac);
```

And add include for `ipmac.h`:
```diff
 #include "main.h"
 #include "log.h"
 #include "session.h"
+#include "ipmac.h"
 #include "lkl_proxy.h"
```

- [ ] **Step 5: Commit**

```bash
git add tools/lkl/ipacc-ng/lkl_proxy.c
git commit -m "ipacc-ng: simplify proxy_accept, add ipmac init/destroy"
```

---

### Task 8: Update main.h — add ipmac_table to ipacc_ctx

**Files:**
- Modify: `tools/lkl/ipacc-ng/main.h`

- [ ] **Step 1: Add ipmac.h include and field**

```diff
 #include "session.h"
+#include "ipmac.h"
 #include "rate_ctl.h"
```

```diff
 	struct session_registry  sessions;
 	struct mac_pending_table mac_pending;
+	struct ipmac_table	 ipmac;
```

- [ ] **Step 2: Commit**

```bash
git add tools/lkl/ipacc-ng/main.h
git commit -m "ipacc-ng: add ipmac_table to ipacc_ctx"
```

---

### Task 9: Update stats.h — remove stale MAC stats, add ipmac stats

**Files:**
- Modify: `tools/lkl/ipacc-ng/stats.h`
- Modify: `tools/lkl/ipacc-ng/stats.c`

- [ ] **Step 1: Remove tx_stale_drop stats (optional — keep for now as ipmac miss counter)**

Keep `tx_stale_drop` counter but repurpose it: increment on ipmac miss in adapter_tx. The `mac_pending_overflow` counter is no longer meaningful (pending table only stores 5-tuples now, no MAC, so overflow just means dst recovery fails — keep the counter for that).

Actually, let's keep things simple: leave stats unchanged. The `mac_pending_overflow` counter now means "5-tuple pending store failed" and `tx_stale_drop` can be repurposed as "ipmac lookup miss in TX". No changes needed to stats.h/stats.c for this task.

- [ ] **Step 1 (revised): No changes to stats. Skip this task.**

---

### Task 10: Build and test

**Files:** none

- [ ] **Step 1: Clean build**

```bash
make ARCH=lkl mrproper
make ARCH=lkl defconfig
make ARCH=lkl -C tools/lkl -j$(nproc)
```

- [ ] **Step 2: Fix any compilation errors**

Review compiler output and fix issues. Common gotchas:
- Missing includes
- `hlist_for_each_entry` signature from `list.h`
- Type mismatches in function signatures

- [ ] **Step 3: Run existing unit tests**

```bash
cd tools/lkl && make -C tests/unit -j$(nproc)
./tests/unit/test_mac_pending
./tests/unit/test_session
./tests/unit/test_proxy
```

- [ ] **Step 4: Fix test compilation**

Tests may reference deleted fields (orig_smac, orig_dmac, etc.). Update test files to match new structures.

- [ ] **Step 5: Commit any test fixes**

```bash
git add tools/lkl/tests/
git commit -m "ipacc-ng: update tests for ipmac migration"
```

---

### Task 11: Integration test — verify basic connectivity

**Files:** none

- [ ] **Step 1: Run perf_test.py with baseline parameters**

```bash
cd tools/lkl/tests
python3 perf_test.py --bw 100 --rtt 10 --loss 0 --duration 30
```

- [ ] **Step 2: Verify no ipmac miss warnings in logs**

Check output for WARNING-level messages containing "ipmac miss".

- [ ] **Step 3: Verify throughput is comparable to baseline**
```

