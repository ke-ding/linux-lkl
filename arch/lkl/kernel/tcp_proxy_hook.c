/* SPDX-License-Identifier: GPL-2.0 */
/*
 * LKL TCP Proxy Hook — intercept TCP packets on LKL netdev RX path
 * and set pkt_type = PACKET_HOST for local delivery to proxy sockets.
 *
 * Each gateway uses two hook instances: one on the LAN netdev and
 * one on the WAN netdev. Both hooks simply set pkt_type = PACKET_HOST
 * on every TCP packet, causing them to be delivered to the local
 * proxy listening socket instead of being forwarded.
 */
#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <linux/tcp.h>
#include <linux/ip.h>
#include <linux/etherdevice.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/version.h>
#include <net/net_namespace.h>
#include <net/lkl_tcp_hook.h>

#define LKL_TCP_HOOK_MAX_PER_DEV	4

struct lkl_tcp_hook_entry {
	lkl_tcp_hook_fn		fn;
};

struct lkl_tcp_hook_dev {
	struct list_head		list;
	struct net_device		*dev;
	struct lkl_tcp_hook_entry	entries[LKL_TCP_HOOK_MAX_PER_DEV];
	int				count;
};

static LIST_HEAD(lkl_tcp_hook_devs);
static DEFINE_SPINLOCK(lkl_tcp_hook_lock);

static struct lkl_tcp_hook_dev *lkl_tcp_hook_find_dev(struct net_device *dev)
{
	struct lkl_tcp_hook_dev *hd;

	list_for_each_entry(hd, &lkl_tcp_hook_devs, list) {
		if (hd->dev == dev)
			return hd;
	}
	return NULL;
}

int lkl_tcp_hook_register(struct net_device *dev, lkl_tcp_hook_fn fn)
{
	struct lkl_tcp_hook_dev *hd, *new_hd = NULL;
	unsigned long flags;

	if (!dev || !fn)
		return -EINVAL;

	/* Phase 1: fast path — try without allocation */
	spin_lock_irqsave(&lkl_tcp_hook_lock, flags);
	hd = lkl_tcp_hook_find_dev(dev);
	if (hd && hd->count < LKL_TCP_HOOK_MAX_PER_DEV) {
		hd->entries[hd->count].fn = fn;
		hd->count++;
		spin_unlock_irqrestore(&lkl_tcp_hook_lock, flags);
		return 0;
	}
	if (hd && hd->count >= LKL_TCP_HOOK_MAX_PER_DEV) {
		spin_unlock_irqrestore(&lkl_tcp_hook_lock, flags);
		return -ENOSPC;
	}
	spin_unlock_irqrestore(&lkl_tcp_hook_lock, flags);

	/* Phase 2: allocate outside lock (may sleep), then retry */
	new_hd = kzalloc(sizeof(*hd), GFP_KERNEL);
	if (!new_hd)
		return -ENOMEM;
	new_hd->dev = dev;

	spin_lock_irqsave(&lkl_tcp_hook_lock, flags);
	/* Recheck: dev may have been added between phases */
	hd = lkl_tcp_hook_find_dev(dev);
	if (hd) {
		kfree(new_hd);
		if (hd->count >= LKL_TCP_HOOK_MAX_PER_DEV) {
			spin_unlock_irqrestore(&lkl_tcp_hook_lock, flags);
			return -ENOSPC;
		}
	} else {
		hd = new_hd;
		dev_hold(dev);
		list_add(&hd->list, &lkl_tcp_hook_devs);
	}
	hd->entries[hd->count].fn = fn;
	hd->count++;
	spin_unlock_irqrestore(&lkl_tcp_hook_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(lkl_tcp_hook_register);

void lkl_tcp_hook_unregister(struct net_device *dev, lkl_tcp_hook_fn fn)
{
	struct lkl_tcp_hook_dev *hd;
	int i, j;
	unsigned long flags;

	if (!dev || !fn)
		return;

	spin_lock_irqsave(&lkl_tcp_hook_lock, flags);

	hd = lkl_tcp_hook_find_dev(dev);
	if (!hd) {
		spin_unlock_irqrestore(&lkl_tcp_hook_lock, flags);
		return;
	}

	for (i = 0; i < hd->count; i++) {
		if (hd->entries[i].fn == fn) {
			for (j = i; j < hd->count - 1; j++)
				hd->entries[j] = hd->entries[j + 1];
			hd->count--;
			break;
		}
	}

	if (hd->count == 0) {
		list_del(&hd->list);
		dev_put(hd->dev);
		kfree(hd);
	}

	spin_unlock_irqrestore(&lkl_tcp_hook_lock, flags);
}
EXPORT_SYMBOL_GPL(lkl_tcp_hook_unregister);

/*
 * lkl_tcp_hook_evaluate — called from __netif_receive_skb_core
 * for every incoming packet. If the packet is TCP and this netdev
 * has registered hooks, invoke each hook. The hook sets pkt_type
 * to PACKET_HOST so the TCP stack treats it as locally destined.
 */
void lkl_tcp_hook_evaluate(struct sk_buff *skb, struct net_device *dev)
{
	struct lkl_tcp_hook_dev *hd;
	unsigned long flags;
	int i;

	if (skb->protocol != htons(ETH_P_IP))
		return;

	if (!pskb_may_pull(skb, sizeof(struct iphdr)))
		return;

	if (ip_hdr(skb)->protocol != IPPROTO_TCP)
		return;

	spin_lock_irqsave(&lkl_tcp_hook_lock, flags);

	hd = lkl_tcp_hook_find_dev(dev);
	if (!hd) {
		spin_unlock_irqrestore(&lkl_tcp_hook_lock, flags);
		return;
	}

	for (i = 0; i < hd->count; i++)
		hd->entries[i].fn(skb, dev);

	spin_unlock_irqrestore(&lkl_tcp_hook_lock, flags);
}
EXPORT_SYMBOL_GPL(lkl_tcp_hook_evaluate);

/*
 * Built-in hook function: simply sets pkt_type = PACKET_HOST so
 * the TCP stack delivers the packet locally. All TCP packets on
 * this netdev are intercepted regardless of destination address.
 */
static int builtin_tcp_hook_fn(struct sk_buff *skb, struct net_device *dev)
{
	skb->pkt_type = PACKET_HOST;
	return 1;
}

/*
 * lkl_tcp_hook_register_by_index — register the built-in TCP hook
 * on the net_device identified by @ifindex.
 *
 * Returns: 0 on success, -ENODEV if ifindex not found,
 *          -ENOSPC if hook slots exhausted, -ENOMEM on allocation failure.
 */
int lkl_tcp_hook_register_by_index(int ifindex)
{
	struct net_device *dev;
	int ret;

	dev = dev_get_by_index(&init_net, ifindex);
	if (!dev)
		return -ENODEV;

	ret = lkl_tcp_hook_register(dev, builtin_tcp_hook_fn);
	dev_put(dev);
	return ret;
}
EXPORT_SYMBOL_GPL(lkl_tcp_hook_register_by_index);

/*
 * lkl_tcp_hook_unregister_by_index — unregister the built-in TCP hook
 * from the net_device identified by @ifindex.
 */
void lkl_tcp_hook_unregister_by_index(int ifindex)
{
	struct net_device *dev;

	dev = dev_get_by_index(&init_net, ifindex);
	if (!dev)
		return;

	lkl_tcp_hook_unregister(dev, builtin_tcp_hook_fn);
	dev_put(dev);
}
EXPORT_SYMBOL_GPL(lkl_tcp_hook_unregister_by_index);
