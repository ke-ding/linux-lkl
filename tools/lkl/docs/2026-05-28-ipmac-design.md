# IP-to-MAC Mapping Table Design

## Problem

Current MAC address flow is overly complex and inefficient:

```
RX SYN → mac_pending_store(5-tuple, smac, dmac)
       → proxy_accept → mac_pending_lookup_by_src → session.orig_smac/dmac
TX     → session_lookup_and_fill_mac(5-tuple, hash lookup, forward+reverse)
       → mac_pending_lookup_tx(fallback, linear scan)
       → swap MACs → fill eth header
```

Key issues:
- MACs flow through 3 stages (pending → session → TX lookup) with redundant storage
- TX path does a full 5-tuple session hash lookup (including forward/reverse matching)
  just to retrieve two MAC addresses
- Session holds MACs but proxy logic cannot directly fill link-layer headers; must
  go through netdev TX callback which re-looks-up the session
- MAC swap logic adds cognitive complexity at every stage

## Solution

A global IP-to-MAC mapping table (analogous to Linux kernel ARP/neighbour cache)
shared directly between RX and TX paths:

- **RX**: On every TCP SYN, update table with `sip→smac` and `dip→dmac`
- **TX**: Look up `src_ip` and `dst_ip` in the table to get both MAC addresses
  for link-layer header

No aging. Entries persist indefinitely; duplicate SYN with same IP overwrites
the MAC in-place.

## Data Structures

```c
#define IPMAC_CACHE_SIZE   8
#define IPMAC_HASH_BUCKETS 256

/* Entry: lives in hash bucket chains */
struct ipmac_entry {
    struct hlist_node hnode;
    uint32_t          ip;           /* network byte order */
    uint8_t           mac[6];
    int               has_vlan;
    uint16_t          vlan_tpid;
    uint16_t          vlan_tci;
};

/* 8-slot CLOCK cache: stores pointers into hash table */
struct ipmac_cache {
    struct ipmac_entry *e[IPMAC_CACHE_SIZE];
    uint8_t             ref[IPMAC_CACHE_SIZE];
    int                 clock_hand;
};

/* Top-level table (stored in ipacc_ctx) */
struct ipmac_table {
    struct hlist_head buckets[IPMAC_HASH_BUCKETS];
    struct ipmac_cache cache;
    struct lkl_mutex  *lock;    /* serializes insert/update */
    int               count;
};
```

### Cache stores pointers, not copies

Each cache slot holds a pointer to an `ipmac_entry` in the hash table.
Benefits:
- **Cache fill**: single pointer store (no memcpy of MAC/VLAN fields)
- **In-place MAC update**: when an existing entry's MAC is overwritten by a
  new SYN for the same IP, all cache slots pointing to it see the new MAC
  automatically — no cache invalidation needed

### CLOCK replacement algorithm

```
Hit:
  for i in 0..7:
    if cache.e[i] && cache.e[i]->ip == target_ip:
      cache.ref[i] = 1
      return cache.e[i]

Miss:
  while cache.ref[clock_hand]:
    cache.ref[clock_hand] = 0
    clock_hand = (clock_hand + 1) % 8
  // evict and replace at clock_hand
  cache.e[clock_hand] = hash_lookup_result
  cache.ref[clock_hand] = 1
  clock_hand = (clock_hand + 1) % 8
```

Superior to current 3-entry LRU:
- Hit path writes only 1 bit (`ref=1`), no per-entry age counter updates
- No global traversal on cache hit
- Miss path averages ~4 slot checks under typical traffic locality

### Hash function

```
bucket = (ip * 0x9e370001UL) >> 24   // multiplicative hash, top 8 bits
```

32-bit IP multiplied by a large prime; the high 8 bits index 256 buckets.
Single multiply + shift, no function call.

## Operations

### ipmac_update (RX path, SYN only)

```
ipmac_update(tbl, src_ip, smac, dst_ip, dmac, vlan...):
  lock
  ipmac_upsert(src_ip, smac, vlan...)
  ipmac_upsert(dst_ip, dmac, vlan...)
  unlock

ipmac_upsert(ip, mac, vlan...):
  bucket = hash(ip)
  for each entry in buckets[bucket]:
    if entry->ip == ip:
      update entry->mac, entry->has_vlan, entry->vlan_tpid, entry->vlan_tci
      return
  // not found: alloc + insert at head
  new_entry = alloc()
  fill new_entry
  hlist_add_head(&new_entry->hnode, &buckets[bucket])
  count++
```

Both upserts run under the same lock to guarantee src/dst mappings are
visible atomically (no window where only one direction exists).

### ipmac_lookup (TX path, every egress packet)

```
ipmac_lookup(tbl, ip, *mac, *has_vlan, *vlan_tpid, *vlan_tci):
  // 1. CLOCK cache scan (8 int compares, lock-free)
  for i in 0..7:
    if cache.e[i] && cache.e[i]->ip == ip:
      cache.ref[i] = 1
      copy mac/vlan from cache.e[i] to caller
      return 1

  // 2. Cache miss: walk hash bucket (lock-free)
  bucket = hash(ip)
  hlist_for_each_entry(e, &buckets[bucket], hnode):
    if e->ip == ip:
      // 3. Fill cache via CLOCK
      while cache.ref[clock_hand]:
        cache.ref[clock_hand] = 0
        clock_hand = (clock_hand + 1) % 8
      cache.e[clock_hand] = e
      cache.ref[clock_hand] = 1
      clock_hand = (clock_hand + 1) % 8
      copy mac/vlan from e to caller
      return 1

  return 0  // not found
```

