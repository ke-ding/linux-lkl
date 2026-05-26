# SCPS-TP 内核补丁方案

本文档描述 SCPS-TP 透明网关 (ipacc-ng) 所需的内核补丁方案。补丁目标为 LKL (Linux Kernel Library) 架构下的 Linux 内核源码树，分为三个独立 patch，每个 patch 包含自己的 Kconfig 选项和构建集成。

实际补丁文件位于 `tools/lkl/kernel_patches/`。

## 目录

- [Patch 1: SCPS-TP Option 20 (TCP 能力协商)](#patch-1-scps-tp-option-20)
- [Patch 2: 通配端口监听 (Wildcard Port Listen)](#patch-2-通配端口监听)
- [Patch 3: LKL TCP Hook (TCP 包拦截)](#patch-3-lkl-tcp-hook)
- [附录: 构建集成一览](#附录-构建集成一览)
- [应用顺序与依赖关系](#应用顺序与依赖关系)
- [验证方法](#验证方法)

---

## Patch 1: SCPS-TP Option 20

### 概述

在 LKL TCP 协议栈中新增 SCPS-TP Option 20 (kind=20)，用于 gw1↔gw2 WAN 链路的能力协商。全部通过 `#ifdef CONFIG_TCP_SCPS_TP` 条件编译实现，patch 5 个现有文件。

**Kconfig 选项:** `CONFIG_TCP_SCPS_TP`  
**选项定义位置:** `arch/lkl/Kconfig`

### 修改文件列表

| 文件 | 修改类型 | 说明 |
|------|---------|------|
| `arch/lkl/Kconfig` | 新增选项 | `CONFIG_TCP_SCPS_TP` |
| `include/net/tcp.h` | 插入常量 | `TCPOPT_SCPS_TP` (=20) + option length 定义 |
| `include/uapi/linux/tcp.h` | 插入常量 | `TCP_SCPS_TP_OPT` (=38), `TCP_SCPS_TP_CAPS` (=39) |
| `include/linux/tcp.h` | 增加字段 | `tcp_sock` 结构增加 `scps_tp_caps` 能力位字段; `tcp_options_received` 增加 `scps_tp_ok` 标志 |
| `net/ipv4/tcp_input.c` | 增加 case | `tcp_parse_options()` 中解析 kind=20 |
| `net/ipv4/tcp_output.c` | 增加构造 | `tcp_syn_options()` 中构造 kind=20 option;<br>`tcp_options_write()` 中写入 kind=20 字节 |
| `net/ipv4/tcp.c` | 增加分支 | `do_tcp_setsockopt()` 和 `do_tcp_getsockopt()` |
| `net/ipv4/sysctl_net_ipv4.c` | 增加条目 | `tcp_scps_tp` sysctl |
| `tools/lkl/kernel.config` | 增加行 | `CONFIG_TCP_SCPS_TP=y` |

### 详细修改

#### 1.1 `arch/lkl/Kconfig` — 新增 CONFIG_TCP_SCPS_TP

**位置:** 文件末尾追加

```kconfig
config TCP_SCPS_TP
	bool "SCPS-TP Option 20 (kind=20) support"
	default n
	help
	  Enable SCPS-TP (Space Communications Protocol Specification -
	  Transport Protocol) TCP Option 20 (kind=20) negotiation.
	  This option adds capability negotiation between WAN-side TCP
	  connections for SCPS-TP performance-enhancing proxies.

	  When enabled, TCP sockets can use setsockopt(TCP_SCPS_TP_OPT)
	  to enable/disable Option 20 on a per-socket basis, and the
	  sysctl net.ipv4.tcp_scps_tp controls the global default.

	  If unsure, say Y.
```

#### 1.2 `include/net/tcp.h` — 定义 TCPOPT_SCPS_TP 常量

**位置:** 在 `TCPOPT_FASTOPEN` (line 192) 之后插入

```c
#define TCPOPT_SCPS_TP		20	/* SCPS-TP capability negotiation    */
```

**同时定义 option 长度常量:**

```c
#define TCPOLEN_SCPS_TP		4	/* kind(1) + len(1) + caps(2)        */
```

#### 1.3 `include/uapi/linux/tcp.h` — 定义 setsockopt 常量

**位置:** 在 `#define TCP_TX_DELAY 37` (line 130) 之后插入

```c
#define TCP_SCPS_TP_OPT		38	/* Enable/disable SCPS-TP Option 20  */
#define TCP_SCPS_TP_CAPS	39	/* Set/get SCPS-TP local/negotiated caps */
```

**在 tcp_scps_tp_caps 位定义处新增能力位常量:**

```c
/*
 * SCPS-TP Capability bits for TCP Option 20.
 * Only TCP protocol features that require end-to-end (gw1↔gw2)
 * negotiation are included. Local configuration parameters
 * (socket buffer size, keepalive settings, etc.) are set via
 * setsockopt and are NOT part of the capability negotiation.
 */
#define TCP_SCPS_TP_CAP_SACK		0x0001	/* SACK permitted             */
#define TCP_SCPS_TP_CAP_WSCALE		0x0002	/* Window scaling             */
#define TCP_SCPS_TP_CAP_TSTAMP		0x0004	/* Timestamps                 */
#define TCP_SCPS_TP_CAP_BBR		0x0008	/* BBR congestion control     */
/* bits 0x0010 ~ 0x8000 reserved for future TCP protocol features */
```

#### 1.4 `include/linux/tcp.h` — 扩展 tcp_sock 和 tcp_options_received

**修改 `tcp_options_received` struct (位于同文件):**

在 `saw_unknown:1` 附近增加:

```c
/* Inside tcp_options_received, under #ifdef CONFIG_TCP_SCPS_TP */
	u8	scps_tp_ok:1,	/* SCPS-TP Option 20 seen on SYN   */
		__unused_1:7;
	u16	scps_tp_caps;	/* Negotiated capability bits       */
```

同时需要在 `tcp_clear_options()` 中增加清零:

```c
#if IS_ENABLED(CONFIG_TCP_SCPS_TP)
	rx_opt->scps_tp_ok = 0;
	rx_opt->scps_tp_caps = 0;
#endif
```

**修改 `tcp_sock` struct (line 177):**

在 `syn_fastopen_ch` 行附近 (line 279 后) 增加:

```c
#ifdef CONFIG_TCP_SCPS_TP
	u8	syn_scps_tp:1,	/* SYN includes SCPS-TP Option 20   */
		scps_tp_enabled:1;  /* SCPS-TP opt enabled per socket  */
	u16	scps_tp_caps;	/* Local SCPS-TP capability bits    */
	u16	scps_tp_peer_caps; /* Peer's SCPS-TP capability bits  */
#endif
```

#### 1.5 `net/ipv4/tcp_input.c` — 解析 SCPS-TP Option 20

**位置:** `tcp_parse_options()` 函数 (line 4059)，在 `#ifdef CONFIG_TCP_MD5SIG` block (line ~4147) 之后插入

```c
#ifdef CONFIG_TCP_SCPS_TP
			case TCPOPT_SCPS_TP:
				if (opsize == TCPOLEN_SCPS_TP && th->syn &&
				    !estab &&
				    READ_ONCE(net->ipv4.sysctl_tcp_scps_tp)) {
					opt_rx->scps_tp_ok = 1;
					opt_rx->scps_tp_caps =
						get_unaligned_be16(ptr);
				}
				break;
#endif
```

	> **安全性:** `get_unaligned_be16(ptr)` 的边界由外层 TCP option 解析循环保证——循环头 `while (length > 0)` 和 `case` 前的 `opsize < 2` 检查确保 `ptr` 至少有 2 字节可读。`opsize == TCPOLEN_SCPS_TP` (=4) 提供进一步确认。

	**对端能力存储与交集计算** (`net/ipv4/tcp_input.c`):

	在 `tcp_rcv_synsent_state_process()` 中（客户端收到 SYN-ACK 时），增加对端能力捕获和降级处理：

	```c
	#ifdef CONFIG_TCP_SCPS_TP
		if (tp->rx_opt.scps_tp_ok) {
			/* Server echoed SCPS-TP: compute negotiated caps */
			tp->scps_tp_peer_caps = tp->rx_opt.scps_tp_caps;
			tp->scps_tp_caps &= tp->scps_tp_peer_caps;
		} else if (tp->syn_scps_tp) {
			/* Server did not echo SCPS-TP, disable on this
			 * socket. Unlike SMC, SCPS-TP is optional acceleration
			 * so the connection continues without it.
			 */
			tp->scps_tp_enabled = 0;
			tp->scps_tp_caps = 0;
		}
	#endif
	```

	服务端侧的能力协商通过 request_sock 机制完成：`tcp_openreq_init()` 将收到的 SCPS-TP 信息存入 `tcp_request_sock`，`tcp_create_openreq_child()` 在创建子 socket 时恢复这些信息并计算交集。

	```c
	/* In tcp_openreq_init(): */
	#ifdef CONFIG_TCP_SCPS_TP
		tcp_rsk(req)->scps_tp_ok = rx_opt->scps_tp_ok;
		tcp_rsk(req)->scps_tp_caps = rx_opt->scps_tp_caps;
	#endif

	/* In tcp_create_openreq_child(): */
	#ifdef CONFIG_TCP_SCPS_TP
		newtp->rx_opt.scps_tp_ok = treq->scps_tp_ok;
		newtp->rx_opt.scps_tp_caps = treq->scps_tp_caps;
		newtp->scps_tp_enabled = oldtp->scps_tp_enabled;
		newtp->scps_tp_caps = oldtp->scps_tp_caps;
		newtp->scps_tp_peer_caps = treq->scps_tp_caps;
		newtp->scps_tp_caps &= newtp->scps_tp_peer_caps;
	#endif
	```

	> **语义:** `scps_tp_caps` 始终表示本端宣告的能力集合，收到对端能力后 `&= peer_caps` 得到实际生效的交集。`scps_tp_peer_caps` 保存对端的原始能力值，供 userspace 通过 `getsockopt(TCP_SCPS_TP_CAPS)` 查询。ipacc-ng 根据交集决定是否启用特定优化特性。所有 caps 字段使用 `u16`（主机字节序），仅在构造/解析网络包时进行字节序转换。

#### 1.6 `net/ipv4/tcp_output.c` — 构造 SCPS-TP Option 20

**位置 A:** `tcp_syn_options()` 函数 (line 768)，在 MPTCP block (line ~841) 之后、bpf call (line 843) 之前插入

```c
#ifdef CONFIG_TCP_SCPS_TP
	if (tp->scps_tp_enabled &&
	    READ_ONCE(sock_net(sk)->ipv4.sysctl_tcp_scps_tp)) {
		if (remaining >= TCPOLEN_SCPS_TP) {
			opts->options |= OPTION_SCPS_TP;
			remaining -= TCPOLEN_SCPS_TP;
			tp->syn_scps_tp = 1;
		}
	}
#endif
```

**OPTION 标志定义:** 在文件顶部 option 标志区 (line ~424) 增加

```c
#define OPTION_SCPS_TP		BIT(11)  /* SCPS-TP Option 20, uses free bit 11 */
```

**位置 B:** `tcp_options_write()` (line ~616)，增加 option 字节写入逻辑

```c
#ifdef CONFIG_TCP_SCPS_TP
	if (unlikely(OPTION_SCPS_TP & options)) {
		*ptr++ = htonl((TCPOPT_SCPS_TP << 24) |
			       (TCPOLEN_SCPS_TP << 16) |
			       opts->scps_tp_caps);
	}
#endif
```

> **注意:** `tcp_options_write()` 中 options 按长度降序写入。`TCPOLEN_SCPS_TP` (=4) 与独立的 `SACK_PERM` option (=4, NOPx2 + SACK_PERM + LEN) 同属 4 字节对齐组。插入位置应在 WSCALE 写入（line ~665）之后、SACK blocks 写入（line ~667）之前：4 字节 option 位于 3 字节 option (WSCALE+NOP) 之前，符合按长度降序的惯例。参考 patch 上下文：
```c
	if (unlikely(OPTION_WSCALE & options)) {
		*ptr++ = htonl((TCPOPT_NOP << 24) | ...);
	}

#ifdef CONFIG_TCP_SCPS_TP
	if (unlikely(OPTION_SCPS_TP & options)) {
		*ptr++ = htonl(...);  /* TCPOLEN_SCPS_TP = 4 */
	}
#endif

	if (unlikely(opts->num_sack_blocks)) {
		...
	}
```

#### 1.7 `net/ipv4/tcp.c` — setsockopt / getsockopt 处理

**位置:** `do_tcp_setsockopt()` (line 3381)，在现有 `case` 分支末尾 (如 `TCP_FASTOPEN_NO_COOKIE` 之后) 插入

```c
#ifdef CONFIG_TCP_SCPS_TP
	case TCP_SCPS_TP_OPT:
		if (optlen < 1)
			return -EINVAL;
		if (val)
			tp->scps_tp_enabled = 1;
		else
			tp->scps_tp_enabled = 0;
		return 0;
#endif
```

**`do_tcp_getsockopt()` 中增加:**

```c
#ifdef CONFIG_TCP_SCPS_TP
	case TCP_SCPS_TP_CAPS:
		val = tp->scps_tp_peer_caps;
		break;
#endif
```

#### 1.8 `net/ipv4/sysctl_net_ipv4.c` — sysctl 条目

**位置:** 在 `tcp_sysctl_table[]` 数组末尾（`{ }` 终止条目之前）插入

```c
#ifdef CONFIG_TCP_SCPS_TP
	{
		.procname	= "tcp_scps_tp",
		.data		= &init_net.ipv4.sysctl_tcp_scps_tp,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
#endif
```

**对应的 `netns_ipv4` struct 中增加字段** (`include/net/netns/ipv4.h`):

```c
#ifdef CONFIG_TCP_SCPS_TP
	int sysctl_tcp_scps_tp;
#endif
```

**初始化** — 在 `net/ipv4/tcp_ipv4.c` 的 `__net_init tcp_sk_init()` 中，与其他 sysctl 默认值初始化（如 `sysctl_tcp_sack = 1`）放在一起：

```c
#ifdef CONFIG_TCP_SCPS_TP
	net->ipv4.sysctl_tcp_scps_tp = 1;
#endif
```

#### 1.9 `tools/lkl/kernel.config` — 启用配置

```
CONFIG_TCP_SCPS_TP=y
```

### 协商流程

```
SYN (gw1→gw2):                    SYN-ACK (gw2→gw1):
  TCP Option 20:                    TCP Option 20:
    Kind=20, Len=4, Caps=0x001F       Kind=20, Len=4, Caps=0x001F
                                       (或取能力交集)

gw1 setsockopt(TCP_SCPS_TP_OPT, 1)  → tp->scps_tp_enabled = 1
gw2 默认启用 (sysctl_tcp_scps_tp=1)

能力取交集后: peer_caps = local_caps & rx_caps
```

**降级处理:** 任一端 Option 20 未出现在 SYN/SYN-ACK 中，则 `scps_tp_ok=0`，连接回退为标准 TCP。BBR/SACK 等优化仍独立生效。

---

## Patch 2: 通配端口监听

### 概述

修改 LKL 内核的 `__inet_lookup_listener()`，使监听 socket 在绑定 `INADDR_ANY:0` 端口 + `IP_TRANSPARENT` 时能接收任意目的端口的 TCP SYN 连接。这是透明代理全端口拦截的基础——代理监听 socket 不需要预先知道目标端口。

**Kconfig 选项:** `CONFIG_IP_TRANSPARENT_PROXY`  
**选项定义位置:** `arch/lkl/Kconfig`

### 修改文件列表

| 文件 | 修改类型 | 说明 |
|------|---------|------|
| `arch/lkl/Kconfig` | 新增选项 | `CONFIG_IP_TRANSPARENT_PROXY` |
| `net/ipv4/inet_hashtables.c` | 修改查找逻辑 | `__inet_lookup_listener()` 增加通配端口回退查找 |
| `tools/lkl/kernel.config` | 增加行 | `CONFIG_IP_TRANSPARENT_PROXY=y` |

### 详细修改

#### 2.1 `arch/lkl/Kconfig` — 新增 CONFIG_IP_TRANSPARENT_PROXY

```kconfig
config IP_TRANSPARENT_PROXY
	bool "Wildcard port transparent proxy listen support"
	default y
	help
	  Enable wildcard port (port 0) transparent proxy listening.
	  When enabled, listening sockets bound to INADDR_ANY:0 with
	  IP_TRANSPARENT option can accept TCP connections destined to
	  any port. This is needed for full-port transparent TCP
	  proxying where the proxy does not know the destination port
	  in advance.

	  If unsure, say Y.
```

#### 2.2 `net/ipv4/inet_hashtables.c` — 通配端口查找

**位置:** `__inet_lookup_listener()` (line 432)，在最终 `done:` 标签之前插入。当前函数首先精确匹配 (daddr, hnum)，未命中时回退 `INADDR_ANY + hnum`。我们在此之后增加第三个级别的回退查找：`INADDR_ANY:0 + IP_TRANSPARENT`。

**插入位置:** 在 line ~471 (`return result;`) 之前

```c
#ifdef CONFIG_IP_TRANSPARENT_PROXY
	/* Wildcard port transparent proxy lookup: match INADDR_ANY:0
	 * listeners with IP_TRANSPARENT flag. This allows a single
	 * listening socket to accept connections for any destination
	 * port without port rewriting.
	 */
	if (!result && hnum) {
		struct inet_listen_hashbucket *ilb_wild;
		struct sock *sk_wild;
		struct inet_sock *inet_wild;

		hash2 = ipv4_portaddr_hash(net, 0, 0);  /* INADDR_ANY = 0, htonl(0) = 0 */
		ilb_wild = inet_lhash2_bucket(hashinfo, hash2);

		spin_lock(&ilb_wild->lock);
		sk_for_each(sk_wild, &ilb_wild->head) {
			inet_wild = inet_sk(sk_wild);
			if (inet_wild->inet_num == 0 &&
			    inet_wild->inet_rcv_saddr == htonl(INADDR_ANY) &&
			    inet_wild->transparent &&
			    (!sk_wild->sk_bound_dev_if ||
			     sk_wild->sk_bound_dev_if == dif)) {
				result = sk_wild;
				sock_hold(result);
				spin_unlock(&ilb_wild->lock);
				goto done;
			}
		}
		spin_unlock(&ilb_wild->lock);
	}
#endif
```

**设计要点:**
- 仅在精确匹配 (daddr+port) 和 `INADDR_ANY + hnum` 匹配均失败后才触发通配端口查找
- 查找命中后 `sock_hold()` 增加引用计数保证 socket 生命周期
- `SO_BINDTODEVICE` 约束生效（通过 `sk_bound_dev_if` 检查）
- `IP_TRANSPARENT` 必须设置（`inet_wild->transparent`）
- port=0 匹配 (`inet_wild->inet_num == 0`)
- 条件 `hnum != 0` 防止 port=0 包触发额外查找

#### 2.3 `tools/lkl/kernel.config`

```
CONFIG_IP_TRANSPARENT_PROXY=y
```

---

## Patch 3: LKL TCP Hook

### 概述

在 LKL netdev RX 路径上拦截所有 TCP 包（不论 SYN 或数据包），将其 `skb->pkt_type` 设置为 `PACKET_HOST`，使 LKL TCP 协议栈将其视为本地投递而非转发。每网关需要两个 hook 实例（LAN 和 WAN netdev 各一），hook 注册通过 `tcp_hook_register(netdev, hook_fn)` 接口完成。

**Kconfig 选项:** `CONFIG_LKL_TCP_PROXY`  
**选项定义位置:** `arch/lkl/Kconfig`

### 修改文件列表

| 文件 | 修改类型 | 说明 |
|------|---------|------|
| `arch/lkl/Kconfig` | 新增选项 | `CONFIG_LKL_TCP_PROXY` |
| `include/net/lkl_tcp_hook.h` | 新增文件 | hook 接口声明 |
| `arch/lkl/kernel/tcp_proxy_hook.c` | 新增文件 | hook 实现（注册/注销/遍历调用） |
| `net/core/dev.c` | 插入调用 | `__netif_receive_skb_core()` 中插入 `lkl_tcp_hook_evaluate()` |
| `arch/lkl/kernel/Makefile` | 修改 | 编译 `tcp_proxy_hook.o` |
| `tools/lkl/kernel.config` | 增加行 | `CONFIG_LKL_TCP_PROXY=y` |

### 详细修改

#### 3.1 `arch/lkl/Kconfig` — 新增 CONFIG_LKL_TCP_PROXY

```kconfig
config LKL_TCP_PROXY
	bool "LKL TCP proxy hook support"
	default n
	help
	  Enable the LKL TCP proxy hook mechanism. When enabled, a hook
	  point in the netdev RX path (__netif_receive_skb_core) allows
	  registered hook functions to examine incoming TCP packets and
	  set pkt_type = PACKET_HOST so they are delivered to local
	  proxy listening sockets instead of being forwarded.

	  This is required by the SCPS-TP transparent TCP proxy (ipacc-ng).

	  If unsure, say Y.
```

#### 3.2 `include/net/lkl_tcp_hook.h` — 新增头文件

```c
/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NET_LKL_TCP_HOOK_H
#define _NET_LKL_TCP_HOOK_H

#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <linux/types.h>

#ifdef CONFIG_LKL_TCP_PROXY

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

int lkl_tcp_hook_register(struct net_device *dev, lkl_tcp_hook_fn fn);
void lkl_tcp_hook_unregister(struct net_device *dev, lkl_tcp_hook_fn fn);
void lkl_tcp_hook_evaluate(struct sk_buff *skb, struct net_device *dev);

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

#endif /* CONFIG_LKL_TCP_PROXY */
#endif /* _NET_LKL_TCP_HOOK_H */
```

#### 3.3 `arch/lkl/kernel/tcp_proxy_hook.c` — 新增实现文件

```c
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
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <net/lkl_tcp_hook.h>

#define LKL_TCP_HOOK_MAX_PER_DEV	4

struct lkl_tcp_hook_entry {
	struct list_head	list;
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
	int i;
	unsigned long flags;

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
```

**设计要点:**
- 仅匹配 IPv4 + TCP 协议（ETH_P_IP + IPPROTO_TCP），其他协议零开销直接返回
- 使用 spinlock 保护 hook 列表和 entries 数组
- 每 netdev 最多 4 个 hook（当前需 1 个：LAN 或 WAN）
- hook fn 仅在 TCP 包上被调用，返回后检查 `pkt_type` 变迁
- 线程安全：全部 hook 操作（register/unregister/evaluate）受同一 `spinlock_t` 保护。register/unregister 中使用 `spin_lock_irqsave`（冷路径）；evaluate 中使用 `spin_lock`（softirq 上下文已禁中断，无需 irqsave）

> **注意:** register/unregister 在 init/shutdown 路径调用（冷路径），evaluate 在 softirq 上下文中通过 `spin_lock`（无需 irqsave）保护。每 netdev 最多 4 个 hook 函数（每个仅设置 `skb->pkt_type = PACKET_HOST`），持有锁的时间极短，对 hot path 性能无实际影响。

#### 3.4 `net/core/dev.c` — 在 `__netif_receive_skb_core()` 插入调用点

**位置:** 大约 line 5499（`type = skb->protocol;` 之前），在 VLAN 处理完成之后、协议分发之前插入

```c
#ifdef CONFIG_LKL_TCP_PROXY
	/*
	 * LKL TCP proxy hook: intercept TCP packets on LKL netdevs
	 * and set pkt_type = PACKET_HOST for local delivery.
	 */
	lkl_tcp_hook_evaluate(skb, skb->dev);
#endif
```

**插入上下文:**

```c
		__vlan_hwaccel_clear_tag(skb);
	}  /* end of VLAN tag handling block */

#ifdef CONFIG_LKL_TCP_PROXY
	lkl_tcp_hook_evaluate(skb, skb->dev);
#endif

	type = skb->protocol;

	/* deliver only exact match when indicated */
	if (likely(!deliver_exact)) {
```

**Hook 函数实现 (由 ipacc-ng userspace tcp_hook.c 提供):**

```c
/* The actual hook function — simple pkt_type modification,
 * can be done either in-kernel or via userspace LKL API */
static int ipacc_tcp_hook(struct sk_buff *skb, struct net_device *dev)
{
	skb->pkt_type = PACKET_HOST;
	return 1;  /* modified */
}
```

#### 3.5 `arch/lkl/kernel/Makefile` — 编译

```makefile
# 在现有 obj-y 行追加（或在文件末尾添加）
obj-$(CONFIG_LKL_TCP_PROXY) += tcp_proxy_hook.o
```

#### 3.6 `tools/lkl/kernel.config`

```
CONFIG_LKL_TCP_PROXY=y
```

### 工作原理

```
host1 TCP SYN → LAN NIC
     │
     ▼
LAN poll thread: netio_rx() → classify: TCP SYN
     │
     ▼
lkl_netdev_fd_rx() → netif_rx() → __netif_receive_skb_core()
     │
     ▼
lkl_tcp_hook_evaluate(skb, dev)
     ├─ 检查: ETH_P_IP && IPPROTO_TCP? → yes
     ├─ 遍历 dev 的 hook list
     └─ hook_fn(skb, dev): skb->pkt_type = PACKET_HOST
     │
     ▼
tcp_v4_rcv() → pkt_type == PACKET_HOST → 本地投递
     │
     ▼
__inet_lookup() → 命中通配端口 listen socket → tcp_v4_do_rcv()
     │
     ▼
accept() → 新 session 创建
```

**关键:** 此 hook 不修改帧数据（MAC/IP/Port 全部保持原样），仅修改内核元数据 `pkt_type`。TCP option 和 payload 完全不受影响。

---

## 附录: 构建集成一览

### `arch/lkl/Kconfig` 汇总

以下三个选项在 `arch/lkl/Kconfig` 中追加（建议放在 `LKL_HOST_MEMMOVE` 之后）:

```
config TCP_SCPS_TP
	bool "SCPS-TP Option 20 support"
	default y
	help
	  Enable SCPS-TP TCP Option 20 (kind=20) for capability
	  negotiation between performance-enhancing proxies.

config IP_TRANSPARENT_PROXY
	bool "Wildcard port transparent proxy listen"
	default y
	help
	  Enable INADDR_ANY:0 wildcard port + IP_TRANSPARENT
	  listening. Required for full-port TCP interception.

config LKL_TCP_PROXY
	bool "LKL TCP proxy hook support"
	default y
	help
	  Enable the LKL netdev RX path hook that intercepts TCP
	  packets and delivers them to local proxy sockets.
```

### `arch/lkl/kernel/Makefile` 修改

```
obj-$(CONFIG_LKL_TCP_PROXY) += tcp_proxy_hook.o
```

### `tools/lkl/kernel.config` 汇总

```
CONFIG_TCP_CONG_BBR=y
CONFIG_TCP_SCPS_TP=y
CONFIG_IP_TRANSPARENT_PROXY=y
CONFIG_LKL_TCP_PROXY=y
CONFIG_LKL_FD_NETDEV=y
```

### `include/net/netns/ipv4.h` 修改

在 `struct netns_ipv4` 末尾增加:

```c
#ifdef CONFIG_TCP_SCPS_TP
	int sysctl_tcp_scps_tp;
#endif
```

### `net/ipv4/tcp_ipv4.c` 初始化

在 `tcp_sk_init()` 或对应的 per-net 初始化中:

```c
#ifdef CONFIG_TCP_SCPS_TP
	net->ipv4.sysctl_tcp_scps_tp = 1;
#endif
```

---

## 应用顺序与依赖关系

```
Patch 1: SCPS-TP Option 20    (无依赖, 可最先应用)
     │
Patch 2: 通配端口监听          (独立, 可与 Patch1 并行)
     │
Patch 3: LKL TCP Hook          (独立, 可与 Patch1/2 并行)
```

三个 patch 彼此独立，不共享代码路径。

**Kconfig 默认值说明：** `CONFIG_TCP_SCPS_TP` 和 `CONFIG_LKL_TCP_PROXY` 设为 `default n`（新增实验性功能，按内核社区惯例不默认启用；ipacc-ng 使用者通过 `tools/lkl/kernel.config` 显式设为 `=y`）。`CONFIG_IP_TRANSPARENT_PROXY` 保持 `default y`（仅影响 listener lookup，无 hot path 开销）。
- **Patch 1** 修改 TCP option 协商层（WAN socket 的 setsockopt → SYN option → 解析确认）
- **Patch 2** 修改 TCP 监听查找层（SYN 到达 → listen socket 匹配 → accept）
- **Patch 3** 修改 L2 收包路径（网卡 RX → pkt_type 拦截 → 本地投递）

三者共同作用时实现完整的三段 TCP 透明代理，但各自独立适用。

**应用建议:**
1. 先应用 Patch 3 (LKL TCP Hook)——这是最基础的拦截机制，没有它 TCP 包不会到达代理
2. 再应用 Patch 2 (通配端口监听)——使拦截后的包能被代理 listen socket 接收
3. 最后应用 Patch 1 (SCPS-TP Option 20)——增强 WAN 侧 TCP 的能力协商

---

## 验证方法

### Patch 1 验证 (SCPS-TP Option 20)

```bash
# 编译后检查
grep TCPOPT_SCPS_TP include/net/tcp.h
grep TCP_SCPS_TP_OPT include/uapi/linux/tcp.h
grep CONFIG_TCP_SCPS_TP .config

# 运行时验证（LKL 启动后）
sysctl net.ipv4.tcp_scps_tp        # 应输出 1

# 抓包验证 (ipacc-ng test mode)
tcpdump -i any 'tcp[13] & 0xff = 20'  # 捕获含 Option 20 的包
```

### Patch 2 验证 (通配端口监听)

```bash
# 编译后检查
grep CONFIG_IP_TRANSPARENT_PROXY .config

# 运行时验证: ipacc-ng 应能 accept 任意目标端口的连接
# 通过 E2E test_integration.py 验证 TCP 透明代理功能
```

### Patch 3 验证 (LKL TCP Hook)

```bash
# 编译后检查
grep CONFIG_LKL_TCP_PROXY .config
grep lkl_tcp_hook arch/lkl/kernel/tcp_proxy_hook.c
objdump -t arch/lkl/kernel/tcp_proxy_hook.o | grep lkl_tcp_hook

# 运行时验证: ipacc-ng --test-mode 启动应输出
# "tcp_hook registered on lan_dev" / "tcp_hook registered on wan_dev"
```

### 集成验证 (E2E)

```bash
cd tools/lkl/tests
./run_tests.sh --smoke      # 冒烟 (3 min)
./run_tests.sh --e2e        # E2E 全量 (10 min)
```

关键通过的测试:
- `test_integration.py`: 单流双向传输、高时延吞吐、多流并发
- `test_proxy.py`: 三段 TCP 代理模型验证
- `test_scps.py`: SCPS-TP Option 20 协商验证
- `test_forward.py`: L2 转发验证（非 TCP 不受 hook 影响）
