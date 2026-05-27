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