### Lock-free read path justification

Entries are **never deleted**. The TX read path can safely traverse hash chains
without any lock:

- **New entry insertion**: `hlist_add_head` is a single pointer store. TX sees
  either the fully-initialized entry or not at all (miss → log + drop).
- **In-place MAC update** (same-IP re-SYN): 6-byte MAC written under mutex.
  In the worst case TX reads a torn MAC — single packet corrupted, switch drops
  it, TCP retransmits. Acceptable trade-off for lock-free fast path.

A `compiler_barrier()` between cache scan and hash walk prevents the compiler
from reordering reads.

## TX Path Changes (adapter_tx)

```c
/* OLD: session_lookup_and_fill_mac() + fallback mac_pending_lookup_tx() */
/* NEW: two ipmac_lookup() calls */

if (!ipmac_lookup(&ctx->ipmac, info.tuple.src_ip,
                  smac, &has_vlan, &vlan_tpid, &vlan_tci)) {
    log_warn("ipmac miss src_ip=...");
    return 0; /* drop */
}
if (!ipmac_lookup(&ctx->ipmac, info.tuple.dst_ip,
                  dmac, &has_vlan, &vlan_tpid, &vlan_tci)) {
    log_warn("ipmac miss dst_ip=...");
    return 0; /* drop */
}
/* Fill Ethernet header with smac/dmac as before */
```

## RX Path Changes (adapter_rx)

On TCP SYN: call `ipmac_update()` instead of (or in addition to reduced)
`mac_pending_store()`.

## slim_pending: Reduced Pending Table

`proxy_accept()` still needs to recover `(dst_ip, dst_port)` because the TCP
hook rewrites them to `LKL_INADDR_ANY:0`. A slim pending table retains only
the 5-tuple, dropping MAC/VLAN fields (now handled by ipmac):

```c
struct mac_pending_entry {
    uint32_t  src_ip, dst_ip;
    uint16_t  src_port, dst_port;
    int       used;
    uint64_t  timestamp;    /* 5s TTL unchanged */
};
```

## Code to Delete

| What | Why |
|------|-----|
| `mac_pending_entry.smac/dmac/has_vlan/vlan_tpid/vlan_tci` | moved to ipmac |
| `mac_pending_lookup_tx()` | replaced by `ipmac_lookup()` |
| `mac_pending_lookup_by_src()` MAC return values | no longer needed for MAC |
| `session_lookup_and_fill_mac()` | replaced by `ipmac_lookup()` |
| `ipacc_session.orig_smac/dmac/has_vlan/orig_vlan_tpid/orig_vlan_tci` | session no longer holds MAC |
| `sess_hash_table.cache` (3-entry LRU) | replaced by global 8-entry CLOCK cache |

## File Changes

| File | Change |
|------|--------|
| `tools/lkl/ipacc-ng/ipmac.h` (new) | `ipmac_table`, `ipmac_entry`, `ipmac_cache` structs + API |
| `tools/lkl/ipacc-ng/ipmac.c` (new) | `ipmac_table_init`, `ipmac_update`, `ipmac_lookup`, `ipmac_table_destroy` |
| `tools/lkl/ipacc-ng/session.h` | remove MAC fields from `ipacc_session` and `mac_pending_entry` |
| `tools/lkl/ipacc-ng/session.c` | remove `session_lookup_and_fill_mac`, trim `mac_pending_*` |
| `tools/lkl/ipacc-ng/netio.c` | `adapter_tx`: replace MAC lookup with `ipmac_lookup`; `adapter_rx`: call `ipmac_update` on SYN |
| `tools/lkl/ipacc-ng/lkl_proxy.c` | `proxy_accept`: use slim pending table; remove `mac_pending_lookup_by_src` |
| `tools/lkl/ipacc-ng/main.h` | `ipacc_ctx`: replace `mac_pending_table` with `ipmac_table` (or add alongside) |
| `tools/lkl/ipacc-ng/main.c` | init/destroy `ipmac_table` |

## Edge Cases

- **Cache miss under high connection rate**: new IPs churn through CLOCK cache
  but hash lookup is still O(1). Acceptable for SYN-rate workloads (low volume).
- **Hash chain length growth** (no aging + no deletion): 256 buckets with uniform
  hashing. Even 1000 entries averages ~4 per chain. Acceptable.
- **VLAN mismatch**: `ipmac_update` on SYN always overwrites VLAN info for both
  directions with the same values. If a later SYN on a different interface has
  different VLAN settings, the later SYN wins. This is the expected behavior
  (transparent bridge, VLAN is per-segment).
- **Same IP, different MAC**: in-place overwrite handles this cleanly. Cache
  pointers auto-invalidate (point to updated entry).
