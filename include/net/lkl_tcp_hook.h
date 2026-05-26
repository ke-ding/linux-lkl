/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NET_LKL_TCP_HOOK_H
#define _NET_LKL_TCP_HOOK_H

#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <linux/types.h>

/*
 * lkl_tcp_hook_fn — called for every TCP packet in __netif_receive_skb_core
 * @skb: the socket buffer (L3/L4 headers accessible)
 * @dev: the receiving net_device
 *
 * Returns: 0 to continue normal processing, non-zero if the hook
 *          modified skb->pkt_type and wants the packet treated as
 *          local delivery.
 */
typedef int (*lkl_tcp_hook_fn)(struct sk_buff *skb, struct net_device *dev);

#ifdef CONFIG_LKL_TCP_PROXY

int lkl_tcp_hook_register(struct net_device *dev, lkl_tcp_hook_fn fn);
void lkl_tcp_hook_unregister(struct net_device *dev, lkl_tcp_hook_fn fn);
void lkl_tcp_hook_evaluate(struct sk_buff *skb, struct net_device *dev);
int lkl_tcp_hook_register_by_index(int ifindex);
void lkl_tcp_hook_unregister_by_index(int ifindex);

#else

static inline int lkl_tcp_hook_register(struct net_device *dev,
					 lkl_tcp_hook_fn fn)
{
	return 0;
}

static inline void lkl_tcp_hook_unregister(struct net_device *dev,
					   lkl_tcp_hook_fn fn)
{
}

static inline void lkl_tcp_hook_evaluate(struct sk_buff *skb,
					 struct net_device *dev)
{
}

static inline int lkl_tcp_hook_register_by_index(int ifindex)
{
	return 0;
}

static inline void lkl_tcp_hook_unregister_by_index(int ifindex)
{
}

#endif /* CONFIG_LKL_TCP_PROXY */
#endif /* _NET_LKL_TCP_HOOK_H */
