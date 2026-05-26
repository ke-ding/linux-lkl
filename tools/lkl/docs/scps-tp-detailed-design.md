# SCPS-TP 透明网关详细设计文档 v3

## 1. 引言

### 1.1 范围

本文档是 SCPS-TP 透明 TCP 性能增强代理网关（ipacc-ng）的详细设计，涵盖所有模块的函数接口、数据结构、算法细节、状态机、构建集成方案和测试方案。本文档是概要设计文档（[scps-tp-high-level-design.md](./scps-tp-high-level-design.md)）的细化，用于指导编码实现。

### 1.2 设计输入

- [SCPS-TP 透明网关概要设计文档 v3](./scps-tp-high-level-design.md)
- [SCPS-TP 透明网关需求分析文档 v2](./scps-tp-requirements-analysis.md)
- LKL 现有代码库（`tools/lkl/lib/virtio_net.c`、`tools/lkl/include/lkl.h` 等）
- LKL 构建系统（`tools/lkl/Makefile`、`tools/lkl/Targets`、`tools/lkl/Makefile.autoconf`）

### 1.3 术语

| 术语 | 说明 |
|------|------|
| gw1 | host1 侧网关，收到 host1 发起的 LAN SYN |
| gw2 | host2 侧网关，收到 gw1 发起的 WAN SYN |
| TCP1 | host1 ↔ gw1 的 LAN 侧 TCP 连接 |
| TCP2 | gw1 ↔ gw2 的 WAN 侧 TCP 连接（SCPS-TP 优化） |
| TCP3 | gw2 ↔ host2 的 LAN 侧 TCP 连接 |
| session | 一个完整的三段代理连接实例 |
| netio | host userspace 物理网卡 I/O 层 |
| tcp_hook | LKL netdev RX 路径上的 TCP 包拦截点 |
| RED | Random Early Detection，随机早期丢包 |

---

## 2. 源文件组织与构建

### 2.1 目录结构

```
tools/lkl/
├── ipacc-ng/
│   ├── main.c                 # 入口、初始化、事件循环、信号处理
│   ├── main.h                 # 全局上下文 struct ipacc_ctx，宏定义
│   ├── netio.c                # 适配层 + 工厂函数 + LKL netdev 创建
│   ├── netio.h                # netio 接口定义
│   ├── netio_netmap.c         # netmap 物理网卡 I/O 实现
│   ├── netio_rawsock.c        # raw socket 物理网卡 I/O 实现（fallback）
│   ├── classify.c             # L2 包分类器
│   ├── classify.h
│   ├── lkl_proxy.c            # TCP 代理核心（三段模型 + IP_TRANSPARENT）
│   ├── lkl_proxy.h
│   ├── session.c              # Session 生命周期管理
│   ├── session.h
│   ├── tcp_hook.c             # L2 netdev hook 注册与管理
│   ├── tcp_hook.h
│   ├── rate_ctl.c             # WAN 出口速率控制
│   ├── rate_ctl.h
│   ├── config.c               # 配置解析（命令行 + 配置文件）
│   ├── config.h
│   ├── stats.c                # 统计收集
│   ├── stats.h
│   ├── log.c                  # 分级日志
│   └── log.h
├── include/lkl/linux/
│   └── tcp_scps_tp.h          # 新增：SCPS-TP Option 20 userspace 常量
```

### 2.2 Build 文件

`tools/lkl/ipacc-ng/Build`:
```
ipacc-ng-y := main.o netio.o classify.o lkl_proxy.o \
              session.o tcp_hook.o rate_ctl.o config.o stats.o log.o
# 根据 autoconf 选择 netio 后端
ipacc-ng-$(LKL_HOST_CONFIG_NETMAP) += netio_netmap.o
ipacc-ng-$(LKL_HOST_CONFIG_RAWSOCK) += netio_rawsock.o
```

### 2.3 Targets 修改

在 `tools/lkl/Targets` 末尾增加：
```
progs-$(LKL_HOST_CONFIG_IPACC_NG) += ipacc-ng/ipacc-ng
```

### 2.4 Makefile.autoconf 修改

在 `tools/lkl/Makefile.autoconf` 的 posix_host 段增加 netmap 检测：

```makefile
# 检测 netmap 头文件
NETMAP_HEADER := /usr/include/net/netmap_user.h
ifneq (,$(wildcard $(NETMAP_HEADER)))
LKL_HOST_CONFIG_NETMAP := y
LKL_HOST_CONFIG_IPACC_NG := y
export LKL_HOST_CONFIG_NETMAP
export LKL_HOST_CONFIG_IPACC_NG
else
LKL_HOST_CONFIG_RAWSOCK := y
LKL_HOST_CONFIG_IPACC_NG := y
export LKL_HOST_CONFIG_RAWSOCK
export LKL_HOST_CONFIG_IPACC_NG
endif
```

### 2.5 kernel.config 修改

在 `tools/lkl/kernel.config` 末尾增加：

```
CONFIG_TCP_CONG_BBR=y
CONFIG_TCP_SCPS_TP=y
CONFIG_IP_TRANSPARENT_PROXY=y
CONFIG_LKL_TCP_PROXY=y
CONFIG_LKL_FD_NETDEV=y
```

说明：
- `CONFIG_TCP_CONG_BBR` — BBR 拥塞控制（若基础配置未启用，需显式开启；若已启用则此行冗余但无害）
- `CONFIG_TCP_SCPS_TP` — 控制 SCPS-TP Option 20 的内核 patch 是否编译
- `CONFIG_IP_TRANSPARENT_PROXY` — 控制通配端口监听查找（`inet_hashtables.c` patch）是否编译
- `CONFIG_LKL_TCP_PROXY` — 控制 LKL netdev RX 路径 tcp_hook 是否编译
- `CONFIG_LKL_FD_NETDEV` — 控制基于 fd 的虚拟 netdev（用于测试模式）是否编译

---

## 3. 模块详细设计

### 3.1 全局上下文与主程序 (main.c / main.h)

#### 3.1.1 全局上下文结构

```c
/* main.h */

#define IPACC_MAX_SESSIONS_DEFAULT  4096
#define IPACC_LAN_IDX  0
#define IPACC_WAN_IDX  1
#define IPACC_NUM_NETDEV  2
#define IPACC_MAX_FRAME    1522  /* 最大以太网帧: 1518 + VLAN tag 4 字节 */

/* 信号标志 — 全部为 volatile sig_atomic_t，保证信号处理器中安全访问 */
struct ipacc_sig {
	volatile sig_atomic_t terminate;   /* SIGTERM / SIGINT */
	volatile sig_atomic_t stats;       /* SIGUSR1 */
	volatile sig_atomic_t running;     /* 主循环运行标志 */
};

struct ipacc_ctx {
	/* 配置 */
	struct ipacc_cfg      cfg;

	/* 物理 I/O */
	struct ipacc_netio   *lan_netio;   /* LAN NIC I/O 句柄 */
	struct ipacc_netio   *wan_netio;   /* WAN NIC I/O 句柄 */

	/* LKL netdev id */
	int                   lan_nd_id;   /* lkl_netdev_add() 返回值 */
	int                   wan_nd_id;

	/* LKL 状态 */
	int                   lkl_ready;   /* LKL 内核是否就绪 */

	/* 代理 */
	int                   lan_listen_fd;  /* LAN 侧监听 socket */
	int                   wan_listen_fd;  /* WAN 侧监听 socket */
	int                   epoll_fd;       /* LKL epoll fd */
	struct session_registry  sessions;
	struct mac_pending_table mac_pending;  /* 待匹配 MAC 表 */

	/* 速率控制 */
	struct rate_ctl       rate_ctl;

	/* 统计 */
	struct ipacc_stats    stats;

	/* 信号（含 running 运行标志） */
	struct ipacc_sig      sig;
};
```

全局单例：`extern struct ipacc_ctx *g_ctx;`

#### 3.1.2 函数接口

```c
/* main.c */

/* 信号处理器 */
void ipacc_sig_handler(int signo);

/* 入口 */
int  main(int argc, char **argv);

/* 初始化各子系统，失败返回负值 */
int  ipacc_init(struct ipacc_ctx *ctx);
/* 启动主循环，阻塞直到终止信号 */
void ipacc_run(struct ipacc_ctx *ctx);
/* 优雅关闭：停止 accept → 清理 session → 释放资源 → 输出统计 */
void ipacc_shutdown(struct ipacc_ctx *ctx);
```

#### 3.1.3 线程模型与主循环

**线程架构：** ipacc-ng 运行在 4 个线程中：

| 线程 | 创建者 | 职责 |
|------|-------|------|
| 主线程 (main) | 进程入口 | 初始化、信号处理、epoll 代理循环、rate_ctl drain |
| LKL 内核线程 | `lkl_start_kernel()` | 运行 LKL 内核（TCP/IP 协议栈、网络子系统） |
| LAN poll 线程 | `lkl_netdev_add()` → `virtio_net.c:poll_thread` | poll LAN netio 后端，驱动 LAN netdev 的 RX/TX |
| WAN poll 线程 | `lkl_netdev_add()` → `virtio_net.c:poll_thread` | poll WAN netio 后端，驱动 WAN netdev 的 RX/TX |

**物理 I/O 驱动方式：** LKL virtio_net 框架为每个 netdev 创建独立的 poll 线程。poll 线程调用 `nd->ops->poll()` 等待事件，当 RX 可用时调用 `ops->rx()` 获取数据，当 TX 完成时调用 `ops->tx()` 写出数据。因此物理网卡的 I/O 完全由 LKL poll 线程驱动，包分类和注入也集成在 netio 后端的 `ops->rx()` / `ops->tx()` 中完成（见 §3.2）。主线程无需（也不能）直接 poll 物理网卡或调用 `lkl_netdev_write()`。

> **设计说明：** 此 4 线程模型是对 HLD §5.1 双循环事件模型的细化。HLD 中的 host 主循环职责在此分解到 LAN/WAN poll 线程；LKL 代理循环对应此处的主线程。此调整是 LKL virtio_net 框架的客观约束所致，功能上等价于 HLD 所述模型。

**主循环职责：** 主线程仅负责代理事件循环和速率控制出队：

```
main()
  │
  ├─ 1. ipacc_cfg_parse(&ctx->cfg, argc, argv)
  │     解析命令行 + 配置文件，填充 ipacc_cfg
  │
  ├─ 2. ipacc_log_init(&ctx->cfg.log)
  │     打开日志文件或使用 stderr，设置日志级别
  │
  ├─ 3. ipacc_sig_init(&ctx->sig)
  │     注册 SIGTERM/SIGINT → ipacc_sig_handler
  │     注册 SIGUSR1 → ipacc_sig_handler
  │
  ├─ 4. ctx->lan_netio = ipacc_netio_create(ctx->cfg.net.lan_ifname, ctx->cfg.net.io_mode)
  │     ctx->wan_netio = ipacc_netio_create(ctx->cfg.net.wan_ifname, ctx->cfg.net.io_mode)
  │     根据接入方式（netmap/rawsock）创建 LAN/WAN netio 后端实例
  │     设置混杂模式，初始化 RX/TX ring
  │     注意：此时仅创建后端，尚未与 LKL netdev 绑定
  │
  ├─ 5. lkl_init(&lkl_host_ops)
  │     初始化 LKL 内核 library
  │
  ├─ 6. 构造 LKL cmdline 并启动内核:
  │     char cmdline[256];
  │     snprintf(cmdline, sizeof(cmdline),
  │              "mem=%luM tcp_slow_start_after_idle=0",
  │              ctx->cfg.lkl_memory_mb);
  │     lkl_start_kernel(cmdline);
  │     启动 LKL 内核线程。
  │     mem= 设置 LKL 内核可用内存大小。
  │     tcp_slow_start_after_idle=0 禁用空闲后慢启动复位，满足 FR-4.7。
  │
  ├─ 7. mac_pending_init(&ctx->mac_pending)
  │     初始化 MAC pending 表 (mutex + 清零 entries 数组)。
  │     必须在 netdev 创建 (poll 线程启动) 前完成，因 poll 线程的
  │     adapter_rx() 路径会在收到首帧 SYN 时调用 mac_pending_store()。
  │
  ├─ 8. ipacc_netdev_create(ctx, ctx->lan_netio, NETIO_ROLE_LAN)
  │     ipacc_netdev_create(ctx, ctx->wan_netio, NETIO_ROLE_WAN)
  │     为 LAN/WAN 分别创建适配 lkl_netdev，内部调用 lkl_netdev_add() 获取 nd_id 存入 ctx
  │     任一返回 NULL：记录 ERR 日志，跳转 cleanup 标签释放已创建资源
  │     注意：lkl_netdev_add() 内部创建 poll 线程，此时 netdev 尚未 UP，
  │     poll 线程虽已创建但 RX 路径不会产生有效事件
  │
  ├─ 9. tcp_hook_register(ctx->lan_nd_id, TCP_HOOK_LAN)
  │     tcp_hook_register(ctx->wan_nd_id, TCP_HOOK_WAN)
  │     在两侧 netdev RX 路径注册 tcp_hook
  │
  ├─ 10. lkl_proxy_init(ctx)
  │     创建 ctx->epoll_fd = lkl_epoll_create(0)
  │     创建 LAN listen socket (IP_TRANSPARENT, SO_BINDTODEVICE=lan, INADDR_ANY:0)
  │     创建 WAN listen socket (IP_TRANSPARENT, SO_BINDTODEVICE=wan, INADDR_ANY:0)
  │     加入 epoll
  │
  ├─ 11. lkl_if_up(lkl_netdev_get_ifindex(ctx->lan_nd_id))
  │      lkl_if_up(lkl_netdev_get_ifindex(ctx->wan_nd_id))
  │      netdev UP 后才开始接收数据包。此时 tcp_hook 和 listen socket 均已就绪，
  │      避免 TCP SYN 到达时无监听方导致 RST 的竞态窗口
  │
  ├─ 12. if (rate_ctl_init(&ctx->rate_ctl, &ctx->cfg.rate) < 0)
  │       记录 ERR 日志，跳转 cleanup 标签
  │      初始化 Token Bucket + RED 状态，失败通常因 lkl_mutex_alloc() 返回 NULL
  │
  ├─ 13. ctx->sig.running = 1
  │
  └─ 14. ipacc_run(ctx)
         while (ctx->sig.running) {
           /* LKL epoll 代理事件循环（处理新连接 + 数据中继 + 超时） */
           lkl_proxy_poll(ctx);
           /* WAN 速率控制队列出队（经 WAN NIC 发出积压分组） */
           rate_ctl_drain(&ctx->rate_ctl, ctx->wan_netio);
           /* 信号检测 */
           if (ctx->sig.terminate) ipacc_shutdown(ctx);
           if (ctx->sig.stats) { ipacc_stats_dump(ctx); ctx->sig.stats = 0; }
         }

```
#### 3.1.4 优雅关闭流程

`ipacc_shutdown()` 由主循环在检测到 `ctx->sig.terminate` 时调用，执行全系统清理：

```
ipacc_shutdown(ctx):
  1. ipacc_log(L_INFO, "shutting down...")
  2. lkl_proxy_shutdown(ctx)          ← 停止 accept + 清理所有 session + 关闭 epoll
  3. tcp_hook_unregister(ctx->lan_nd_id, TCP_HOOK_LAN)
     tcp_hook_unregister(ctx->wan_nd_id, TCP_HOOK_WAN)
  4. lkl_sys_halt()                   ← 停止 LKL 内核（触发 poll 线程退出 + netdev adapter_free 清理）
  5. rate_ctl_destroy(&ctx->rate_ctl) ← 释放队列中残留数据 + 销毁锁（poll 线程已退出，无并发）
  6. ipacc_netio_destroy(ctx->lan_netio)
     ipacc_netio_destroy(ctx->wan_netio)
  7. ipacc_stats_dump(ctx)            ← 输出最终统计
  8. ipacc_log(L_INFO, "shutdown complete")
```

注意：步骤 4 中 LKL netdev 由 `lkl_sys_halt()` 自动清理（调用 `adapter_free` 释放适配层内存），因此 `ipacc_netio_destroy`（步骤 6）仅释放 netio 后端自身资源，此时 poll 线程已安全退出。

#### 3.1.5 信号处理

```
ipacc_sig_handler(signo):
  switch (signo):
    case SIGTERM, SIGINT:
      g_ctx->sig.terminate = 1
      g_ctx->sig.running = 0
      break
    case SIGUSR1:
      g_ctx->sig.stats = 1
      break
```

信号处理器仅设置标志位，实际处理在主循环中执行。

#### 3.1.6 物理 I/O 数据流（在 netio 后端中完成）

物理网卡的 I/O 由 LKL poll 线程通过 netio 后端驱动。以下逻辑在 netio 后端的 `ops->rx()` 和 `ops->tx()` 中完成，不在主线程。

**LAN netio 后端 `ops->rx()` 数据流：**

```
LAN netio ops->rx() 被 LKL poll 线程调用:
  │
  ├─ 从 LAN NIC (netmap ring / AF_PACKET) 读取 L2 帧
  │
  ├─ classify_packet(frame) → pkt_info
  │
  ├─ if (pkt_info.pkt_type == PKT_TCP):
  │     /* TCP 帧：存储 MAC 到 pending session，返回给 LKL */
  │     if (pkt_info.is_syn)
  │         mac_pending_store(&ctx->mac_pending, &pkt_info.tuple, pkt_info.smac, pkt_info.dmac, pkt_info.has_vlan, pkt_info.vlan_tpid, pkt_info.vlan_tci)
  │     返回 frame 给 LKL (经 virtio RX queue → LKL TCP/IP 栈)
  │
  └─ else:
        /* 非 TCP 帧：直接 L2 转发到 WAN，不进入 LKL */
        rate_ctl_enqueue(&ctx->rate_ctl, frame, len, RATE_CTL_CLASS_NON_TCP, ctx->wan_netio)
        继续读下一帧（非 TCP 不返回给 LKL）
```

**WAN netio 后端 `ops->rx()` 数据流：**

```
WAN netio ops->rx() 被 LKL poll 线程调用:
  │
  ├─ 从 WAN NIC 读取 L2 帧
  │
  ├─ classify_packet(frame) → pkt_info
  │
  ├─ if (pkt_info.pkt_type == PKT_TCP):
  │     /* TCP 帧：存储 MAC，返回给 LKL */
  │     if (pkt_info.is_syn)
  │         mac_pending_store(&ctx->mac_pending, &pkt_info.tuple, pkt_info.smac, pkt_info.dmac, pkt_info.has_vlan, pkt_info.vlan_tpid, pkt_info.vlan_tci)
  │     返回 frame 给 LKL
  │
  └─ else:
        /* 非 TCP 帧：直接 L2 转发到 LAN（不经过速率控制） */
        ipacc_netio_tx(lan_netio, frame, len)
        继续读下一帧
```

**WAN netio 后端 `ops->tx()` 数据流：**

```
WAN netio ops->tx() 被 LKL virtio TX queue 调用:
  │
  ├─ 从 iov 获取 LKL 发出的 TCP 出向帧
  │
  ├─ 从帧中解析五元组 → session_lookup_by_tuple()
  │   │
  │   ├─ 命中: 用 session->orig_smac / orig_dmac 重写以太网帧头
  │   │
  │   └─ 未命中 (stale 分组, session 已关闭): 丢弃帧, ctx->stats.tx_stale_drop++, 返回
  │
  └─ rate_ctl_enqueue(&ctx->rate_ctl, frame, len, RATE_CTL_CLASS_TCP, ctx->wan_netio)
     (rate_ctl 内部：令牌足够 + 队列为空 → 直接发出到 WAN NIC；
      否则入队 → 由主循环 rate_ctl_drain() 出队发出)
```

**LAN netio 后端 `ops->tx()` 数据流：**

```
LAN netio ops->tx() 被 LKL virtio TX queue 调用:
  │
  ├─ 从 iov 获取 LKL 发出的 TCP 出向帧
  │
  ├─ 从帧中解析五元组 → session_lookup_by_tuple()
  │   │
  │   ├─ 命中: 用 session->orig_smac / orig_dmac 重写以太网帧头
  │   │
  │   └─ 未命中 (stale 分组, session 已关闭): 丢弃帧, ctx->stats.tx_stale_drop++, 返回
  │
  └─ ipacc_netio_tx(lan_netio, frame, len)  ← 直接发出，不经过速率控制
```

**关键：** LKL TCP 出向包从 WAN netdev 的 `ops->tx()` 流入 rate_ctl，非 TCP LAN→WAN 包从 LAN netdev 的 `ops->rx()` 流入 rate_ctl。两者在 rate_ctl 统一入口汇聚后经 WAN NIC 发出。WAN→LAN 方向的所有流量（TCP 和非 TCP）均不经过速率控制。

**注意：** WAN→LAN 方向无非TCP速率限制。若 WAN 侧收到非TCP洪泛（如UDP flood），将直接转发到 LAN 侧不设防。这一设计因速率控制目标是保护 WAN 出口带宽，LAN 侧通常为高带宽低时延网络可承受。若需要 WAN→LAN 方向防护，应在网关上游防火墙实施。

---

### 3.2 物理 I/O 模块 (netio.h / netio_netmap.c / netio_rawsock.c)

#### 3.2.1 公共接口

```c
/* netio.h */

#define IPACC_NETIO_BURST_MAX  256   /* 单次 poll 最大收包数 */
#define NETIO_ROLE_LAN   0
#define NETIO_ROLE_WAN   1

struct ipacc_netio;

/* netio ops — 统一两种接入方式的接口 */
struct ipacc_netio_ops {
	int  (*open)(struct ipacc_netio *nio, const char *ifname, int promisc);
	void (*close)(struct ipacc_netio *nio);
	int  (*rx)(struct ipacc_netio *nio, void **pkt, int *len, int max);
	int  (*tx)(struct ipacc_netio *nio, const void *pkt, int len);
	int  (*tx_batch)(struct ipacc_netio *nio, struct iovec *iov, int cnt);
	int  (*poll)(struct ipacc_netio *nio, int timeout_ms);
	void (*poll_hup)(struct ipacc_netio *nio);
	void (*free)(struct ipacc_netio *nio);
};

struct ipacc_netio {
	const char                 *ifname;
	struct ipacc_netio_ops     *ops;
	void                       *priv;       /* 后端私有数据 */
	uint8_t                     mac[6];     /* 物理网卡 MAC */
	int                         ifindex;    /* host 接口 index */
	int                         fd;         /* poll fd（由 LKL poll 线程通过 adapter_poll 使用） */
	struct lkl_mutex           *tx_lock;    /* TX 并发保护: LAN/WAN poll 线程 + 主线程
	                                           均可能通过 fast path / drain 并发调用 TX */
};

/* 工厂函数: create 中初始化 tx_lock (lkl_mutex_alloc)，destroy 中销毁 (lkl_mutex_free) */
struct ipacc_netio *ipacc_netio_create(const char *ifname, int mode);
void ipacc_netio_destroy(struct ipacc_netio *nio);

/* 便捷宏 */
static inline int ipacc_netio_rx(struct ipacc_netio *nio, void **pkt, int *len, int max)
{
	return nio->ops->rx(nio, pkt, len, max);
}
static inline int ipacc_netio_tx(struct ipacc_netio *nio, const void *pkt, int len)
{
	lkl_mutex_lock(nio->tx_lock);
	int ret = nio->ops->tx(nio, pkt, len);
	lkl_mutex_unlock(nio->tx_lock);
	return ret;
}
/* tx_lock 锁序: 当与 rc->lock 同时持有时，rc->lock 为外层锁、tx_lock 为内层锁。
   rate_ctl_drain 持有 rc->lock 期间调用 ipacc_netio_tx，后者内部获取 tx_lock；
   rate_ctl_enqueue fast path 先释放 rc->lock 再调用 ipacc_netio_tx。无逆序路径，安全。 */
```

#### 3.2.2 netmap 实现 (netio_netmap.c)

基于 `netmap_user.h` API。使用 netmap generic 模式（`NIOCREGIF` + `NR_REG_ONE_NIC`）。

```c
struct netio_netmap {
	struct nm_desc      *nmd;          /* netmap descriptor */
	struct netmap_ring  *rx_ring;      /* RX ring 指针 */
	struct netmap_ring  *tx_ring;      /* TX ring 指针 */
	uint32_t             rx_cur;       /* 当前 RX slot */
	uint32_t             tx_cur;       /* 当前 TX slot */
};

/* ops 实现 */
static int netio_netmap_open(struct ipacc_netio *nio, const char *ifname, int promisc);
static void netio_netmap_close(struct ipacc_netio *nio);
static int netio_netmap_rx(struct ipacc_netio *nio, void **pkt, int *len, int max);
static int netio_netmap_tx(struct ipacc_netio *nio, const void *pkt, int len);
static int netio_netmap_poll(struct ipacc_netio *nio, int timeout_ms);
```

关键实现要点：
- `open()`: 调用 `nm_open(ifname, NULL, 0, NULL)` 打开 netmap 描述符，从 `nmd->fd` 获取 poll fd，读取 MAC 地址
- `rx()`: 遍历 RX ring 从 `rx_cur` 开始，调用 `nm_ring_next()`，批量返回最多 `max` 个包指针
- `tx()`: 在 TX ring 当前 slot 填入包数据，更新 `tx_cur`，调用 `ioctl(nmd->fd, NIOCTXSYNC)` 通知内核。此为低级帧写入操作，上层 MAC 重写和 rate_ctl 决策在适配层完成（见 §3.1.6 和 §3.2.4）
- `poll()`: 基于 `nmd->fd` 调用 `poll()`，等待 RX 或 TX ring 状态变化

#### 3.2.3 raw socket 实现 (netio_rawsock.c)

当 netmap 不可用时回退。使用 `AF_PACKET + SOCK_RAW + PACKET_RX_RING`（TPACKET v3）或简单 `recvmsg/sendmsg`。

```c
struct netio_rawsock {
	int     fd;              /* AF_PACKET socket */
	int     ifindex;         /* 接口索引 (bind) */
	void   *rx_buf;          /* TPACKET v3 RX ring buffer，或 NULL */
	int     rx_buf_sz;
	uint8_t rx_fallback[65536];  /* recvfrom fallback 缓冲区，每实例独立 */
	/* TPACKET v3 相关字段... */
};

/* ops 实现同 netio_netmap 接口 */
```

关键实现要点：
- `open()`: 创建 `socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL))`，绑定接口，设置混杂模式，尝试设置 `PACKET_RX_RING` 启用 TPACKET v3 零拷贝
- `tx()`: 使用 `sendto()` 写 AF_PACKET socket
- 如 TPACKET v3 失败则回退到 `recvfrom/sendto` 模式。fallback 模式使用 `rx_buf` 字段（分配在 `struct netio_rawsock` 中，非静态缓冲），保证多实例隔离和数据安全
- `rx_buf` 为每实例独立分配 [65536] 字节，避免多个 netio 实例间的数据竞态

#### 3.2.4 netio ↔ LKL 适配层

`ipacc_netio_ops` 是 ipacc 内部抽象接口（见 §3.2.1），而 LKL 内核的 virtio_net 框架通过 `struct lkl_dev_net_ops` 驱动 netdev I/O。两者需要适配层桥接，使 LKL poll 线程可以驱动 `ipacc_netio` 后端。

**核心思路**：适配层创建一个 `struct lkl_netdev`，将其 `ops` 字段填充为适配函数。每个适配函数内部调用对应的 `ipacc_netio_ops` 方法，并在 RX/TX 路径中嵌入分类、MAC 存储和速率控制逻辑（见 §3.1.6）。

```
LKL virtio_net poll 线程
  │
  ├─ nd->ops->poll()  ──→  适配层 poll()  ──→  nio->ops->poll(nio, timeout)
  ├─ nd->ops->rx()    ──→  适配层 rx()   ──→  nio->ops->rx(nio, ...)
  │                          ↑ 在此完成 classify + MAC 存储 + L2 转发
  └─ nd->ops->tx()    ──→  适配层 tx()   ──→  nio->ops->tx(nio, ...)
                             ↑ 在此完成 MAC 重写 + 速率控制入队
```

**适配层伪代码**（在 `netio.c` 中实现）：

```c
/* netio.c — 适配层，创建带分类/速率控制逻辑的 lkl_netdev */

struct ipacc_netio_adapter {
	struct ipacc_netio      *nio;
	struct ipacc_ctx        *ctx;
	int                      role;  /* NETIO_ROLE_LAN / NETIO_ROLE_WAN */
	struct lkl_netdev        nd;
};

static int adapter_tx(struct lkl_netdev *nd, struct iovec *iov, int cnt)
{
	struct ipacc_netio_adapter *adp = container_of(nd, ...);
	void *frame;
	int frame_len, eth_hdr_len;

	/* 1. 从 iov 重组 L2 帧 (LKL virtio_net TX 路径生成的帧) */
	frame = iov_to_flat(iov, cnt, &frame_len);

	/* 2. 解析五元组 → session lookup */
	struct pkt_info info;
	classify_packet(frame, frame_len, &info);
	struct ipacc_session *sess = session_lookup_by_tuple(
		&adp->ctx->sessions, info.tuple.src_ip, info.tuple.src_port,
		info.tuple.dst_ip, info.tuple.dst_port);

	if (!sess) {
		adp->ctx->stats.tx_stale_drop++;
		return 0;  /* stale 分组，丢弃。返回 0 告知 LKL virtio_net TX 已完成（帧已被消费），避免 LKL 重传已无 session 的过期分组 */
	}

	/* 3. 确定以太网头大小 (是否有 VLAN) */
	eth_hdr_len = sess->has_vlan ? 18 : 14;

	/* 4. VLAN 帧重构: 原始帧无线 VLAN → 出向帧不插入 VLAN (14B 以太网头);
	 *    原始帧有 VLAN → 需将 14B 以太网头扩展为 18B:
	 *    在 src MAC 后插入 4 字节 VLAN tag (TPID + TCI)，payload 向后移位。
	 *    实现方式: 在速率控制入队/直接发送前, 于临时 buffer 中构造完整帧。 */
	if (sess->has_vlan) {
		uint8_t vlan_frame[IPACC_MAX_FRAME];
		/* 复制 dst MAC (6B) + src MAC (6B) */
		memcpy(vlan_frame, sess->orig_dmac, 6);
		memcpy(vlan_frame + 6, sess->orig_smac, 6);
		/* 插入 VLAN tag (TPID + TCI) */
		*(uint16_t *)(vlan_frame + 12) = htons(sess->orig_vlan_tpid);
		*(uint16_t *)(vlan_frame + 14) = htons(sess->orig_vlan_tci);
		/* 跳过原 14B 以太网头，复制 L3+ 数据 */
		memcpy(vlan_frame + 16, frame + 14, frame_len - 14);
		frame = vlan_frame;
		frame_len += 4;
	} else {
		/* 无 VLAN: 直接覆写 14B 以太网头的 sMAC/dMAC */
		memcpy(frame, sess->orig_dmac, 6);
		memcpy(frame + 6, sess->orig_smac, 6);
	}

	/* 5. 发送: WAN → 速率控制; LAN → 直接 TX */
	if (adp->role == NETIO_ROLE_WAN) {
		rate_ctl_enqueue(&adp->ctx->rate_ctl, frame, frame_len,
			RATE_CTL_CLASS_TCP, adp->ctx->wan_netio);
	} else {
		ipacc_netio_tx(adp->ctx->lan_netio, frame, frame_len);
	}
	return 0;
}

static int adapter_rx(struct lkl_netdev *nd, struct iovec *iov, int cnt)
{
	struct ipacc_netio_adapter *adp = container_of(nd, ...);
	void *pkt;
	int len_val;

	/* 从物理网卡读取一个帧 */
	int pkt_count = adp->nio->ops->rx(adp->nio, &pkt, &len_val, 1);
	if (pkt_count <= 0)
		return pkt_count;

	struct pkt_info info;
	int ptype = classify_packet(pkt, len_val, &info);

	if (ptype != PKT_TCP ||
	    (adp->ctx->cfg.tcp.listen_port &&
	     info.tuple.dst_port != adp->ctx->cfg.tcp.listen_port))
	{
		/* 非 TCP 帧或被端口过滤排除的 TCP 帧：直接 L2 转发，不注入 LKL */
		if (adp->role == NETIO_ROLE_LAN) {
			if (rate_ctl_enqueue(&adp->ctx->rate_ctl, pkt, len_val,
				    RATE_CTL_CLASS_NON_TCP, adp->ctx->wan_netio) == 0)
				adp->ctx->stats.bytes_non_tcp_lan2wan += len_val;
		} else {
			if (ipacc_netio_tx(adp->ctx->lan_netio, pkt, len_val) >= 0)
				adp->ctx->stats.bytes_non_tcp_wan2lan += len_val;
		}
		return 0;  /* 非 TCP 不注入 LKL，LKL 继续等下一帧 */
	}

	/* TCP 帧：将数据拷贝到 iov 返回给 LKL 协议栈 */
	if (cnt >= 1 && len_val <= iov[0].iov_len) {
		memcpy(iov[0].iov_base, pkt, len_val);
		iov[0].iov_len = len_val;

		/* 仅 SYN 帧存储 MAC 到 pending 表，非 SYN 帧跳过 */
		if (info.is_syn) {
			int ret = mac_pending_store(&adp->ctx->mac_pending, &info.tuple,
				info.smac, info.dmac, info.has_vlan, info.vlan_tpid, info.vlan_tci);
			if (ret < 0) {
				/* MAC pending 表满或重复条目更新失败，无法为后续
				 * session 建立提供 L2 信息。丢弃此 SYN，避免创建
				 * 无法获取 MAC 的幽灵 session。 */
				adp->ctx->stats.mac_pending_overflow++;
				return 0;
			}
		}
		return 1;
	}
	return 0;
}
}


static int adapter_poll(struct lkl_netdev *nd)
{
	struct ipacc_netio_adapter *adp = container_of(nd, ...);
	return adp->nio->ops->poll(adp->nio);
}

static void adapter_poll_hup(struct lkl_netdev *nd)
{
	struct ipacc_netio_adapter *adp = container_of(nd, ...);
	adp->nio->ops->poll_hup(adp->nio);
}

static void adapter_free(struct lkl_netdev *nd)
{
	struct ipacc_netio_adapter *adp = container_of(nd, ...);
	adp->nio->ops->free(adp->nio);
	free(adp);
}


/* 适配后的 lkl_dev_net_ops */
static struct lkl_dev_net_ops netdev_ops = {
	.tx   = adapter_tx,
	.rx   = adapter_rx,
	.poll = adapter_poll,
	.poll_hup = adapter_poll_hup,
	.free = adapter_free,
};
struct lkl_netdev *ipacc_netdev_create(struct ipacc_ctx *ctx,
				       struct ipacc_netio *nio, int role)
{
	struct ipacc_netio_adapter *adp = calloc(1, sizeof(*adp));
	adp->nio = nio;
	adp->ctx = ctx;
	adp->role = role;

	adp->nd.ops = &netdev_ops;  /* 适配后的 lkl_dev_net_ops */
	adp->nd.mac[0..5] = nio->mac;  /* 透传物理 MAC */

	/* 以 host 物理接口名命名 LKL netdev，确保 SO_BINDTODEVICE
	   使用的接口名 (ctx->cfg.net.*_ifname) 与 LKL netdev name 一致。
	   若 ifname 超过 IFNAMSIZ-1，lkl_netdev_add 内部会自动截断。 */
	int nd_id = lkl_netdev_add(&adp->nd, nio->ifname);
	if (nd_id < 0) { free(adp); return NULL; }

	/* 将 nd_id 存入 ctx 对应字段，供 tcp_hook_register 等后续步骤使用 */
	if (role == NETIO_ROLE_LAN)
		ctx->lan_nd_id = nd_id;
	else
		ctx->wan_nd_id = nd_id;

	return &adp->nd;
}
```

**关键点**：
- 适配层在 `lkl_dev_net_ops` 的 `rx()` / `tx()` 中内嵌了分类和转发逻辑，而非在主循环中完成。这确保物理 I/O 完全由 LKL poll 线程驱动，避免主线程干预 hot path。
- LAN 和 WAN 角色通过 `role` 字段区分，同一套适配代码处理两个方向的不同转发策略。
- 适配层的 `tx()` 写物理网卡前完成 MAC 头重写（见 §3.8.10），保证出向帧携带原始源/目的 MAC。
- VLAN 帧重构使用 `uint8_t vlan_frame[IPACC_MAX_FRAME]` (1522 字节) 栈临时缓冲区。LKL poll 线程默认栈空间充足 (>128KB)，1522 字节开销可接受。若未来移植到受限栈环境 (<16KB)，需改为堆分配或预分配缓冲区。

---

### 3.3 包分类器 (classify.c / classify.h)

#### 3.3.1 接口

```c
/* classify.h */

#define PKT_TCP      0
#define PKT_NON_TCP  1
#define PKT_ARP      2   /* ARP 是非 TCP 的子类，单独标记用于调试 */

struct five_tuple {
	uint32_t  src_ip;
	uint32_t  dst_ip;
	uint16_t  src_port;
	uint16_t  dst_port;
	uint8_t   protocol;    /* IPPROTO_TCP etc. */
	uint8_t   reserved;
};

struct pkt_info {
	int              pkt_type;    /* PKT_TCP / PKT_NON_TCP */
	int              l3_offset;   /* L3 头在帧中的偏移 */
	int              l4_offset;   /* L4 头在帧中的偏移 */
	struct five_tuple tuple;
	uint8_t          smac[6];
	uint8_t          dmac[6];
	uint16_t         ethertype;
	int              has_vlan;    /* 是否有 VLAN 标签 */
	uint16_t         vlan_tpid;   /* VLAN TPID (0x8100=802.1Q, 0x88a8=802.1ad) */
	uint16_t         vlan_tci;    /* VLAN TCI (PCP+DEI+VID) */
	int              is_syn;       /* 是否为 TCP SYN (首帧)，用于 MAC pending 存储判定 */
};

int classify_packet(const void *frame, int len, struct pkt_info *info);
```

#### 3.3.2 分类逻辑

```
classify_packet(frame, len, &info):
  1. 校验 len >= 14 (最小以太网帧)
  2. 解析以太网头:
     info->smac = eth->h_source
     info->dmac = eth->h_dest
     info->has_vlan = 0
     info->ethertype = ntohs(eth->h_proto)
  3. 如果是 VLAN (0x8100 或 0x88a8):
     info->has_vlan = 1
	     info->vlan_tpid = info->ethertype              /* 保存 TPID (0x8100/0x88a8) */
     info->vlan_tci = ntohs(*(uint16_t *)(eth + 14))  /* 保存完整 TCI */
	     跳过 4 字节 (TPID+TCI)，重新读取 ethertype
  4. info->is_syn = 0  /* 默认非 SYN，TCP 分支覆盖 */
     switch (info->ethertype):
     case ETH_P_ARP: info->pkt_type = PKT_ARP; break; /* ARP 是非 TCP 的一种，单独标记便于调试 */
     case ETH_P_IP:
       解析 IP 头 (校验 version=4, ihl>=5, len 足够)
       info->tuple.src_ip = iph->saddr
       info->tuple.dst_ip = iph->daddr
       info->tuple.protocol = iph->protocol
       info->l3_offset = eth_hdr_len
       if (iph->protocol == IPPROTO_TCP):
         解析 TCP 头 (校验 len 足够)
         info->tuple.src_port = tcph->source
         info->tuple.dst_port = tcph->dest
         info->l4_offset = info->l3_offset + iph->ihl*4
         info->pkt_type = PKT_TCP
         info->is_syn = (tcph->syn && !tcph->ack)  /* 仅 SYN (非 SYN-ACK) 为首帧 */
       else:
         info->pkt_type = PKT_NON_TCP
     default: info->pkt_type = PKT_NON_TCP
  5. 返回 info->pkt_type
```

性能考量：此函数在 hot path 上，需内联关键解析，避免函数调用开销。不应包含任何内存分配。

---

### 3.4 L2 转发（集成在 netio 适配层中）

#### 3.4.1 概述

非 TCP L2 转发逻辑已从独立模块（原 `forward.c`）合并至 netio 适配层（netio.c）的 `ops->rx()` 路径中。此设计减少了模块间调用开销，使得包分类后的转发决策在 hot path 上直接执行，无需额外的函数间接调用。

#### 3.4.2 转发逻辑

**LAN→WAN 方向（在 LAN netio `ops->rx()` 中）：**

非 TCP 帧经 `classify_packet()` 分类后，直接进入速率控制队列：
```c
rate_ctl_enqueue(&ctx->rate_ctl, frame, len, RATE_CTL_CLASS_NON_TCP, ctx->wan_netio);
```

**WAN→LAN 方向（在 WAN netio `ops->rx()` 中）：**

非 TCP 帧直接发出到 LAN NIC（不经速率控制）：
```c
ipacc_netio_tx(ctx->lan_netio, frame, len);
```

#### 3.4.3 设计说明

非 TCP 转发帧保持原始 MAC 地址不变（含 VLAN 标签，原始帧有 VLAN 则保留 802.1Q/802.1ad 头）。ARP 帧经此路径自然穿越 WAN 链路到对端，使对端主机可以学习到本端主机的 MAC。

> **与 FR-2.1 的偏差说明：** 需求 FR-2.1 要求 "LKL 内部两个逻辑接口之间实现 L2 转发"，当前实现在 host userspace 直接进行非 TCP L2 转发（不进入 LKL）。此偏差由概要设计 §2.5 决策（"简单高效，不进入 LKL"），功能上等价——帧仍在 LAN↔WAN 间双向流转，且保持原始 MAC 不变。

> **模块变更说明：** 原始设计使用独立 `forward.c` 模块并提供 `forward_non_tcp_lan_to_wan()` / `forward_non_tcp_wan_to_lan()` 函数。自 commit `bff2081` 起，`forward.c` 已移除，其功能直接内联至 netio 适配层。这消除了一个模块边界和两个间接调用，且转发逻辑与包分类紧密耦合，内联更清晰。

---

### 3.5 TCP 劫持模块 (tcp_hook.c / tcp_hook.h)

#### 3.5.1 接口

```c
/* tcp_hook.h */

#define TCP_HOOK_LAN  0
#define TCP_HOOK_WAN  1

/* 注册 hook 到指定 netdev 的 RX 路径 */
int tcp_hook_register(int nd_id, int hook_type);

/* 注销 hook */
int tcp_hook_unregister(int nd_id, int hook_type);
```

#### 3.5.2 实现方案

tcp_hook 的实现需要修改 LKL 内核 `net/ipv4/ip_input.c` 中 `ip_local_deliver()` 的调用路径。具体在 LKL virtio netdev 的 RX 路径完成后，在 `ip_local_deliver_finish()` 之前插入 hook 点。

**方案 A：通过 skb->pkt_type 劫持（推荐）**

在 `net/core/dev.c` 的 `__netif_receive_skb_core()` 或更早的 virtio_net RX complete 路径中，对注册了 hook 的 netdev 在投递 skb 前检查是否为 TCP 包，如果是则设置 `skb->pkt_type = PACKET_HOST`。

Hook 注册使用 LKL 内核内的简单链表管理：

```c
/* 内核侧数据结构 (net/core/dev.c 内部) */
struct tcp_hook_entry {
	struct list_head list;
	struct net_device *dev;
	int hook_type;             /* TCP_HOOK_LAN / TCP_HOOK_WAN */
};
static LIST_HEAD(tcp_hook_list);
static DEFINE_SPINLOCK(tcp_hook_lock);
```

**插入点**：在 `__netif_receive_skb_core()` 的 `pt_prev` 处理之前，增加：

```c
#ifdef CONFIG_LKL_TCP_PROXY
	if (skb->protocol == htons(ETH_P_IP) &&
	    ip_hdr(skb)->protocol == IPPROTO_TCP &&
	    tcp_hook_match(skb->dev)) {
		skb->pkt_type = PACKET_HOST;
	}
#endif
```

**userspace 接口实现**：

```c
/* tcp_hook.c — 通过 LKL 内部 syscall 直接调用内核注册函数 */

#include <lkl.h>
#include <lkl_host.h>

int tcp_hook_register(int nd_id, int hook_type)
{
	int ifindex = lkl_netdev_get_ifindex(nd_id);

	/* 直接调用内核侧 tcp_hook_register_dev()，
	 * 通过新增的 LKL syscall: lkl_sys_tcp_hook_register()
	 * 参数: ifindex, hook_type
	 * 返回: 0 成功, <0 失败
	 */
	return lkl_sys_tcp_hook_register(ifindex, hook_type);
}

int tcp_hook_unregister(int nd_id, int hook_type)
{
	int ifindex = lkl_netdev_get_ifindex(nd_id);
	return lkl_sys_tcp_hook_unregister(ifindex, hook_type);
}
```

**LKL syscall 注册**（新增 syscall 号，在 LKL syscall 表中增加两项）：

```c
/* arch/lkl/kernel/syscalls.c 或等价位置 — 内核侧 */

long sys_tcp_hook_register(int ifindex, int hook_type)
{
	struct net_device *dev = dev_get_by_index(&init_net, ifindex);
	if (!dev)
		return -ENODEV;
	return tcp_hook_register_dev(dev, hook_type);
}

long sys_tcp_hook_unregister(int ifindex, int hook_type)
{
	struct net_device *dev = dev_get_by_index(&init_net, ifindex);
	if (!dev)
		return -ENODEV;
	int ret = tcp_hook_unregister_dev(dev, hook_type);
	dev_put(dev);  /* 释放本函数 dev_get_by_index 的临时引用 */
	return ret;
}
```

优势：无 procfs 文件 I/O 开销，无文本序列化/反序列化，类型安全，注册走标准 LKL syscall 路径。

---

### 3.6 LKL 代理核心 (lkl_proxy.c / lkl_proxy.h)

#### 3.6.1 接口

```c
/* lkl_proxy.h */

int  lkl_proxy_init(struct ipacc_ctx *ctx);
int  lkl_proxy_poll(struct ipacc_ctx *ctx);   /* 单次 epoll_wait + 处理 */
void lkl_proxy_shutdown(struct ipacc_ctx *ctx);

/* 内部辅助函数 */
static int  proxy_accept(struct ipacc_ctx *ctx, int listen_fd, int role);
static int  proxy_connect(struct ipacc_ctx *ctx, struct ipacc_session *sess);
static int  proxy_relay(struct ipacc_ctx *ctx, struct ipacc_session *sess, int from_fd, int to_fd);
static void proxy_handle_session_event(struct ipacc_ctx *ctx,
                                       struct ipacc_session *sess,
                                       int fd, uint32_t events);
static void proxy_close_session(struct ipacc_ctx *ctx, struct ipacc_session *sess);
```

**proxy_close_session() 实现要点：**
1. 若 lan_fd >= 0: 从 epoll 注销 (`LKL_EPOLL_CTL_DEL`) + `lkl_sys_shutdown(fd, LKL_SHUT_RDWR)`
2. 若 wan_fd >= 0: 同上
3. 调用 `session_free(&ctx->sessions, sess)`（session_free 内部 close fd）
4. 注：`sessions_active` 不在此处手动递减，`ipacc_stats_dump()` 直接读取 `ctx->sessions.count` 作为当前活跃 session 数（涵盖 ACCEPTING/CONNECTING/ESTABLISHED/HALF_CLOSE 所有非 FREE 状态）

注意：proxy_connect 的 fail 路径会将失败的 fd 置为 -1 后再调用 proxy_close_session，
因此 proxy_close_session 必须对 fd == -1 做 guard，避免对 -1 执行 epoll_ctl / shutdown。

#### 3.6.2 角色定义

```c
#define PROXY_ROLE_GW1  0   /* LAN accept → WAN connect */
#define PROXY_ROLE_GW2  1   /* WAN accept → LAN connect */
```

#### 3.6.3 代理状态机（详细）

```
            ┌─────────┐
            │  FREE   │  (session slot 未使用)
            └────┬────┘
                 │ session_alloc() — SYN 到达 listen socket 后 accept 完成时分配
                 v
          ┌──────────────┐
          │  ACCEPTING   │  accept 刚完成，已获得一侧 fd，session 已分配并填入五元组+MAC
          └──────┬───────┘
                 │ 创建对端 socket + IP_TRANSPARENT bind + non-blocking connect
                 v
          ┌──────────────┐
          │  CONNECTING  │  对端 TCP 3WHS 进行中
          └──────┬───────┘
                 │ connect 完成 (EPOLLOUT on connecting fd)
                 v
          ┌──────────────┐
          │  ESTABLISHED │  双向 relay
          └──┬──────┬────┘
             │      │
    ┌────────v─┐  ┌─v────────┐
    │HALF_CLOSE│  │  CLOSED  │  ← 异常关闭 (EPOLLERR/EPOLLHUP/超时)
    │ (一侧FIN)│  └──────────┘
    └────┬─────┘
         │ 另一侧也 EOF
         v
    ┌──────────┐
    │  CLOSED  │  fd 已 close，等待从 session 表移除
    └──────────┘
```

**状态转换条件：**

| 当前状态 | 事件 | 下一状态 | 动作 |
|---------|------|---------|------|
| FREE | epoll EPOLLIN on listen_fd + accept 完成 + session_alloc 成功 | ACCEPTING | session_alloc()，记录五元组，从 MAC pending 表获取 MAC |
| FREE | epoll EPOLLIN on listen_fd + accept 完成 + session_alloc 失败 | FREE | close accepted fd，记录 WARN，无状态变更 |
| ACCEPTING | 已获取本地 fd + MAC pending 命中 | CONNECTING | 创建对端 socket，IP_TRANSPARENT bind，connect() |
| ACCEPTING | MAC pending 查找失败 (条目过期) | FREE | session_free() 清理 fd 和缓冲区，记录 WARN |
| CONNECTING | epoll EPOLLOUT on connect_fd + SO_ERROR=0 | ESTABLISHED | 将两个 fd 加入 epoll 监听 EPOLLIN |
| CONNECTING | SO_ERROR != 0 / EPOLLERR / EPOLLHUP | CLOSED | close fd，更新失败统计 (sessions_failed++) |
| CONNECTING | 连接超时 | CLOSED | close fd，更新失败统计 (sessions_failed++, sessions_timeout++) |
| ESTABLISHED | EPOLLIN on fd_A | ESTABLISHED | relay: fd_A → fd_B |
| ESTABLISHED | EPOLLIN + EOF (read=0) on fd_A | HALF_CLOSE | shutdown(fd_B, SHUT_WR) |
| ESTABLISHED | EPOLLERR / EPOLLHUP / keepalive 超时 | CLOSED | 关闭两侧 fd，更新统计 |
| HALF_CLOSE | EPOLLIN + EOF on 另一侧 | CLOSED | close 两侧 fd |
| HALF_CLOSE | EPOLLERR / EPOLLHUP | CLOSED | close fd |

#### 3.6.4 代理初始化

```c
int lkl_proxy_init(struct ipacc_ctx *ctx)
{
	int on = 1;
	struct sockaddr_in addr;

	/* 创建 epoll */
	ctx->epoll_fd = lkl_sys_epoll_create(0);
	if (ctx->epoll_fd < 0)
		return ctx->epoll_fd;

	/* 创建 LAN listen socket (接受 TCP1)。
	 * SO_BINDTODEVICE 使用 host 物理接口名，与 ipacc_netdev_create() 中
	 * 传入 lkl_netdev_add() 的 nio->ifname 一致，确保 LKL netdev 名称匹配。 */
	ctx->lan_listen_fd = lkl_sys_socket(AF_INET, SOCK_STREAM, 0);
	lkl_sys_setsockopt(ctx->lan_listen_fd, SOL_IP, IP_TRANSPARENT, &on, sizeof(on));
	lkl_sys_setsockopt(ctx->lan_listen_fd, SOL_SOCKET, SO_BINDTODEVICE,
	                   ctx->cfg.net.lan_ifname, IFNAMSIZ);

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = INADDR_ANY;   /* 通配所有 IP */
	addr.sin_port = htons(ctx->cfg.tcp.listen_port);  /* 0=全端口, 非0=仅代理目标端口 */
	lkl_sys_bind(ctx->lan_listen_fd, (struct sockaddr *)&addr, sizeof(addr));
	lkl_sys_listen(ctx->lan_listen_fd, SOMAXCONN);

	if (ctx->lan_listen_fd < 0) {
		lkl_sys_close(ctx->epoll_fd);
		ctx->epoll_fd = -1;
		return ctx->lan_listen_fd;
	}

	/* 创建 WAN listen socket (接受 TCP2) — 同上，但绑定 WAN netdev */
	ctx->wan_listen_fd = lkl_sys_socket(AF_INET, SOCK_STREAM, 0);
	lkl_sys_setsockopt(ctx->wan_listen_fd, SOL_IP, IP_TRANSPARENT, &on, sizeof(on));
	lkl_sys_setsockopt(ctx->wan_listen_fd, SOL_SOCKET, SO_BINDTODEVICE,
	                   ctx->cfg.net.wan_ifname, IFNAMSIZ);

	/* 在 listen 阶段设置 3WHS 关键选项，使 accepted socket 继承:
	 * — BBR 拥塞控制、SCPS-TP Option 20、NODELAY、SACK、TIMESTAMPS */
	lkl_sys_setsockopt(ctx->wan_listen_fd, SOL_TCP, TCP_CONGESTION,
		                   ctx->cfg.tcp.cc_algo, strlen(ctx->cfg.tcp.cc_algo) + 1);
	lkl_sys_setsockopt(ctx->wan_listen_fd, SOL_TCP, TCP_NODELAY, &on, sizeof(on));
	if (ctx->cfg.tcp.scps_tp)
		lkl_sys_setsockopt(ctx->wan_listen_fd, SOL_TCP, TCP_SCPS_TP_OPT, &on, sizeof(on));

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = INADDR_ANY;
	addr.sin_port = htons(ctx->cfg.tcp.listen_port);  /* 与 LAN 侧相同的端口策略 */
	lkl_sys_bind(ctx->wan_listen_fd, (struct sockaddr *)&addr, sizeof(addr));
	lkl_sys_listen(ctx->wan_listen_fd, SOMAXCONN);

	/* 加入 epoll */
	struct lkl_epoll_event ev = { .events = LKL_EPOLLIN };
	ev.data.fd = ctx->lan_listen_fd;
	lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_ADD, ctx->lan_listen_fd, &ev);
	ev.data.fd = ctx->wan_listen_fd;
	lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_ADD, ctx->wan_listen_fd, &ev);

	/* 初始化 session 注册表 */
	session_registry_init(&ctx->sessions, ctx->cfg.tcp.max_sessions);

	return 0;
}
```

#### 3.6.5 代理主轮询

```c
int lkl_proxy_poll(struct ipacc_ctx *ctx)
{
	struct lkl_epoll_event events[64];
	int nfds, i;

	/* 超时 100ms 用于超时检测 */
	nfds = lkl_sys_epoll_wait(ctx->epoll_fd, events, 64, 100);
	if (nfds < 0) {
		if (nfds == -LKL_EINTR)
			return 0;
		return nfds;
	}

	for (i = 0; i < nfds; i++) {
		int fd = events[i].data.fd;
		uint32_t ev = events[i].events;

		if (fd == ctx->lan_listen_fd) {
			if (ev & (LKL_EPOLLERR | LKL_EPOLLHUP))
				ipacc_log(L_ERR, "LAN listen socket error, terminating");
			else
				proxy_accept(ctx, fd, PROXY_ROLE_GW1);
		} else if (fd == ctx->wan_listen_fd) {
			if (ev & (LKL_EPOLLERR | LKL_EPOLLHUP))
				ipacc_log(L_ERR, "WAN listen socket error, terminating");
			else
				proxy_accept(ctx, fd, PROXY_ROLE_GW2);
		} else {
			/* session fd 事件 */
			struct ipacc_session *sess = session_lookup_by_fd(&ctx->sessions, fd);
			if (!sess)
				continue;
			proxy_handle_session_event(ctx, sess, fd, ev);
		}
	}

	/* 超时检测 */
	session_timeout_scan(ctx, ctx->cfg.tcp.connect_timeout_ms,
	                     ctx->cfg.tcp.keepalive_timeout_ms);

	/* 清理过期的 MAC pending 条目（无对应 SYN 完成 3WHS 的幽灵条目） */
	mac_pending_timeout(&ctx->mac_pending, lkl_host_ops.time());

	return 0;
}
```

#### 3.6.6 accept 处理

```c
static int proxy_accept(struct ipacc_ctx *ctx, int listen_fd, int role)
{
	struct sockaddr_in addr;
	socklen_t addrlen = sizeof(addr);
	int new_fd;
	struct ipacc_session *sess;

	/* accept */
	new_fd = lkl_sys_accept(listen_fd, (struct sockaddr *)&addr, &addrlen);
	if (new_fd < 0)
		return new_fd;

	/* 读取 accept 后的 socket local 地址 (IP_TRANSPARENT 自动获取原始 dst) */
	struct sockaddr_in local;
	socklen_t locallen = sizeof(local);
	lkl_sys_getsockname(new_fd, (struct sockaddr *)&local, &locallen);

	/* 分配 session */
	sess = session_alloc(&ctx->sessions, &ctx->cfg.rate);
	if (!sess) {
		lkl_sys_close(new_fd);
		ipacc_log(L_WARN, "session limit reached, dropping new connection");
		return -1;
	}

	/* 设置 session 基本信息 */
	if (role == PROXY_ROLE_GW1) {
		/* gw1: LAN accept → local addr = host2 (原始 dst), remote addr = host1 */
		sess->orig_src_ip  = addr.sin_addr.s_addr;    /* host1 */
		sess->orig_src_port = ntohs(addr.sin_port);
		sess->orig_dst_ip  = local.sin_addr.s_addr;   /* host2 */
		sess->orig_dst_port = ntohs(local.sin_port);
		sess->lan_fd = new_fd;
		sess->wan_fd = -1;
	} else {
		/* gw2: WAN accept → local addr = host2 (原始 dst), remote addr = host1 (gw1 用 host1 IP 连的) */
		sess->orig_src_ip  = addr.sin_addr.s_addr;    /* host1 */
		sess->orig_src_port = ntohs(addr.sin_port);
		sess->orig_dst_ip  = local.sin_addr.s_addr;   /* host2 */
		sess->orig_dst_port = ntohs(local.sin_port);
		sess->wan_fd = new_fd;
		sess->lan_fd = -1;

		/* gw2 的 WAN accept socket: 3WHS 关键选项 (BBR/SCPS-TP/NODELAY)
		 * 已在 WAN listen socket 设置并由 accepted socket 继承；
		 * wan_socket_setup() 在此仅设置每连接选项 (BDP 缓冲/keepalive/PMTU 等)。
		 * 注：wan_listen_fd 已通过 setsockopt 设置了 BBR/SCPS-TP/NODELAY，
		 * accepted socket 自动继承这些选项。wan_socket_setup() 再次调用对应
		 * setsockopt 为无害冗余（除 BDP 缓冲/keepalive/PMTU 等每连接不同项）。 */
		wan_socket_setup(sess->wan_fd, ctx);
	}
	sess->create_time = lkl_host_ops.time();
	sess->role = role;
	sess->state = SESS_ACCEPTING;
	if (role == PROXY_ROLE_GW1)
		ctx->stats.syn_received_lan++;
	else
		ctx->stats.syn_received_wan++;

	/* 从 MAC pending 表检索首帧 L2 信息 */
	{
		struct five_tuple tuple = {
			.src_ip = sess->orig_src_ip, .dst_ip = sess->orig_dst_ip,
			.src_port = sess->orig_src_port, .dst_port = sess->orig_dst_port,
				.protocol = IPPROTO_TCP,
		};
		if (mac_pending_lookup(&ctx->mac_pending, &tuple,
		                       sess->orig_smac, sess->orig_dmac,
		                       &sess->has_vlan, &sess->orig_vlan_tpid, &sess->orig_vlan_tci) < 0) {
			/* MAC 信息已过期 (pending 表超时 5s 清理)，
			 * 无法获知原始 L2 头，出向帧 MAC 地址为零将被丢弃。 */
			ipacc_log(L_WARN, "MAC pending entry expired for session, closing");
			/* session_free 会 close lan_fd/wan_fd，无需再次 lkl_sys_close */
			session_free(&ctx->sessions, sess);
			return -1;
		}
		mac_pending_remove(&ctx->mac_pending, &tuple);
	}

	/* 五元组已填充完毕，插入 hash 表供双向 MAC 重写路径查找。
	   由于 sess_hash 是对称的，单一插入即可覆盖正向(host1→host2)和反向(host2→host1)元组。 */
	session_hash_insert(&ctx->sessions, sess);

	/* 加入 epoll 监听 EPOLLIN | EPOLLERR | EPOLLHUP */
	struct lkl_epoll_event ev = {
		.events = LKL_EPOLLIN | LKL_EPOLLERR | LKL_EPOLLHUP,
		.data.fd = new_fd,
	};
	lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_ADD, new_fd, &ev);

	/* 进入 CONNECTING 阶段 */
	return proxy_connect(ctx, sess);
}
```

#### 3.6.7 connect 处理

```c
static int proxy_connect(struct ipacc_ctx *ctx, struct ipacc_session *sess)
{
	int fd, on = 1;
	struct sockaddr_in bind_addr, dst_addr;
	const char *bind_dev;

	memset(&dst_addr, 0, sizeof(dst_addr));
	dst_addr.sin_family = AF_INET;
	dst_addr.sin_addr.s_addr = sess->orig_dst_ip;   /* host2 */
	dst_addr.sin_port = htons(sess->orig_dst_port);

	fd = lkl_sys_socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		goto fail;

	/* 设置 WAN socket 优化选项 (仅 WAN 侧出向 socket) */
	if (sess->role == PROXY_ROLE_GW1) {
		/* gw1: 创建 WAN socket */
		sess->wan_fd = fd;
		bind_dev = ctx->cfg.net.wan_ifname;
		wan_socket_setup(fd, ctx);  /* 见 §4.1 */
	} else {
		/* gw2: 创建 LAN socket */
		sess->lan_fd = fd;
		bind_dev = ctx->cfg.net.lan_ifname;
		/* LAN socket 不需要 SCPS-TP */
	}

	/* 绑定原始 src IP */
	memset(&bind_addr, 0, sizeof(bind_addr));
	bind_addr.sin_family = AF_INET;
	bind_addr.sin_addr.s_addr = sess->orig_src_ip;   /* host1 */
	bind_addr.sin_port = htons(sess->orig_src_port);

	lkl_sys_setsockopt(fd, SOL_IP, IP_TRANSPARENT, &on, sizeof(on));
	lkl_sys_setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, bind_dev, IFNAMSIZ);
	lkl_sys_bind(fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr));

	/* 设置非阻塞 */
	int flags = lkl_sys_fcntl(fd, LKL_F_GETFL, 0);
	lkl_sys_fcntl(fd, LKL_F_SETFL, flags | LKL_O_NONBLOCK);

	/* 发起连接 */
	int ret = lkl_sys_connect(fd, (struct sockaddr *)&dst_addr, sizeof(dst_addr));
	if (ret < 0 && ret != -LKL_EINPROGRESS)
		goto fail;

	/* 加入 epoll 等待 EPOLLOUT */
	struct lkl_epoll_event ev = {
		.events = LKL_EPOLLOUT | LKL_EPOLLERR | LKL_EPOLLHUP,
		.data.fd = fd,
	};
	lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_ADD, fd, &ev);

	sess->state = SESS_CONNECTING;
	sess->connect_start = lkl_host_ops.time();
	return 0;

fail:
	/* 先将 session 中对应的 fd 置为 -1，避免 session_free 重复关闭 */
	if (sess->role == PROXY_ROLE_GW1)
		sess->wan_fd = -1;
	else
		sess->lan_fd = -1;
	lkl_sys_close(fd);
	proxy_close_session(ctx, sess);
	return -1;
}
```

#### 3.6.8 Session 事件处理

```c
static void proxy_handle_session_event(struct ipacc_ctx *ctx,
                                        struct ipacc_session *sess,
                                        int fd, uint32_t events)
{
	if (events & (LKL_EPOLLERR | LKL_EPOLLHUP)) {
		if (sess->state == SESS_CONNECTING)
			ctx->stats.sessions_failed++;
		proxy_close_session(ctx, sess);
		return;
	}

	switch (sess->state) {
	case SESS_CONNECTING:
		if (events & LKL_EPOLLOUT) {
			/* 检查 SO_ERROR */
			int err;
			socklen_t len = sizeof(err);
			lkl_sys_getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
			if (err) {
				ctx->stats.sessions_failed++;
				proxy_close_session(ctx, sess);
				return;
			}
			/* 修改 epoll 监听事件 */
			struct lkl_epoll_event ev = {
				.events = LKL_EPOLLIN | LKL_EPOLLERR | LKL_EPOLLHUP,
			};
			/* 更新两个 fd 的监听 */
			ev.data.fd = sess->lan_fd;
			lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_MOD, sess->lan_fd, &ev);
			ev.data.fd = sess->wan_fd;
			lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_MOD, sess->wan_fd, &ev);
			sess->state = SESS_ESTABLISHED;
			ctx->stats.sessions_established++;

			/* 检查 SCPS-TP 协商结果（仅 WAN fd 启用 Option 20） */
			if (ctx->cfg.tcp.scps_tp) {
				uint32_t caps = 0;
				socklen_t caps_len = sizeof(caps);
				int wan_fd = sess->wan_fd;  /* WAN socket (TCP2)，GW1 connect 侧 / GW2 accept 侧 */
				if (lkl_sys_getsockopt(wan_fd, SOL_TCP, TCP_SCPS_TP_CAPS, &caps, &caps_len) == 0 && caps)
					ctx->stats.scps_tp_negotiated++;
				else
					ctx->stats.scps_tp_fallback++;
			}
		}
		break;

		case SESS_ESTABLISHED:
		case SESS_HALF_CLOSE:
			if (events & LKL_EPOLLIN) {
				int peer_fd = (fd == sess->lan_fd) ? sess->wan_fd : sess->lan_fd;
				int ret = proxy_relay(ctx, sess, fd, peer_fd);
				if (ret < 0 || sess->state == SESS_CLOSED) {
					/* ret < 0: 读写错误; state == CLOSED: 两侧均已 EOF，立即清理 */
					proxy_close_session(ctx, sess);
					return;
				}
			}
			if (events & LKL_EPOLLOUT) {
				/* fd 可写 → 排空发往该 fd 的缓冲: lan_fd 对应 WAN→LAN, wan_fd 对应 LAN→WAN */
				int dir = (fd == sess->lan_fd) ? DIR_WAN2LAN : DIR_LAN2WAN;
				session_buffer_drain(sess, dir, fd);
				/* 若缓冲区已清空，恢复仅监听 EPOLLIN；若为 WAN socket 则清 TCP_CORK */
				if (sess->buf[dir].len == 0) {
					struct lkl_epoll_event ev = {
						.events = LKL_EPOLLIN | LKL_EPOLLERR | LKL_EPOLLHUP,
						.data.fd = fd,
					};
					lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_MOD, fd, &ev);
					if (fd == sess->wan_fd) {
						int cork_off = 0;
						lkl_sys_setsockopt(fd, SOL_TCP, TCP_CORK, &cork_off, sizeof(cork_off));
					}
				}
			}
			break;

	default:
		break;
	}
}
```

#### 3.6.9 数据中继

```c
static int proxy_relay(struct ipacc_ctx *ctx, struct ipacc_session *sess, int from_fd, int to_fd)
{
		uint8_t buf[65536];    /* 64KB 栈缓冲区 (max TSO/GRO 聚合大小)。
		                        * 在 main 线程栈上分配，默认栈空间充足 (>8MB)。
		                        * 若移植到受限栈环境，需改为堆分配或预分配缓冲区。 */
	ssize_t nread, nwritten;
	int direction = (from_fd == sess->lan_fd) ? DIR_LAN2WAN : DIR_WAN2LAN;

	/* 读取数据 */
	nread = lkl_sys_read(from_fd, buf, sizeof(buf));
	if (nread <= 0) {
		if (nread == 0) {
			/* EOF — 半关闭 */
			lkl_sys_shutdown(to_fd, LKL_SHUT_WR);
			if (sess->state == SESS_ESTABLISHED)
				sess->state = SESS_HALF_CLOSE;
			else
				sess->state = SESS_CLOSED;  /* 两侧均已 EOF */
		} else if (nread != -LKL_EAGAIN && nread != -LKL_EWOULDBLOCK) {
			return -1;  /* 错误，由调用者关闭 session */
		}
		return 0;
	}

	sess->last_activity = lkl_host_ops.time();

	/* 写入对端 socket。
	 *
	 * 小包合并策略（满足 FR-4.6 "减少小包发送，避免交互式流量延迟"）：
	 *
	 * - TCP_NODELAY（禁用 Nagle）：避免交互式流量延迟
	 * - TCP_CORK：对 WAN socket 启用 cork 聚合多次 write，达到 MSS 倍数后
	 *   uncork 一次性发出（见 §4.1 item 13 初始化）
	 * - 仅对 WAN socket (to_fd == sess->wan_fd) 使用 cork，LAN 侧直接 write
	 *
	 * 机制：WAN socket 出向前 setsockopt(TCP_CORK, 1) → lkl_sys_write →
	 * setsockopt(TCP_CORK, 0)。若 write 返回 EAGAIN（缓冲区暂存），
	 * cork 保持设置，待 EPOLLOUT drain 完成后清 cork。 */
	if (to_fd == sess->wan_fd) {
		int cork_on = 1;
		lkl_sys_setsockopt(to_fd, SOL_TCP, TCP_CORK, &cork_on, sizeof(cork_on));
	}
	nwritten = lkl_sys_write(to_fd, buf, nread);
	if (to_fd == sess->wan_fd) {
		int cork_off = 0;
		/* 仅完全写入后清 cork；部分写入/EAGAIN 时保持 cork，
		 * 由 EPOLLOUT handler 在排空缓冲区后清 cork */
		if (nwritten == nread)
			lkl_sys_setsockopt(to_fd, SOL_TCP, TCP_CORK, &cork_off, sizeof(cork_off));
	}

	if (nwritten < 0) {
		if (nwritten == -LKL_EAGAIN || nwritten == -LKL_EWOULDBLOCK) {
			/* 写入阻塞，全部暂存缓冲区等待 EPOLLOUT */
			if (session_buffer_append(sess, direction, buf, nread) < 0) {
				/* 缓冲区满：对端消费过慢，关闭 session */
				ipacc_log(L_WARN, "session buffer full, closing session");
				return -1;
			}
			session_epoll_mod(ctx, sess, to_fd, LKL_EPOLLIN | LKL_EPOLLOUT |
			                  LKL_EPOLLERR | LKL_EPOLLHUP);
		} else {
			/* 真实写错误 */
			return -1;
		}
	} else if (nwritten < nread) {
		/* 部分写入，剩余暂存 */
		if (session_buffer_append(sess, direction, buf + nwritten, nread - nwritten) < 0) {
			ipacc_log(L_WARN, "session buffer full, closing session");
			return -1;
		}
		session_epoll_mod(ctx, sess, to_fd, LKL_EPOLLIN | LKL_EPOLLOUT |
		                  LKL_EPOLLERR | LKL_EPOLLHUP);
	}

	/* 更新统计 */
	if (direction == DIR_LAN2WAN) {
		sess->bytes_lan2wan += nread;
		sess->pkts_lan2wan++;
	} else {
		sess->bytes_wan2lan += nread;
		sess->pkts_wan2lan++;
	}

	return 0;
}
```

**EPOLLOUT 处理（缓冲清空）：** 见 §3.6.8 `proxy_handle_session_event()` 中 `SESS_ESTABLISHED` 的 `EPOLLOUT` 分支。

#### 3.6.10 代理关闭

```c
void lkl_proxy_shutdown(struct ipacc_ctx *ctx)
{
	struct ipacc_session *sess, *tmp;

	/* 1. 停止接受新连接: close listen sockets */
	if (ctx->lan_listen_fd >= 0) {
		lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL, ctx->lan_listen_fd, NULL);
		lkl_sys_close(ctx->lan_listen_fd);
		ctx->lan_listen_fd = -1;
	}
	if (ctx->wan_listen_fd >= 0) {
		lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL, ctx->wan_listen_fd, NULL);
		lkl_sys_close(ctx->wan_listen_fd);
		ctx->wan_listen_fd = -1;
	}

	/* 2. 遍历所有活跃 session，通过 proxy_close_session 统一清理
	 *    先在持锁期间收集 session 到临时链表，释放锁后再逐一清理，
	 *    避免 proxy_close_session → session_free 内部再次获取同一锁导致死锁。
	 *    (参考 session_timeout_scan 的两阶段模式) */
	{
		LIST_HEAD(dead_list);
		struct ipacc_session *dead_sess, *dead_tmp;

		lkl_mutex_lock(ctx->sessions.lock);
		list_for_each_entry_safe(sess, tmp, &ctx->sessions.sessions, list) {
			list_del(&sess->list);
			list_add_tail(&sess->list, &dead_list);
		}
		lkl_mutex_unlock(ctx->sessions.lock);

		while (!list_empty(&dead_list)) {
			struct ipacc_session *dead_sess = list_first_entry(&dead_list, struct ipacc_session, list);
			list_del(&dead_sess->list);
			proxy_close_session(ctx, dead_sess);
		}
	}

	/* 3. 关闭 epoll fd */
	if (ctx->epoll_fd >= 0) {
		lkl_sys_close(ctx->epoll_fd);
		ctx->epoll_fd = -1;
	}

	/* 4. 销毁 session 注册表（sessions 已全部释放，仅清理锁等注册表自身资源） */
	session_registry_destroy(&ctx->sessions);
}
```

---

### 3.7 Session 管理 (session.c / session.h)

#### 3.7.1 数据结构

```c
/* session.h */

/* 缓冲区上限：2×BDP 的上下界 (见 session_alloc 中 BDP 计算) */
#define SESS_BUF_MIN       (64 * 1024)     /* 64KB 下限 */
#define SESS_BUF_MAX       (32 * 1024 * 1024)  /* 32MB 上限 */

/* BDP 计算: (bandwidth_bps × rtt_ms) / (8 × 1000) = bandwidth_bps × rtt_ms / 8000
   乘法优先避免 bandwidth_bps/8 整数截断误差。全项目统一使用此宏。 */
#define BDP_BYTES(bw_bps, rtt_ms)  (((uint64_t)(bw_bps) * (uint64_t)(rtt_ms)) / 8000ULL)

/* 状态 */
enum sess_state {
	SESS_FREE = 0,
	SESS_ACCEPTING,
	SESS_CONNECTING,
	SESS_ESTABLISHED,
	SESS_HALF_CLOSE,
	SESS_CLOSED,
};

/* 方向 */
#define DIR_LAN2WAN  0
#define DIR_WAN2LAN  1

/* 每方向缓冲 */
struct sess_buf {
	uint8_t  *data;          /* 动态分配或预分配 */
	int       len;           /* 当前缓冲数据长度 */
	int       cap;           /* 缓冲容量 */
	int       offset;        /* 下次写出偏移 */
};

struct ipacc_session {
	/* 链表 + hash 节点 */
	struct list_head  list;
	struct hlist_node hnode;       /* hash 表节点 */

	/* Socket fd */
	int               lan_fd;
	int               wan_fd;

	/* 状态 */
	enum sess_state   state;
	int               role;             /* PROXY_ROLE_GW1 / PROXY_ROLE_GW2 */

	/* 原始五元组 */
	uint32_t          orig_src_ip;      /* host1 IP */
	uint32_t          orig_dst_ip;      /* host2 IP */
	uint16_t          orig_src_port;
	uint16_t          orig_dst_port;

	/* L2 信息（从首帧记录） */
	uint8_t           orig_smac[6];
	uint8_t           orig_dmac[6];
	int               has_vlan;           /* 原始帧是否有 VLAN 标签 */
	uint16_t          orig_vlan_tpid;     /* 原始 VLAN TPID (0x8100/0x88a8) */
	uint16_t          orig_vlan_tci;      /* 原始 VLAN TCI (PCP+DEI+VID) */

	/* 时间戳 */
	uint64_t          create_time;      /* session 创建时间 (ms) */
	uint64_t          last_activity;    /* 最近活跃时间 (ms) */
	uint64_t          connect_start;    /* connect 开始时间 (ms) */

	/* 双向缓冲 */
	struct sess_buf   buf[2];           /* [DIR_LAN2WAN], [DIR_WAN2LAN] */

	/* 统计 */
	uint64_t          bytes_lan2wan;
	uint64_t          bytes_wan2lan;
	uint32_t          pkts_lan2wan;
	uint32_t          pkts_wan2lan;
};

struct session_registry {
	struct list_head      sessions;         /* 活跃 session 链表 */
	struct sess_hash_table hash;            /* 五元组 hash 表 + cache */
	int                   count;            /* 当前 session 数 */
	int                   max_sessions;     /* 最大容量 */
	uint64_t              total_created;    /* 历史创建总数 */
	uint64_t              total_failed;     /* 历史失败总数 */
/* 互斥锁，所有 session registry 操作（lookup/insert/remove/alloc/free）均需持有 */
	struct lkl_mutex     *lock;  /* 互斥锁（替代 rwlock，因 cache 写入需独占访问）*/
};

/*
 * MAC Pending 表：在 netio 后端 ops->rx() 中，classify 识别到 TCP 首帧时，
 * 将五元组和原始 MAC 存入此表。accept 完成创建 session 后通过五元组查找获取 MAC。
 * 条目在 session 创建后移除，或在超时（如 5s 无对应 session）后自动清理。
 */
#define MAC_PENDING_MAX    256
/* 容量选取：TTL=5s，256 条目 → 约 51 SYNs/s 稳态吞吐。
 * 高时延 WAN (RTT 400-1500ms) 下 SYN 到达速率受带宽-延迟积天然限制，
 * 正常 TCP 连接建立速率远低于此阈值。若因 SYN flood 攻击导致溢出，
 * mac_pending_store() 返回 -1，adapter_rx() 丢弃该 SYN 并递增
 * mac_pending_overflow 计数器。 */
#define MAC_PENDING_TTL_MS 5000

struct mac_pending_entry {
	uint32_t          src_ip;
	uint32_t          dst_ip;
	uint16_t          src_port;
	uint16_t          dst_port;
	uint8_t           smac[6];
	uint8_t           dmac[6];
	int               has_vlan;        /* 是否有 VLAN 标签 */
	uint16_t          vlan_tpid;       /* VLAN TPID (0x8100/0x88a8) */
	uint16_t          vlan_tci;        /* VLAN TCI */
	uint64_t          timestamp;       /* 创建时间 (ms) */
	int               used;
};

struct mac_pending_table {
	struct mac_pending_entry  entries[MAC_PENDING_MAX];
	int                       count;
	struct lkl_mutex         *lock;   /* 并发保护 (netio rx/tx + 主循环) */
};

/* MAC pending 表操作 */
void mac_pending_init(struct mac_pending_table *tbl);
int  mac_pending_store(struct mac_pending_table *tbl,
                       const struct five_tuple *tuple,
                       const uint8_t *smac, const uint8_t *dmac,
                       int has_vlan, uint16_t vlan_tpid, uint16_t vlan_tci);
int  mac_pending_lookup(struct mac_pending_table *tbl,
                        const struct five_tuple *tuple,
                        uint8_t *smac, uint8_t *dmac,
                        int *has_vlan, uint16_t *vlan_tpid, uint16_t *vlan_tci);
void mac_pending_remove(struct mac_pending_table *tbl,
                        const struct five_tuple *tuple);
void mac_pending_timeout(struct mac_pending_table *tbl, uint64_t now);
```

**MAC pending 表实现要点：**

**mac_pending_init()**：清空 entries 数组，count=0，初始化 mutex。

**mac_pending_store()**：
1. 先遍历 entries，检查是否已有相同五元组的条目（SYN 重传场景）。若有，更新 MAC/timestamp 并返回 0
2. 若无重复，遍历找到首个 `used==0` 的槽位
3. 若 count >= MAC_PENDING_MAX，返回 -1
4. 填充 src/dst IP/Port、smac/dmac、has_vlan/vlan_tpid/vlan_tci，设置 timestamp=now，used=1，count++
5. 注意：仅 TCP SYN 帧调用此函数（由调用者根据 `pkt_info.is_syn` 判定），非 SYN 帧不进入此路径

**mac_pending_lookup()**：遍历 entries，对每个 `used==1` 的条目比对五元组（src_ip/dst_ip/src_port/dst_port 全相等），命中后拷贝 smac/dmac、has_vlan/vlan_tpid/vlan_tci 到出参。返回 0=命中，-1=未找到。

**mac_pending_remove()**：遍历 entries，对匹配五元组的条目设置 used=0，count--。

**mac_pending_timeout()**：遍历 entries，若 `used==1` 且 `now - timestamp > MAC_PENDING_TTL_MS`（默认 5000ms），将该条目标记为未使用、count--。每次 `lkl_proxy_poll()` 末尾调用（间隔 ≤100ms），确保未建立 session 的幽灵条目在 5s 内被回收。

**注意：** MAC pending 表运行在 host userspace（被 netio 后端 `ops->rx()` 调用），应直接放在 `struct ipacc_ctx` 中作为全局字段 `struct mac_pending_table mac_pending`。由于 `ops->rx()` / `ops->tx()` / 主循环可能并发访问（分别在不同线程），需使用 mutex 保护。

**TTL 与 RTT 的关系：** `MAC_PENDING_TTL_MS`（5s）仅用于清理未建立 session 的幽灵条目。正常流程中，SYN 到达后 session 在 LAN 侧 <1ms 内完成 accept 并 consume 该条目，WAN 侧同理。5s TTL 足以覆盖极端情况（如主机 CPU 满载导致主循环单次迭代延迟数秒）。若未来支持超长 SYN 重传间隔（>5s），需将 TTL 配置化为可调参数。

#### 3.7.2 函数接口

```c
/* session.h */

/* 注册表操作 */
void session_registry_init(struct session_registry *reg, int max_sessions);
void session_registry_destroy(struct session_registry *reg);

/* Session 分配/释放 */
struct ipacc_session *session_alloc(struct session_registry *reg, struct rate_ctl_cfg *rate_cfg);
void session_free(struct session_registry *reg, struct ipacc_session *sess);

/* Session 查找 */
struct ipacc_session *session_lookup_by_fd(struct session_registry *reg, int fd);
struct ipacc_session *session_lookup_by_tuple(struct session_registry *reg,
                                               uint32_t src_ip, uint16_t src_port,
                                               uint32_t dst_ip, uint16_t dst_port);

/* Session hash 表操作 (封装 hash 插入/删除，避免外部直接操作 reg->hash) */
void session_hash_insert(struct session_registry *reg, struct ipacc_session *sess);
void session_hash_remove(struct session_registry *reg, struct ipacc_session *sess);

/* Session 五元组 hash 表 (用于 O(1) 查找，每个出向分组必查) */
#define SESS_HASH_BUCKETS   4096
#define SESS_CACHE_ENTRIES  3

struct sess_hash_table {
	struct hlist_head  buckets[SESS_HASH_BUCKETS];
	/* 小容量 LRU cache 加速热点流 */
	struct {
		struct ipacc_session *sess;
		uint32_t              src_ip, dst_ip;
		uint16_t              src_port, dst_port;
		int                   lru_age;
	} cache[SESS_CACHE_ENTRIES];
};

static inline uint32_t sess_hash(uint32_t src_ip, uint32_t dst_ip,
                                  uint16_t src_port, uint16_t dst_port)
{
	/* 对称 hash: (A,B) 和 (B,A) 映射到同一 bucket，
	   确保前向和反向分组的 MAC 重写均能查找到 session */
	return (src_ip ^ dst_ip ^ (uint32_t)(src_port ^ dst_port))
	       % SESS_HASH_BUCKETS;
}

/* 超时扫描 (需 ctx 指针以更新 stats.sessions_failed / stats.sessions_timeout) */
void session_timeout_scan(struct ipacc_ctx *ctx,
                          int connect_timeout_ms,
                          int keepalive_timeout_ms);

/* 缓冲操作 */
int  session_buffer_append(struct ipacc_session *sess, int dir,
                           const uint8_t *data, int len);
int  session_buffer_drain(struct ipacc_session *sess, int dir, int fd);
void session_buffer_reset(struct sess_buf *buf);

/* Session epoll 辅助 (需要 ctx 访问 ctx->epoll_fd) */
void session_epoll_mod(struct ipacc_ctx *ctx, struct ipacc_session *sess,
                       int fd, uint32_t events);
```

#### 3.7.3 实现要点

**session_alloc()**：
1. `lkl_mutex_lock(reg->lock)`
2. 若 `reg->count >= reg->max_sessions`，解锁返回 NULL
3. 分配 `struct ipacc_session`，memset 为 0
4. 计算 BDP = `BDP_BYTES(rate_cfg->wan_bandwidth_bps, rate_cfg->wan_rtt_ms)`（见 §3.7.1 宏定义，乘法优先避免 `bandwidth_bps/8` 整数截断误差）
5. 确定缓冲区上限：若 `cfg->tcp.sess_buf_max_mb > 0`，使用 `cfg->tcp.sess_buf_max_mb * 1024 * 1024`；否则自动取 `SESS_BUF_MAX`（32MB）。缓冲区大小 = `(int)clamp_u64(2ULL * BDP, SESS_BUF_MIN, sess_buf_cap)`。使用 `uint64_t` 中间类型避免大 BDP 值（如 1Gbps×1600ms）的整数溢出
6. 一次性分配双向缓冲（`sess->buf[0].data`, `sess->buf[1].data`），各分配缓冲区大小字节
   注意：缓冲区按整条 WAN 链路的全带宽 BDP 计算，而非按 session 均分带宽计算。
   这是有意为之的简化——在高并发时，TCP 拥塞控制自然会将实际占用压低，
   且过大的缓冲区不会造成数据错误（仅多占内存）。若内存受限，通过 `max_sessions`
   限制并发数即可控制总内存，详见 §8 内存预算
7. `list_add_tail(&sess->list, &reg->sessions)`
8. 注：hash 表插入延迟到 proxy_accept() 中 accept + 五元组 + MAC 信息全部填充完毕后调用 `session_hash_insert()` 执行，session_alloc 阶段五元组尚未知
9. `reg->count++; reg->total_created++`
10. `lkl_mutex_unlock(reg->lock)`


**session_lookup_by_tuple()（hot path，每个出向分组的 MAC 头重写必查）**：

并发模型：此函数由 LAN/WAN poll 线程在 TX 路径调用（hot path），与 main 线程的 hash 表修改操作（`session_hash_insert`、`session_free` 中的 `hlist_del`）并发执行。由于本函数会写入 cache（`lru_age` 更新、entry 替换），不能使用读锁（多 reader 并发写 cache 为数据竞争）；因此统一使用互斥锁。仅 2 个 poll 线程竞争，开销可接受。`session_registry.lock` 实现为 `struct lkl_mutex`（互斥锁），而非 rwlock。

实现步骤：
1. `lkl_mutex_lock(reg->lock)`
2. 先在 cache 中查（遍历 SESS_CACHE_ENTRIES，比对五元组）。遍历时对所有有效 entry 的 `lru_age++`（饱和加法，防止溢出回绕）。命中：将该 entry 的 `lru_age` 重置为 0，然后 `lkl_mutex_unlock(reg->lock)` 返回 session
3. cache 未命中则查 hash 表: `hlist_for_each_entry(sess, &reg->hash.buckets[hash(tuple)], hnode)`。若正向(orig_src→orig_dst)未命中，再以反向元组(orig_dst→orig_src)查同一 bucket（hash 对称保证），遍历链表比对五元组，命中则返回
4. 命中后将此条目插入 cache：找到 `lru_age` 最大的 cache entry（或首个空闲 entry），覆盖其内容并设 `lru_age = 0`，返回 session
5. 双向均未命中则不更新 cache，可能为 stale 包
6. `lkl_mutex_unlock(reg->lock)`

**session_hash_insert()**：
1. `lkl_mutex_lock(reg->lock)`
2. 计算 `hash = sess_hash(sess->orig_src_ip, sess->orig_dst_ip, sess->orig_src_port, sess->orig_dst_port)`
3. `hlist_add_head(&sess->hnode, &reg->hash.buckets[hash])`
4. `lkl_mutex_unlock(reg->lock)`

**session_hash_remove()**：
1. `lkl_mutex_lock(reg->lock)`
2. `if (!hlist_unhashed(&sess->hnode)) hlist_del(&sess->hnode)`
3. `lkl_mutex_unlock(reg->lock)`

**session_lookup_by_fd()**：
1. `lkl_mutex_lock(reg->lock)`
2. 遍历 `reg->sessions` 链表，比对 `sess->lan_fd == fd || sess->wan_fd == fd`
3. 命中：`lkl_mutex_unlock(reg->lock)` 后返回 session
4. 未命中（遍历完链表无匹配）：`lkl_mutex_unlock(reg->lock)` 后返回 NULL（记录 WARN 日志）

**session_timeout_scan()**：
	1. `lkl_mutex_lock(reg->lock)`
	2. 遍历链表，`now = lkl_host_ops.time()`
	3. 若 `sess->state == SESS_CONNECTING && now - sess->connect_start > connect_timeout_ms`：加入待清理链表，`reg->total_failed++`，`ctx->stats.sessions_failed++`，`ctx->stats.sessions_timeout++`
	4. 若 `sess->state >= SESS_ESTABLISHED && now - sess->last_activity > keepalive_timeout_ms`：加入待清理链表，`reg->total_failed++`，`ctx->stats.sessions_failed++`，`ctx->stats.sessions_timeout++`
	5. `lkl_mutex_unlock(reg->lock)`
	6. 遍历待清理链表，对每个 session 执行 `proxy_close_session(ctx, sess)`（内部完成 epoll DEL + shutdown + session_free，避免残留 epoll 事件）
		**实现注意：** 步骤 6 遍历 dead_list 时不可使用 `list_for_each_entry_safe`——当 dead_list 仅有一个条目时，`n = list_next_entry(pos, member)` 计算出 `container_of(&dead_list, ...)` 为野指针，导致循环无法终止。正确做法：使用 `while (!list_empty(&dead_list)) { sess = list_first_entry(&dead_list, ...); list_del(&sess->list); proxy_close_session(...); }` 模式，先摘除再处理。

**session_free()**：
	1. `lkl_mutex_lock(reg->lock)`
	2. `if (!hlist_unhashed(&sess->hnode)) hlist_del(&sess->hnode)` (防止未插入 hash 表时崩溃；
		   session_free 已持有 reg->lock，可直接操作 hlist，无需通过 session_hash_remove)
	3. `list_del(&sess->list)`
	4. 从 cache 中清除（遍历 3 entry，匹配则置 NULL）
	   必须在 mutex 持有期间完成，确保 session_lookup_by_tuple()
	   的 mutex 保护下不会命中已释放的 session 指针。
	5. `reg->count--`
	6. `lkl_mutex_unlock(reg->lock)`
	7. close lan_fd, wan_fd（如 > 0）
	8. 释放缓冲区
	9. 释放 session 结构体

**session_epoll_mod()**：
1. 设置 `struct lkl_epoll_event ev = { .events = events, .data.fd = fd };`
2. `lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_MOD, fd, &ev);`

注意：该函数需访问 `ctx->epoll_fd`，因此接受 `struct ipacc_ctx *ctx` 作为第一个参数。信号处理器中可通过全局 `g_ctx` 调用。

**session_buffer_drain()**：
1. 从 `sess->buf[dir]` 读取待发送数据
2. 调用 `lkl_sys_write(fd, buf->data + buf->offset, buf->len)`
3. 若全部写出，重置缓冲 (`offset = 0, len = 0`)
4. 若部分写出，更新 `offset` 和 `len`，保持 EPOLLOUT 监听

**session_buffer_append()**：
1. 若 `buf->len + data_len > buf->cap`：记录 WARN 日志，返回 -1（缓冲区满，对端持续不可写或 BDP 计算偏小）
2. `memcpy(buf->data + buf->offset + buf->len, data, data_len)`
3. `buf->len += data_len`
4. 返回 0

---

### 3.8 WAN 速率控制模块 (rate_ctl.c / rate_ctl.h)

#### 3.8.1 数据结构

```c
/* rate_ctl.h */

/* 速率控制流量类别 */
#define RATE_CTL_CLASS_TCP      0
#define RATE_CTL_CLASS_NON_TCP  1
#define RATE_CTL_CLASS_NUM      2
#define RATE_CTL_DROP          -2   /* RED 丢包返回码 */

/* 发送队列条目 */
struct rate_ctl_entry {
	void       *data;
	int         len;
	int         class;        /* RATE_CTL_CLASS_TCP / RATE_CTL_CLASS_NON_TCP */
	uint64_t    timestamp;    /* 入队时间 */
};

/* 令牌桶 */
struct token_bucket {
	uint64_t    tokens;         /* 当前令牌数 (bytes) */
	uint64_t    rate;           /* 填充速率 (bytes/sec) */
	uint64_t    burst;          /* 最大突发 (bytes)，= rate * burst_factor */
	uint64_t    last_update;    /* 上次更新令牌的时间戳 (ms) */
};

/* RED 状态 */
struct red_state {
	uint64_t    min_th;         /* 最小阈值 (bytes) */
	uint64_t    max_th;         /* 最大阈值 (bytes) */
	double      max_p;          /* 最大丢包概率 (0.0 ~ 1.0) */
	double      avg_qlen;       /* EWMA 平均队列长度 (bytes) */
	double      w_q;            /* EWMA 权重 (典型值 0.002) */
	uint64_t    last_q_update;  /* 上次 avg_qlen 更新时间 (ms)，用于空闲衰减 */
		unsigned short rand_seed[3]; /* nrand48 种子，避免全局 rand() 锁竞争 */
	uint64_t    drop_count;     /* RED 丢包计数 */
	uint64_t    total_enqueued;  /* 总入队包数 */
};

/* 速率控制主结构 */
struct rate_ctl {
	struct token_bucket  tb;
	struct red_state     red;

	/* 输出队列 (环形缓冲区，按字节计容量) */
	struct rate_ctl_entry  *queue;       /* 环形缓冲区 */
	int                    q_head;       /* 出队位置 (环形索引) */
	int                    q_tail;       /* 入队位置 (环形索引) */
	int                    q_count;      /* 当前队列条目数 (用于队列满判断) */
	int                    q_bytes;      /* 当前队列占用 (bytes) */
	int                    q_capacity;   /* 最大队列容量 (entries) */
	int                    q_bytes_max;  /* 最大队列容量 (bytes) = BDP * pct */

	/* TCP 优先调度 */
	int                    tcp_priority;     /* 0/1 */
	double                 min_non_tcp_ratio; /* 0.0 ~ 1.0, 如 0.1 = 10% */
	uint64_t               bytes_sent[2];    /* 各 class 已发字节数 (用于比例计算) */

	/* 并发保护: rate_ctl 被以下线程并发访问:
	   LAN poll 线程 (enqueue 非TCP)、WAN poll 线程 (enqueue TCP)、主线程 (drain) */
	struct lkl_mutex      *lock;

	/* 统计 */
	struct rate_ctl_stats  stats;
};

struct rate_ctl_stats {
	uint64_t  bytes_sent_total;
	uint64_t  pkts_sent_total;
	uint64_t  bytes_sent_tcp;
	uint64_t  pkts_sent_tcp;
	uint64_t  bytes_dropped;      /* RED 丢包字节 */
	uint64_t  pkts_dropped;       /* RED 丢包计数 */
	uint64_t  bytes_queued_max;    /* 队列峰值占用 */
};
```

#### 3.8.2 函数接口

```c
int  rate_ctl_init(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg);
void rate_ctl_destroy(struct rate_ctl *rc);

/* 入队：将分组加入速率控制队列 (调用者负责数据生命周期) */
int  rate_ctl_enqueue(struct rate_ctl *rc, void *pkt, int len, int class, struct ipacc_netio *wan_nio);

/* 出队：从队列取出分组并通过 netio 发出 (由主循环驱动) */
int  rate_ctl_drain(struct rate_ctl *rc, struct ipacc_netio *wan_nio);

/* 运行时更新参数 */
void rate_ctl_update(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg);
```

#### 3.8.3 配置结构

```c
struct rate_ctl_cfg {
	uint64_t  wan_bandwidth_bps;      /* WAN 带宽 (bits/sec) */
	int       wan_rtt_ms;             /* WAN RTT (ms) 用于阈值换算 */
	double    red_min_th_pct;         /* RED 最小阈值 (WAN 带宽百分比, 0~100) */
	double    red_max_th_pct;         /* RED 最大阈值 (WAN 带宽百分比, 0~100) */
	double    red_max_p;              /* RED 最大丢包概率 (0.0~1.0) */
	double    red_w_q;                /* EWMA 权重 (0.001~0.01) */
	int       tcp_priority;           /* TCP 优先发送开关 (0/1) */
	double    min_non_tcp_ratio;      /* 最小非TCP带宽占比 (0.0~1.0) */
	int       burst_factor;           /* 突发因子 (如 2 = 2x rate) */
};
```

#### 3.8.4 初始化

```c
int rate_ctl_init(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg)
{
	memset(rc, 0, sizeof(*rc));

	/* 令牌桶 */
	rc->tb.rate = cfg->wan_bandwidth_bps / 8;    /* bytes/sec */
	rc->tb.burst = rc->tb.rate * cfg->burst_factor;
	rc->tb.tokens = rc->tb.burst;  /* 初始满桶 */
	rc->tb.last_update = lkl_host_ops.time();

	/* RED: 带宽百分比→字节阈值换算 (BDP = bandwidth_bps × RTT_sec / 8) */
	uint64_t bdp = BDP_BYTES(cfg->wan_bandwidth_bps, cfg->wan_rtt_ms);
	rc->red.min_th = bdp * cfg->red_min_th_pct / 100.0;
	rc->red.max_th = bdp * cfg->red_max_th_pct / 100.0;
	rc->red.max_p = cfg->red_max_p;
	rc->red.w_q = cfg->red_w_q;
	rc->red.avg_qlen = 0;
	rc->red.last_q_update = lkl_host_ops.time();
	rc->red.rand_seed[0] = (unsigned short)(lkl_host_ops.time() & 0xFFFF);
	rc->red.rand_seed[1] = (unsigned short)((lkl_host_ops.time() >> 16) & 0xFFFF);
	rc->red.rand_seed[2] = (unsigned short)(((uint64_t)rc ^ (lkl_host_ops.time() >> 32)) & 0xFFFF);
	/* 以上为 nrand48 种子，混合了时间戳低 48 位和指针地址，提供 48-bit 熵 */

	/* 调度 */
	rc->tcp_priority = cfg->tcp_priority;
	rc->min_non_tcp_ratio = cfg->min_non_tcp_ratio;

		/* 队列: 固定容量 2048 entries (无动态扩容，v1.0 简化设计)。
		 * 队列满时触发 tail drop (§3.8.5 步骤 4)，而非动态扩容。
		 * 2048 entries 在 100Mbps 链路上可缓冲约 164ms 的满速流量
		 * (每帧 1500B → ~8333 pps → 2048 entries ≈ 246ms)，足够覆盖延迟尖峰。
		 * 若长时间拥塞导致持续队列溢出，属 RED 预期行为——丢包信号反馈给 TCP 发送方降速。 */
	rc->q_capacity = 2048;
	/* q_bytes_max: BDP * max_th_pct 至少 128KB */
	rc->q_bytes_max = (int)(bdp * cfg->red_max_th_pct / 100.0);
	if (rc->q_bytes_max < 128 * 1024)
		rc->q_bytes_max = 128 * 1024;
	rc->queue = calloc(rc->q_capacity, sizeof(struct rate_ctl_entry));

	/* 并发锁 */
	rc->lock = lkl_mutex_alloc();
	if (!rc->lock) {
		free(rc->queue);
		return -1;
	}

	return rc->queue ? 0 : -1;
}
```

#### 3.8.5 Token Bucket + RED 入队算法

```c
int rate_ctl_enqueue(struct rate_ctl *rc, void *pkt, int len, int class, struct ipacc_netio *wan_nio)
{
	uint64_t now = lkl_host_ops.time();

	lkl_mutex_lock(rc->lock);

	/* 1. 更新令牌桶 */
	rate_ctl_token_update_locked(rc, now);

	/* 2. 若令牌足够且队列为空 → 直接发送 (fast path) */
	if (rc->tb.tokens >= (uint64_t)len && rc->q_count == 0) {
		rc->tb.tokens -= len;
		rc->tb.last_update = now;
		rc->stats.bytes_sent_total += len;
		rc->stats.pkts_sent_total++;
		rc->bytes_sent[class] += len;
		if (class == RATE_CTL_CLASS_TCP) {
			rc->stats.bytes_sent_tcp += len;
			rc->stats.pkts_sent_tcp++;
		}
		lkl_mutex_unlock(rc->lock);
		int tx_ret = ipacc_netio_tx(wan_nio, pkt, len);
		if (tx_ret < 0) {
			/* TX 失败：归还令牌并回滚统计 */
			lkl_mutex_lock(rc->lock);
			rc->tb.tokens += len;
			rc->stats.bytes_sent_total -= len;
			rc->stats.pkts_sent_total--;
			rc->bytes_sent[class] -= len;
			if (class == RATE_CTL_CLASS_TCP) {
				rc->stats.bytes_sent_tcp -= len;
				rc->stats.pkts_sent_tcp--;
			}
			lkl_mutex_unlock(rc->lock);
			return -1;
		}
		return 0;  /* 成功: 与慢速路径 (入队) 返回一致，便于调用者判断 */
	}

		/* 3. RED 空闲衰减：w_q 为 per-packet-arrival 权重 (典型值 0.002)，
		 *    需将空闲时间换算为等效分组数 m，再应用衰减。
		 *    m = idle_sec × link_rate_bytes_per_sec / mean_pkt_size (取 1000 字节)。
		 *    avg_qlen *= (1-w_q)^m ≈ exp(-w_q × m)  (w_q 较小时近似成立) */
		uint64_t idle_ms = now - rc->red.last_q_update;
		if (idle_ms > 0) {
			double idle_pkts = (double)idle_ms * (double)rc->tb.rate / (1000.0 * 1000.0);
			rc->red.avg_qlen *= exp(-rc->red.w_q * idle_pkts);
			if (rc->red.avg_qlen < 1.0)
				rc->red.avg_qlen = 0.0;
		}
	rc->red.last_q_update = now;

	/* 4. 队列满判定: 字节超限 或 条目超限 任一触发 tail drop */
	if (rc->q_bytes + len > rc->q_bytes_max || rc->q_count >= rc->q_capacity) {
		rc->stats.bytes_dropped += len;
		rc->stats.pkts_dropped++;
		rc->red.drop_count++;
		lkl_mutex_unlock(rc->lock);
		return -1;
	}

	/* 5. RED EWMA 更新: 以新队列长度更新平均队列长度 */
	rc->red.avg_qlen = (1.0 - rc->red.w_q) * rc->red.avg_qlen + rc->red.w_q * (double)(rc->q_bytes + len);

	/* 6. RED 概率丢包判定 */
	if (rc->red.avg_qlen >= rc->red.max_th) {
		/* 平均队列超过 max_th → 强制丢包 */
		rc->stats.bytes_dropped += len;
		rc->stats.pkts_dropped++;
		rc->red.drop_count++;
		lkl_mutex_unlock(rc->lock);
		return -1;
	} else if (rc->red.avg_qlen > rc->red.min_th) {
		/* min_th < avg_qlen < max_th → 概率丢包，概率随 avg_qlen 线性增长 */
		double drop_prob = rc->red.max_p *
			(rc->red.avg_qlen - rc->red.min_th) /
			(rc->red.max_th - rc->red.min_th);
		if (drop_prob > 0.0 &&
		    (double)nrand48(rc->red.rand_seed) / 2147483647.0 < drop_prob)  /* nrand48 返回非负 31-bit */ {
			rc->stats.bytes_dropped += len;
			rc->stats.pkts_dropped++;
			rc->red.drop_count++;
			lkl_mutex_unlock(rc->lock);
			return -1;
		}
	}

	/* 7. 入队 (未被 RED 丢弃)。
	 * 注：当前每入队一个分组即 malloc(len)，在锁持有期间执行。
	 * 高速丢包场景下 malloc/free 压力较高。可选优化方案（v1.1）：
	 *   - 预分配内存池 (固定大小 chunks)，减少 malloc/free 抖动
	 *   - 或使用 per-thread 的 ptr ring，直接传递 netio 缓冲区的引用
	 * v1.0 中 malloc 开销可接受，因慢速路径仅在令牌不足时触发，
	 * fast path（令牌充足+队列空）直接 ipacc_netio_tx 无分配。 */
	rc->red.total_enqueued++;
	rc->queue[rc->q_tail] = (struct rate_ctl_entry){
		.data = malloc(len), .len = len, .class = class,
		.timestamp = now,
	};
	memcpy(rc->queue[rc->q_tail].data, pkt, len);
	rc->q_tail = (rc->q_tail + 1) % rc->q_capacity;
	rc->q_count++;
	rc->q_bytes += len;

	if (rc->q_bytes > rc->stats.bytes_queued_max)
		rc->stats.bytes_queued_max = rc->q_bytes;

	lkl_mutex_unlock(rc->lock);
	return 0;
}
```

**并发说明：** `rate_ctl_enqueue()` 由 LAN poll 线程（非TCP 入队）和 WAN poll 线程（TCP 入队）调用，`rate_ctl_drain()` 由主线程调用。所有对 `struct rate_ctl` 的读写均在 `rc->lock` 保护下完成。`rate_ctl_token_update_locked()` 是内部函数，假定调用者已持有锁。

**nrand48 说明：** `nrand48()` 使用 `struct red_state` 中的 thread-local seed（`rand_seed`，`unsigned short[3]`），避免 `rand()` 的全局锁竞争。seed 在 `rate_ctl_init()` 中由时间戳和指针异或初始化。`nrand48` 返回范围 [0, 2^31)，归一化时除以 2147483647.0。

#### 3.8.6 令牌更新

```c
/* 注意：本文档所有时间戳统一使用毫秒。
 * lkl_host_ops.time() 实际返回纳秒，使用时需除以 1,000,000。
 * 文档中简写为 lkl_host_ops.time()，实现时通过 ipacc_time_ms() 包装。
 *
 * static inline uint64_t ipacc_time_ms(void) {
 *     return lkl_host_ops.time() / 1000000ULL;
 * }
 */

/* 内部函数：调用者必须持有 rc->lock */
static void rate_ctl_token_update_locked(struct rate_ctl *rc, uint64_t now)
{
	uint64_t elapsed_ms = now - rc->tb.last_update;

	if (elapsed_ms == 0)
		return;

	/* 新增令牌 = rate (bytes/sec) * elapsed (ms) / 1000。
	 * 注意：当 elapsed_ms 较小使 rate*elapsed_ms/1000==0 时，
	 * 本轮不更新令牌且 last_update 不推进，该段时间的令牌增量
	 * 被累积到下一轮（时间 banking）。整数除法截断的分数部分 (<1 token)
	 * 会在每轮舍去，但该部分对应 <rate/1000 bytes/sec，高带宽场景下可忽略。
	 * 极低带宽 (<8Kbps) 场景可能积累显著误差，但不在 v1.0 目标范围。 */
	uint64_t new_tokens = rc->tb.rate * elapsed_ms / 1000ULL;

	if (new_tokens > 0) {
		rc->tb.tokens += new_tokens;
		if (rc->tb.tokens > rc->tb.burst)
			rc->tb.tokens = rc->tb.burst;
		rc->tb.last_update = now;
	}
	/* else: new_tokens == 0, 精度不足以分配整数令牌，跳过本轮更新 */
}
```

#### 3.8.7 出队（带 TCP 优先调度）

```c
int rate_ctl_drain(struct rate_ctl *rc, struct ipacc_netio *wan_nio)
{
	int sent = 0;
	uint64_t now = lkl_host_ops.time();

	lkl_mutex_lock(rc->lock);

	/* 更新令牌桶 */
	rate_ctl_token_update_locked(rc, now);

	while (rc->q_count > 0 && rc->tb.tokens > 0) {
		int idx = -1;

		if (rc->tcp_priority) {
			idx = rate_ctl_pick_next_locked(rc);
		} else {
			idx = rc->q_head;
		}

		if (idx < 0)
			break;

		struct rate_ctl_entry *ent = &rc->queue[idx];
		if (rc->tb.tokens < (uint64_t)ent->len)
			break;

		/* 快照 entry 字段后释放锁发送。
		 * 锁释放期间并发 enqueue 可能绕回环覆盖此 slot，
		 * 因此先拷贝 data/len 再解锁。 */
		void *tx_data = ent->data;
		int   tx_len  = ent->len;

		lkl_mutex_unlock(rc->lock);
		int ret = ipacc_netio_tx(wan_nio, tx_data, tx_len);
		lkl_mutex_lock(rc->lock);
		if (ret < 0)
			break;

		/* 注意：重新加锁后 ent 可能已被覆盖，
		 * 因此以下更新使用快照值而非 ent->xxx */
		rc->tb.tokens -= tx_len;

		/* 统计 */
		rc->stats.bytes_sent_total += tx_len;
		rc->stats.pkts_sent_total++;
		rc->bytes_sent[ent->class] += tx_len;
		if (ent->class == RATE_CTL_CLASS_TCP) {
			rc->stats.bytes_sent_tcp += tx_len;
			rc->stats.pkts_sent_tcp++;
		}

		free(tx_data);
		rate_ctl_dequeue_at_locked(rc, idx);

		sent++;
	}

	lkl_mutex_unlock(rc->lock);
	return sent;
}
```

**并发：** 由主线程调用，内部获取 rc->lock 保护与 LAN/WAN poll 线程的 enqueue 操作互斥。

**锁持有时间控制：** while 循环中每次发送前快照 entry 的 `data` 和 `len` 字段，释放 `rc->lock`，再调用 `ipacc_netio_tx()`。此设计避免了持有锁期间进行 I/O 操作，同时防止并发 enqueue 绕回环覆盖当前 slot 导致的数据竞态。重新加锁后使用快照值更新令牌桶和统计，不依赖 entry 指针（可能已被覆盖）。

**注意：TCP 优先调度引入 FIFO 重排序。** 当 `rate_ctl_pick_next_locked` 跳过队首的非优先类分组时，`rate_ctl_dequeue_at_locked` 将这些被跳过的分组循环移位至队尾，改变其相对出队顺序。这对非 TCP 流量（如 UDP）通常无害，但如果未来在队列中混入需严格保序的流量类型，需关注此行为。当前设计仅涉及 TCP 和非 TCP 两类，前者对重排序不敏感，后者为尽力而为转发，故可接受。

#### 3.8.8 TCP 优先调度选取

```c
/* 所有以 _locked 结尾的内部函数假定调用者持有 rc->lock */

static int rate_ctl_pick_next_locked(struct rate_ctl *rc)
{
	uint64_t total_bytes = rc->bytes_sent[RATE_CTL_CLASS_TCP] +
	                       rc->bytes_sent[RATE_CTL_CLASS_NON_TCP];
	double non_tcp_ratio = (total_bytes > 0) ?
		(double)rc->bytes_sent[RATE_CTL_CLASS_NON_TCP] / total_bytes : 0.0;

	int count = rc->q_count;
	int idx = rc->q_head;

	/* 若非TCP比例低于最小保留 → 优先发送非TCP */
	if (non_tcp_ratio < rc->min_non_tcp_ratio) {
		for (int i = 0; i < count; i++, idx = (idx + 1) % rc->q_capacity) {
			if (rc->queue[idx].class == RATE_CTL_CLASS_NON_TCP)
				return idx;
		}
	}

	/* 否则优先发送 TCP */
	idx = rc->q_head;
	for (int i = 0; i < count; i++, idx = (idx + 1) % rc->q_capacity) {
		if (rc->queue[idx].class == RATE_CTL_CLASS_TCP)
			return idx;
	}

	/* 无 TCP 条目，发送第一个非TCP (即队首) */
	return (count > 0) ? (int)rc->q_head : -1;
}

/* 仅支持从队首移除，和 drain 的 FIFO/pick_next+compact 模式保持一致。
   当 pick_next 返回非队首位置时，先 compact 该位置前方的空洞再移除。 */
static void rate_ctl_dequeue_at_locked(struct rate_ctl *rc, int idx)
{
	/* 若 idx != q_head，则从 idx 往前的条目需要移动到队尾。
	   实现: 将 [q_head, idx) 范围的条目整体移至队尾，
	   然后推进 q_head。等价于循环移位。
	   由于 drain 每次只移除条目，不处理 idx > q_head 的情况视为 bug。 */
	if (idx != rc->q_head) {
		/* 将 idx 前方各条目依次移到队尾: 逐个 dequeue/enqueue 保持顺序 */
		int n = (idx - rc->q_head + rc->q_capacity) % rc->q_capacity;
		for (int i = 0; i < n; i++) {
			struct rate_ctl_entry *src = &rc->queue[rc->q_head];
			rc->queue[rc->q_tail] = *src;
			rc->q_tail = (rc->q_tail + 1) % rc->q_capacity;
			memset(src, 0, sizeof(*src));
			rc->q_head = (rc->q_head + 1) % rc->q_capacity;
		}
		/* 此时 idx == q_head */
	}

	/* 从队首移除 */
	struct rate_ctl_entry *ent = &rc->queue[rc->q_head];
	rc->q_bytes -= ent->len;
	rc->q_count--;
	memset(ent, 0, sizeof(*ent));
	rc->q_head = (rc->q_head + 1) % rc->q_capacity;
}
```

#### 3.8.9 rate_ctl_destroy 与 rate_ctl_update

```c
void rate_ctl_destroy(struct rate_ctl *rc)
{
	if (rc->queue) {
		/* 释放队列中残留的条目数据 */
		for (int i = 0; i < rc->q_capacity; i++) {
			free(rc->queue[i].data);
		}
		free(rc->queue);
		rc->queue = NULL;
	}
	if (rc->lock) {
		lkl_mutex_free(rc->lock);
		rc->lock = NULL;
	}
	memset(rc, 0, sizeof(*rc));
}

void rate_ctl_update(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg)
{
	lkl_mutex_lock(rc->lock);

	/* 令牌桶参数 (可能需要重置令牌) */
	rc->tb.rate = cfg->wan_bandwidth_bps / 8;
	rc->tb.burst = rc->tb.rate * cfg->burst_factor;
	if (rc->tb.tokens > rc->tb.burst)
		rc->tb.tokens = rc->tb.burst;

	/* RED 参数 */
	uint64_t bdp = BDP_BYTES(cfg->wan_bandwidth_bps, cfg->wan_rtt_ms);
	rc->red.min_th = bdp * cfg->red_min_th_pct / 100.0;
	rc->red.max_th = bdp * cfg->red_max_th_pct / 100.0;
	rc->red.max_p = cfg->red_max_p;
	rc->red.w_q = cfg->red_w_q;

	rc->q_bytes_max = (int)(bdp * cfg->red_max_th_pct / 100.0);
	if (rc->q_bytes_max < 128 * 1024)
		rc->q_bytes_max = 128 * 1024;

	/* 调度参数 */
	rc->tcp_priority = cfg->tcp_priority;
	rc->min_non_tcp_ratio = cfg->min_non_tcp_ratio;

	lkl_mutex_unlock(rc->lock);
}
```

**`ipacc_netio_tx` 调用模型：** `rate_ctl_drain()` 在调用 `ipacc_netio_tx()` 前释放 `rc->lock`，发送完成后重新获取。因此 `ipacc_netio_tx` 可以是阻塞操作，不会阻塞 rate_ctl 的并发访问。`rate_ctl_enqueue()` 的 fast path 同样释放 `rc->lock` 后再调用 `ipacc_netio_tx()`（持有 `nio->tx_lock` 替代）。

#### 3.8.10 MAC 头重写

非 TCP 转发和 rate_ctl 发出的 TCP 出向帧需重写 MAC 头。TCP 出向帧的 L2 头由 LKL 内核 virtio netdev TX 路径自动填充，内容为 LKL 生成的 MAC（不正确）。

MAC 重写实际在 netio 适配层 TX 路径中完成（见 §3.1.6 `ops->tx()`），在帧进入 rate_ctl 前即已修正为 `orig_smac/orig_dmac`。`rate_ctl_drain()` 发出的是已带有正确 MAC 头的帧。非 TCP 转发帧（经 netio 适配层内联转发）本身保留原始 MAC，无需额外处理。VLAN 帧需保留原始 802.1Q/802.1ad 标签（见 D-Q4）。

```
无 VLAN 帧格式:
[14 bytes Ethernet header]
  [6 bytes dst MAC]  ← 填入 sess->orig_dmac
  [6 bytes src MAC]  ← 填入 sess->orig_smac
  [2 bytes ethertype]
[IP header + TCP header + payload]

有 VLAN 帧格式 (保留原始 VLAN 标签):
[18 bytes Ethernet header]
  [6 bytes dst MAC]  ← 填入 sess->orig_dmac
  [6 bytes src MAC]  ← 填入 sess->orig_smac
  [4 bytes VLAN tag] ← 保留原始 TPID+TCI (classify 时记录的 vlan_tpid + vlan_tci)
[IP header + TCP header + payload]
```

VLAN 处理规则：
- 原始帧无 VLAN → 出向帧不插入 VLAN（正常 14 字节以太网头）
- 原始帧有 VLAN → 出向帧插入相同 VLAN 标签（18 字节以太网头），TPID 和 TCI 均保留
- TPID 保留原则：原始帧 TPID (0x8100 for 802.1Q, 0x88a8 for 802.1ad) 原样回填，确保 QinQ 场景下内外层标签类型不变

此 MAC 重写由适配层 `adapter_tx()` 在调用 `rate_ctl_enqueue()` 之前统一处理：从 iov 重组 L2 帧后，通过 `session_lookup_by_tuple()`（hash + cache）查找对应 session，重写 sMAC/dMAC 并根据 session 中记录的 `has_vlan` 标志决定是否插入 VLAN 头。经 `ipacc_netio_tx()` 发出的帧已携带正确的 L2 头，`ipacc_netio_tx()` 本身不执行 MAC 重写逻辑。

**NULL 处理：** `session_lookup_by_tuple()` 在 session 已关闭（stale 分组）时返回 NULL。此情况下 `adapter_tx()` 丢弃该出向分组并递增 `ctx->stats.tx_stale_drop` 计数器。这是正常边界情况（session 在分组仍在 TX queue 中时被关闭），不应记录 WARN 日志。

---

### 3.9 配置管理 (config.c / config.h)

#### 3.9.1 配置结构体

```c
/* config.h */

struct ipacc_cfg_log {
	int   level;          /* LOG_DEBUG=0, LOG_INFO, LOG_WARN, LOG_ERR */
	char  path[256];      /* 空字符串 = stderr */
};

struct ipacc_cfg_net {
	char   lan_ifname[IFNAMSIZ];    /* LAN 物理接口名 */
	char   wan_ifname[IFNAMSIZ];    /* WAN 物理接口名 */
	int    io_mode;                 /* 0=netmap, 1=rawsock */
	int    wan_mtu;                 /* WAN MTU (0=自动) */
};

struct ipacc_cfg_tcp {
	int     max_sessions;           /* 最大并发 session 数 (默认 4096) */
	char    cc_algo[16];            /* 拥塞控制算法 ("bbr") */
	int     connect_timeout_ms;     /* 连接建立超时 (ms), 默认 30000 */
	int     keepalive_timeout_ms;   /* keepalive 超时 (ms), 默认 120000 */
	int     keepalive_idle;         /* keepalive 空闲 (s), 默认 60 */
	int     keepalive_intvl;        /* keepalive 间隔 (s), 默认 10 */
	int     keepalive_probes;       /* keepalive 探测次数, 默认 3 */
	int     scps_tp;                /* SCPS-TP Option 20 开关 */
	int     sess_buf_max_mb;        /* 每 session 最大 socket 缓冲区 (MB), 0=自动 */
	int     listen_port;            /* 限定代理目标端口, 0=全端口 */
};

struct ipacc_cfg {
	struct ipacc_cfg_log    log;
	struct ipacc_cfg_net    net;
	struct ipacc_cfg_tcp    tcp;
	struct rate_ctl_cfg     rate;
	uint64_t                lkl_memory_mb;   /* LKL 内存大小 (MB), 默认 64 */
	int                     test_mode;       /* 测试模式开关 */
	char                    config_file[256]; /* 配置文件路径 */
};
```

#### 3.9.2 命令行参数

```
用法: ipacc-ng [OPTIONS]

必选:
  --lan <ifname>          LAN 物理接口名
  --wan <ifname>          WAN 物理接口名
  --wan-bandwidth <Mbps>  WAN 带宽 (Mbps, 支持小数，如 50.5)
  --wan-rtt <ms>          WAN RTT (ms)

可选:
  --config <file>         配置文件路径 (默认: /etc/ipacc-ng.conf)
  --max-sessions <n>      最大并发 session 数 (默认: 4096)
  --cc-algo <algo>        拥塞控制算法 (默认: bbr)
  --connect-timeout <ms>  连接建立超时 ms (默认: 30000)
  --keepalive-timeout <ms> keepalive 超时 ms (默认: 120000)
  --keepalive-time <s>    TCP keepalive 空闲时间 (默认: 60)
  --keepalive-intvl <s>   keepalive 探测间隔 (默认: 10)
  --keepalive-cnt <n>     keepalive 探测次数 (默认: 3)
  --sess-buf-max <mb>     每 session 最大缓冲区 MB (默认: 32, 0=自动)
  --listen-port <port>    限定代理目标端口 (默认: 0=全端口)
                        配对网关的 --listen-port 须保持一致。若 gw1 过滤部分端口
                        而 gw2 全端口接受，非目标端口 TCP 将被 gw1 作为非 TCP
                        L2 转发至 WAN，到达 gw2 后又被其 tcp_hook 拦截进入代理
                        （无 SCPS-TP 优化），导致非对称代理行为。
  --wan-mtu <bytes>       WAN MTU (默认: 0 = 自动探测)
  --io-mode <mode>        接入方式: netmap|rawsock (默认: netmap, 不可用时回退)
  --lkl-memory <mb>       LKL 内核内存 (默认: 64)
  --scps-tp <0|1>         SCPS-TP Option 20 开关 (默认: 1)
  --red-min-th <pct>      RED 最小阈值 (WAN带宽%), 默认: 50
  --red-max-th <pct>      RED 最大阈值 (WAN带宽%), 默认: 90
  --red-max-p <pct>       RED 最大丢包概率 (%), 默认: 10
  --red-w-q <w>           RED EWMA 权重 (默认: 0.002)
  --burst-factor <n>       Token Bucket 突发因子 (默认: 2)
  --tcp-priority <0|1>    TCP 优先发送 (默认: 0)
  --min-non-tcp-ratio <pct> 最小非TCP带宽占比 (%), 默认: 10
  --log-level <level>     日志级别: debug|info|warn|err (默认: info)
  --log-file <path>       日志文件路径 (默认: stderr)
  --test-mode             测试模式 (无需物理网卡)
  -h, --help              打印帮助
```

#### 3.9.3 配置文件格式

key=value 格式，以 `#` 开头为注释。键名与命令行参数对应 `--name` → `name`：

```
# /etc/ipacc-ng.conf 示例
lan = eth0
wan = eth1
wan_bandwidth = 100
wan_rtt = 500
max_sessions = 8192
cc_algo = bbr
scps_tp = 1
sess_buf_max = 32
listen_port = 0
keepalive_time = 60
keepalive_intvl = 10
keepalive_cnt = 3
red_min_th = 50
red_max_th = 90
red_max_p = 10
red_w_q = 0.002
burst_factor = 2
tcp_priority = 0
min_non_tcp_ratio = 10
log_level = info
```

解析优先级：命令行参数覆盖配置文件值。

**命令行/配置文件键名到结构体字段映射：**

| 命令行 (`--xxx`) | 配置文件键 | 结构体字段 | 类型/单位 |
|------|------|------|------|
| `--wan-bandwidth` | `wan_bandwidth` | `rate.wan_bandwidth_bps` | uint64_t, 输入 Mbps → ×1,000,000 转 bps |
| `--wan-rtt` | `wan_rtt` | `rate.wan_rtt_ms` | int, 毫秒 |
| `--max-sessions` | `max_sessions` | `tcp.max_sessions` | int |
| `--red-min-th` | `red_min_th` | `rate.red_min_th_pct` | double, 百分比 0~100 |
| `--red-max-th` | `red_max_th` | `rate.red_max_th_pct` | double, 百分比 0~100 |
| `--red-max-p` | `red_max_p` | `rate.red_max_p` | double, 百分比 0~100 → ÷100 转概率 |
| `--red-w-q` | `red_w_q` | `rate.red_w_q` | double, EWMA 权重 0.001~0.01 |
| `--burst-factor` | `burst_factor` | `rate.burst_factor` | int, ≥1 |
| `--min-non-tcp-ratio` | `min_non_tcp_ratio` | `rate.min_non_tcp_ratio` | double, 百分比 0~100 → ÷100 转比率 |

命令行参数使用连字符（`--wan-bandwidth`），配置文件中对应键名使用下划线（`wan_bandwidth`），解析时自动转换。

> **注意：** 上表仅列出涉及类型/单位转换的关键映射项。全部配置项列表见 §3.9.2 命令行参数和 §3.9.3 配置文件示例。

#### 3.9.3b 安全解析

所有数值型配置值的解析均使用安全解析器（`parse_int()` / `parse_double()`），而非不提供错误检测的 `atoi()` / `atof()`。安全解析器使用 `strtol()` / `strtod()` 并检查：
- 字符串是否被完整消费（尾随非空白字符导致解析失败）
- `errno == ERANGE` 以检测溢出/下溢
- 解析失败时输出错误信息指明配置文件行号及非法值

`--wan-bandwidth` 支持小数输入（如 `50.5`），内部使用 `parse_double()` 解析后乘以 `1000000.0` 转换为 bps。此项和 `--wan-rtt`、`--max-sessions` 均使用安全解析器。

#### 3.9.4 函数接口

```c
int ipacc_cfg_parse(struct ipacc_cfg *cfg, int argc, char **argv);
int ipacc_cfg_load_file(struct ipacc_cfg *cfg, const char *path);
int ipacc_cfg_validate(const struct ipacc_cfg *cfg);  /* 返回 0 = 有效 */
```

`ipacc_cfg_validate()` 验证规则：
1. `net.lan_ifname` 非空，`net.wan_ifname` 非空，两者不能相同
2. `rate.wan_bandwidth_bps` > 0
3. `rate.wan_rtt_ms` > 0 且 ≤ 10000（RTT 范围 1ms ~ 10000ms）
4. `tcp.max_sessions` >= 1
5. `tcp.sess_buf_max_mb` == 0 或 >= 64KB（0.064MB）。0=自动计算 min(32MB, 2×BDP)
6. `tcp.listen_port` 在 0 ~ 65535 范围
7. `rate.red_min_th_pct` > 0 且 < `rate.red_max_th_pct`
8. `rate.red_max_p` 在 [0.0, 1.0] 范围
9. `rate.red_w_q` 在 [0.001, 0.01] 范围（EWMA 权重典型范围）
10. `rate.min_non_tcp_ratio` 在 [0.0, 1.0] 范围
11. `rate.burst_factor` >= 1
12. `tcp.connect_timeout_ms` < `tcp.keepalive_timeout_ms`
13. `tcp.cc_algo` 为 "bbr" 或 "cubic"（注意：实际可用算法取决于 LKL 内核编译配置，此验证仅检查已知算法名）
14. `net.io_mode` 为 0 (netmap) 或 1 (rawsock)
15. `tcp.scps_tp` 为 0 或 1
16. `rate.tcp_priority` 为 0 或 1
17. `tcp.keepalive_idle` > 0, `tcp.keepalive_intvl` > 0, `tcp.keepalive_probes` > 0
18. `lkl_memory_mb` >= 16（LKL 内核最小内存需求）
19. 测试模式下不强制要求物理网卡存在

---

### 3.10 日志模块 (log.c / log.h)

```c
/* log.h */

#define LOG_DEBUG  0
#define LOG_INFO   1
#define LOG_WARN   2
#define LOG_ERR    3

void ipacc_log_init(int level, const char *path);

/* 日志宏 */
#define ipacc_log(level, fmt, ...) \
	_ipacc_log(level, __FILE__, __LINE__, fmt, ##__VA_ARGS__)

void _ipacc_log(int level, const char *file, int line,
                const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));
```

日志格式：
```
2026-05-13T10:30:45.123 [INFO] lkl_proxy.c:234: new session: host1=10.0.1.5:45678 → host2=10.0.2.8:80
```

- 时间戳精确到毫秒
- 级别用 `[DEBUG]`/`[INFO]`/`[WARN]`/`[ERR]`
- 包含源文件名:行号
- ERR 级别消息额外输出到 stderr（即使日志输出到文件）

---

### 3.11 统计模块 (stats.c / stats.h)

```c
/* stats.h */

struct ipacc_stats {
	/* Session 统计 */
	uint64_t  sessions_active;       /* 当前活跃 session 数，ipacc_stats_dump() 直接读取 ctx->sessions.count */
	uint64_t  sessions_total;        /* 历史总数，ipacc_stats_dump() 直接读取 ctx->sessions.total_created */
	uint64_t  sessions_failed;       /* 连接失败 */
	uint64_t  sessions_timeout;      /* 超时关闭 */

	/* 流量统计 */
	uint64_t  bytes_tcp_lan2wan;  /* ipacc_stats_dump() 聚合所有 session 的 bytes_lan2wan */
	uint64_t  bytes_tcp_wan2lan;  /* ipacc_stats_dump() 聚合所有 session 的 bytes_wan2lan */
	uint64_t  bytes_non_tcp_lan2wan;
	uint64_t  bytes_non_tcp_wan2lan;

	/* TCP 代理统计 */
	uint64_t  syn_received_lan;      /* LAN 侧收到 SYN */
	uint64_t  syn_received_wan;      /* WAN 侧收到 SYN */
	uint64_t  sessions_established;  /* 成功建立 */

	/* SCPS-TP 统计 */
	uint64_t  scps_tp_negotiated;    /* Option 20 协商成功 */
	uint64_t  scps_tp_fallback;      /* 协商失败回退标准 TCP */
	uint64_t  tx_stale_drop;         /* TX 路径 session 已关闭导致的丢包 */
	uint64_t  mac_pending_overflow;  /* MAC pending 表满导致的 SYN 丢弃 */
};

void ipacc_stats_dump(struct ipacc_ctx *ctx);
```

输出格式（SIGUSR1 触发）：
```
=== ipacc-ng Statistics ===
Uptime: 13d 05:23:11
Active Sessions: 247 / 4096 (max)
Total Sessions:   52341
Failed Sessions:  182 (timeout: 73, connect: 109)
Bytes TCP:    LAN→WAN: 1.23 TB  WAN→LAN: 892.41 GB
Bytes NON-TCP: LAN→WAN: 12.34 GB  WAN→LAN: 8.21 GB
WAN Rate Control:
  Sent:        Pkts: 18234012  Bytes: 1.87 TB
  Dropped:     Pkts: 14823 (0.08%)
  Max Q Depth: 342
  TCP Priority: OFF
SCPS-TP:   negotiated: 52341  fallback: 0
MAC Pending: overflows: 0  stale_drops: 3
===========================
```

---

### 3.12 SCPS-TP Option 20 userspace 头文件

`tools/lkl/include/lkl/linux/tcp_scps_tp.h`:

```c
#ifndef _LKL_LINUX_TCP_SCPS_TP_H
#define _LKL_LINUX_TCP_SCPS_TP_H

/* SCPS-TP TCP Option kind */
#define TCPOPT_SCPS_TP  20

/* setsockopt / getsockopt */
#define TCP_SCPS_TP_OPT   30   /* int: 启用/禁用 */
#define TCP_SCPS_TP_CAPS  31   /* uint32_t: 读取协商后能力位 */

/* Capability 位定义 */
#define SCPS_TP_CAP_LARGE_WINDOW   (1 << 0)
#define SCPS_TP_CAP_SACK           (1 << 1)
#define SCPS_TP_CAP_TIMESTAMPS     (1 << 2)
#define SCPS_TP_CAP_RESERVED_3     (1 << 3)
/* ... 更多位定义 */

#endif /* _LKL_LINUX_TCP_SCPS_TP_H */
```

---

## 4. WAN Socket 优化详细配置

### 4.1 优化参数设置函数

> **注意：** 以下代码中使用的 socket option 常量（`TCP_CONG_CTRL`、`TCP_RETRANS_RETRIES`、`TCP_WINDOW_CLAMP` 等）为设计参考，实际实现的可用性和命名取决于 LKL 内核版本。编码前需查询 LKL 内核 `include/uapi/linux/tcp.h` 确认具体支持的选项。不可用的选项应在编译期或运行期降级处理。

```c
static int wan_socket_setup(int fd, struct ipacc_ctx *ctx)
{
	int on = 1;
	uint64_t bdp;   /* Bandwidth-Delay Product */
	int buf_size;

	/* 1. 拥塞控制 → 使用配置的算法 (默认 BBR) */
	lkl_sys_setsockopt(fd, SOL_TCP, TCP_CONGESTION,
	                   ctx->cfg.tcp.cc_algo, strlen(ctx->cfg.tcp.cc_algo) + 1);

	/* 2. 计算 BDP = bandwidth_bps × RTT_sec / 8 */
	bdp = BDP_BYTES(ctx->cfg.rate.wan_bandwidth_bps, ctx->cfg.rate.wan_rtt_ms);

	/* 3. 设置 socket 缓冲区 (2 × BDP，取整数 MB 对齐) */
	buf_size = (int)(bdp * 2);
	/* 限制在合理范围：64KB ~ 32MB */
	if (buf_size < 65536) buf_size = 65536;
	if (buf_size > 32 * 1024 * 1024) buf_size = 32 * 1024 * 1024;

	lkl_sys_setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_size, sizeof(buf_size));
	lkl_sys_setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_size, sizeof(buf_size));

	/* 注意：Linux 内核将 SO_SNDBUF/SO_RCVBUF 的值在内部加倍 (为 sk_buff
	 * 等结构预留空间)。设置 2×BDP 实际获得 ~4×BDP 的内核缓冲区。
	 * 此行为是 Linux 内核的长期惯例，不会导致数据错误（仅多占内存）。
	 * 内存预算 (§8) 中按 2×BDP 计算 userspace 缓冲区，内核 socket
	 * 缓冲区的额外消耗由 LKL 内核内存池覆盖，不计入 userspace 预算。 */

	/* 4. SACK */
	lkl_sys_setsockopt(fd, SOL_TCP, TCP_SACK, &on, sizeof(on));

	/* 5. Window Scaling 由内核默认启用，不显式设置 TCP_WINDOW_CLAMP */

	/* 6. Timestamps */
	lkl_sys_setsockopt(fd, SOL_TCP, TCP_TIMESTAMP, &on, sizeof(on));

	/* 7. 禁用 Nagle */
	lkl_sys_setsockopt(fd, SOL_TCP, TCP_NODELAY, &on, sizeof(on));

		/* 8. 空闲后保持拥塞窗口：通过 LKL 内核启动参数
		 *    tcp_slow_start_after_idle=0 全局禁用空闲后慢启动复位
		 *   （Linux 3.13+ 内核支持）。cmdline 在 main() 初始化阶段
		 *    传入 lkl_start_kernel()，见 §3.1.3 步骤 6。 */

	/* 9. Keepalive */
	int keepalive_idle = ctx->cfg.tcp.keepalive_idle;
	int keepalive_intvl = ctx->cfg.tcp.keepalive_intvl;
	int keepalive_probes = ctx->cfg.tcp.keepalive_probes;
	lkl_sys_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
	lkl_sys_setsockopt(fd, SOL_TCP, TCP_KEEPIDLE, &keepalive_idle, sizeof(keepalive_idle));
	lkl_sys_setsockopt(fd, SOL_TCP, TCP_KEEPINTVL, &keepalive_intvl, sizeof(keepalive_intvl));
	lkl_sys_setsockopt(fd, SOL_TCP, TCP_KEEPCNT, &keepalive_probes, sizeof(keepalive_probes));
	/* keepalive 调优：默认 60s idle + 3×10s probes = 90s 总检测时间。
	 * 短 RTT (<200ms) 时可选缩短 idle 以更快检测死连接；
	 * 长 RTT (>1000ms) 时应适当增加 idle (≥120s) 避免误判超时。
	 * 详见 D-Q10 (§14)。 */

	/* 10. 长丢包恢复 */
	int retries = 15;  /* 比默认 5 更高 */
	lkl_sys_setsockopt(fd, SOL_TCP, TCP_RETRANS_RETRIES, &retries, sizeof(retries));

	/* 11. SCPS-TP Option 20 */
	if (ctx->cfg.tcp.scps_tp) {
		lkl_sys_setsockopt(fd, SOL_TCP, TCP_SCPS_TP_OPT, &on, sizeof(on));
	}

	/* 12. PMTU 探测 */
	int mtu_probe = 2;  /* IP_PMTUDISC_PROBE */
	lkl_sys_setsockopt(fd, SOL_IP, IP_MTU_DISCOVER, &mtu_probe, sizeof(mtu_probe));

	/* 13. 小包合并：relay 中使用 TCP_CORK 聚合多次 write，减少 WAN 链路小包。
	 *     机制：proxy_relay 写入数据前 setsockopt(TCP_CORK, 1)，多次 write 后
	 *     setsockopt(TCP_CORK, 0) 一次性发出。CORK 优先级高于 NODELAY，
	 *     Nagle 已禁用避免 ACK 等待延迟，CORK 主动批量发送，二者不冲突。
	 *     依赖：TCP_CORK 需 LKL 内核支持 (Linux 2.2+，通过 SOL_TCP=6 实现)，
	 *     LKL 基于 6.x 内核，确认可用。
	 *     见 §3.6.9 proxy_relay 详细实现。 */

	return 0;
}
```

---

## 5. 内核 Patch 规格

### 5.1 文件修改清单

| 文件 | 修改类型 | 修改内容 |
|------|---------|---------|
| `include/net/tcp.h` | 宏定义 | `#define TCPOPT_SCPS_TP 20` |
| `include/linux/tcp.h` | 结构体扩展 | `struct tcp_sock` 增加 `scps_tp_caps` 字段；添加 `TCP_SCPS_TP_OPT`/`TCP_SCPS_TP_CAPS` 常量 |
| `net/ipv4/tcp_input.c` | 解析路径 | SYN/SYN-ACK option 解析路径处理 kind=20 |
| `net/ipv4/tcp_output.c` | 构造路径 | SYN/SYN-ACK option 构造路径插入 kind=20 |
| `net/ipv4/tcp.c` | sockopt | setsockopt/getsockopt 处理 |
| `net/ipv4/sysctl_net_ipv4.c` | sysctl | 添加 `tcp_scps_tp` sysctl |
| `net/ipv4/inet_hashtables.c` | 监听查找 | `__inet_lookup()` 增加 `INADDR_ANY:0` + `IP_TRANSPARENT` 通配端口监听查找 |
| `net/core/dev.c` | hook 注册 | `tcp_hook_register_dev()`/`tcp_hook_unregister_dev()` + `__netif_receive_skb_core()` 调用点，使用全局链表 |
| `arch/lkl/kernel/syscalls.c` | syscall 新增 | 新增 `sys_tcp_hook_register` / `sys_tcp_hook_unregister` syscall |
| `arch/lkl/drivers/net/fd_netdev.c` | 新增文件 | 实现 `lkl_netdev_fd_create()`，基于已有 fd 创建 netdev（用于测试模式） |
| `arch/lkl/drivers/net/tap_netdev.c` 或复用现有 LKL TAP | 新增/复用 | 实现 `lkl_netdev_tap_create()`，创建 TAP 虚拟接口（用于测试模式 LAN 侧） |

### 5.2 Option 20 格式

Option 20 为 4 字节 TLV：

```
Byte 0: Kind  = 20
Byte 1: Length = 4  (包含 Kind + Length + Capabilities 的完整长度)
Byte 2-3: Capabilities (16-bit 位图，网络字节序)
```

即：`[20] [4] [Capabilities_hi] [Capabilities_lo]`，共 4 字节。

Capabilities 字段：16 位位图，v1.0 使用低 4 位。

### 5.3 SYN 协商流程

```
Active opener (SYN):      Passive opener (SYN-ACK):
  offer_caps = local_caps    received_caps
  SYN(kind=20, caps=X) ──→  negotiated = X & local_caps
                             SYN-ACK(kind=20, caps=negotiated)
                            ←──
  received_caps
  negotiated = X & received_caps
```

### 5.4 inet_hashtables.c 通配端口查找

在 `__inet_lookup()` 函数中，正常精确匹配失败后，在 `#ifdef CONFIG_IP_TRANSPARENT_PROXY` 保护下：

1. 检查收到的 skb 是否为 TCP SYN
2. 遍历 listening_hash，查找 `inet_sport == 0`（通配端口）且 `inet_rcv_saddr == INADDR_ANY` 且 `inet_transparent == 1` 的 socket
3. 命中后以原始（dst_IP, dst_port）创建 established socket
4. `SO_BINDTODEVICE` 约束：仅命中绑定匹配 netdev 的监听 socket

### 5.5 net/core/dev.c tcp_hook 注册

```c
/* 在 net/core/dev.c 增加 */

#ifdef CONFIG_LKL_TCP_PROXY

struct tcp_hook_entry {
	struct list_head list;
	struct net_device *dev;
	int hook_type;
};

static LIST_HEAD(tcp_hook_list);
static DEFINE_SPINLOCK(tcp_hook_lock);

int tcp_hook_register_dev(struct net_device *dev, int hook_type)
{
	struct tcp_hook_entry *entry;
	entry = kmalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return -ENOMEM;
	entry->dev = dev;
	entry->hook_type = hook_type;
	dev_hold(dev);  /* 持有引用：hook entry 存储 dev 指针，需防止设备被释放 */ 
	spin_lock(&tcp_hook_lock);
	list_add_tail(&entry->list, &tcp_hook_list);
	spin_unlock(&tcp_hook_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(tcp_hook_register_dev);

int tcp_hook_unregister_dev(struct net_device *dev, int hook_type)
{
	struct tcp_hook_entry *entry;
	spin_lock(&tcp_hook_lock);
	list_for_each_entry(entry, &tcp_hook_list, list) {
		if (entry->dev == dev && entry->hook_type == hook_type) {
			list_del(&entry->list);
			spin_unlock(&tcp_hook_lock);
			dev_put(dev);  /* 释放 tcp_hook_register_dev 持有的引用 */
			kfree(entry);
			return 0;
		}
	}
	spin_unlock(&tcp_hook_lock);
	return -ENOENT;
}
EXPORT_SYMBOL_GPL(tcp_hook_unregister_dev);

static bool tcp_hook_match(struct net_device *dev)
{
	struct tcp_hook_entry *entry;
	bool found = false;

	spin_lock(&tcp_hook_lock);
	list_for_each_entry(entry, &tcp_hook_list, list) {
		if (entry->dev == dev) {
			found = true;
			break;
		}
	}
	spin_unlock(&tcp_hook_lock);
	return found;
}

#endif /* CONFIG_LKL_TCP_PROXY */
```

在 `__netif_receive_skb_core()` 中增加：

```c
#ifdef CONFIG_LKL_TCP_PROXY
	if (skb->protocol == htons(ETH_P_IP) &&
	    ip_hdr(skb)->protocol == IPPROTO_TCP &&
	    tcp_hook_match(skb->dev)) {
		skb->pkt_type = PACKET_HOST;
	}
#endif
```

### 5.6 Kconfig 新增项

在 `net/ipv4/Kconfig` 增加：

```
config TCP_SCPS_TP
	bool "SCPS-TP TCP Option 20 support"
	default n
	help
	  Enable SCPS-TP (Space Communications Protocol Standards —
	  Transport Protocol) TCP Option 20 support for capability
	  negotiation over high-latency WAN links.

config IP_TRANSPARENT_PROXY
	bool "Wildcard port listen lookup for transparent proxy"
	default n
	help
	  Enable wildcard port (INADDR_ANY:0) TCP listen socket lookup
	  for transparent proxy gateways. This allows a single listen
	  socket with IP_TRANSPARENT to accept connections on any port.

config LKL_FD_NETDEV
	bool "FD-based netdev for test mode"
	default n
	help
	  Create a netdev backed by an existing file descriptor
	  (socketpair / pipe) for test mode without physical NICs.

config LKL_TCP_PROXY
	bool "LKL TCP proxy hook support"
	default n
	help
	  Enable L2 TCP packet interception hooks on netdev RX path
	  for LKL-based transparent TCP proxies.
```

---

## 6. 测试模式设计

### 6.1 测试模式架构

```
 ┌─────────────┐       ┌──────────────┐       ┌──────────────┐       ┌─────────────┐
 │ Test Client │       │  gw1 (ipacc) │       │  gw2 (ipacc) │       │ Test Server │
 │ (iperf3)    │       │              │       │              │       │ (iperf3)    │
 │             │       │ LAN ── WAN   │       │ WAN ── LAN   │       │             │
 │  tap0       │◄─────►│ netdev  netdev│◄─────►│  netdev netdev│◄─────►│ tap1        │
 └─────────────┘  fd   └──────────────┘  fd   └──────────────┘  fd   └─────────────┘
                        pair (pipe/socketpair)
```

### 6.2 测试模式配置

测试模式通过 `--test-mode` 命令行参数启用（配置结构中的 `ipacc_cfg.test_mode` 字段，见 §3.9.1）。启用后：
- 不打开物理网卡，改用 TAP + socketpair 虚拟链路
- LAN/WAN 接口名参数可省略，使用自动生成的虚拟接口（如 "ipacc-test-lan0", "ipacc-test-wan0"）。SO_BINDTODEVICE 绑定时使用这些虚拟接口名而非被省略的物理接口名
- 多个实例通过不同 socketpair fd 和 TAP 设备名隔离

### 6.3 测试模式实现

当 `--test-mode` 指定时：
- 不打开物理网卡
- LAN 侧使用 TAP 设备：`lkl_netdev_tap_create()`
- WAN 侧使用 pipe pair 或 socketpair 连接到另一个 ipacc-ng 实例
- 支持单机运行多对实例：通过不同命名空间（TAP 名、pipe 路径）隔离

```c
/* lkl_netdev_fd_create(fd_rx, fd_tx) — 基于已有 fd 创建 netdev。
 * fd_rx 用于 RX (LKL poll 线程从中读取)，fd_tx 用于 TX (LKL 向其中写入)。
 * 对于 socketpair 双向 fd，rx_fd == tx_fd (同 fd 可读可写)。
 * 该函数实现在新增的内核文件 arch/lkl/drivers/net/fd_netdev.c 中。
 * 返回值: 成功返回 struct lkl_netdev *，失败返回 NULL。 */

/* 测试模式初始化 */
static int test_mode_setup(struct ipacc_ctx *ctx)
{
	/* LAN 侧: 创建 TAP 设备 */
	struct lkl_netdev *lan_tap = lkl_netdev_tap_create("ipacc-test0", 0);
	if (!lan_tap) goto fail_lan_tap;
	ctx->lan_nd_id = lkl_netdev_add(lan_tap, NULL);
	if (ctx->lan_nd_id < 0) goto fail_lan_add;

	/* WAN 侧: 创建 socketpair 连接到对端 gw。
	   使用 UNIX domain socketpair 替代命名管道 (fifo) 避免 open 阻塞和启动顺序耦合。
	   两个 ipacc 实例各创建自己的 socketpair，通过外部脚本连接两端的 peer fd。 */
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) goto fail_sockpair;
	/* sv[0] 用于与对端通信，sv[1] 需传递给对端实例。
	 * fd 传递通过 UNIX domain socket + SCM_RIGHTS 辅助消息实现：
	 * 外部启动脚本在两实例启动后，通过各自的控制 socket 接收/发送对端的 peer fd。
	 * 若两实例在同一进程内（推荐测试方式），可直接通过 fork 继承 fd。 */

	struct lkl_netdev *wan_chan = lkl_netdev_fd_create(sv[0], sv[0]);
	if (!wan_chan) goto fail_fd_create;
	ctx->wan_nd_id = lkl_netdev_add(wan_chan, NULL);
	if (ctx->wan_nd_id < 0) goto fail_wan_add;

	return 0;

fail_wan_add:
	/* wan_chan 由 lkl_netdev_add 内部在失败时清理或由调用者释放 */
	free(wan_chan);
fail_fd_create:
	close(sv[0]); close(sv[1]);
fail_sockpair:
	/* LAN netdev 已注册到 LKL，由 lkl_sys_halt() 统一清理 */
fail_lan_add:
	/* lan_tap 由 lkl_netdev_add 失败时清理 */
fail_lan_tap:
	return -1;
}
```

多实例隔离通过不同 TAP 设备名和独立 socketpair 实现，不同实例对互不干扰。

测试基础设施：
- 使用 `ip netns` 创建隔离网络命名空间
- 使用 iperf3 生成 TCP 流量
- 使用 `tc netem` 模拟 WAN 延迟（400ms/800ms/1500ms）
- 使用 `tc` 或 `WonderShaper` 限制带宽

**测试模式局限性：** socketpair 虚拟 WAN 链路是本地内核内通信，RTT 接近零，不具备真实 WAN 的高时延特性。`tc netem` 作用于网络设备（TAP），无法在 socketpair 上施加延迟。若需在测试模式下模拟 WAN 延迟，推荐方案：
1. （推荐）在测试 harness 中插入 relay 进程：创建两个 socketpair，relay 进程在中间持有延迟队列，按配置的 RTT 延时转发数据
2. 使用 `tun` 设备替代 socketpair，通过 `tc netem` 在 tun 设备上施加延迟后由 host 内核路由回环
3. 对性能敏感测试，使用物理网卡回环 + `tc netem` 获得最真实的延迟模拟

---

## 7. 错误码定义

| 错误码 | 符号 | 说明 |
|-------|------|------|
| -1 | ERR_GENERIC | 通用错误 |
| -2 | ERR_CFG_PARSE | 配置解析失败 |
| -3 | ERR_CFG_VALIDATE | 配置验证失败 |
| -4 | ERR_NETIO_OPEN | 物理网卡打开失败 |
| -5 | ERR_NETIO_IO | 物理网卡 I/O 错误 |
| -6 | ERR_LKL_INIT | LKL 初始化失败 |
| -7 | ERR_LKL_NETDEV | LKL netdev 创建失败 |
| -8 | ERR_LKL_SOCKET | LKL socket 操作失败 |
| -9 | ERR_SESSION_FULL | session 数达上限 |
| -10 | ERR_TCP_HOOK | tcp_hook 注册失败 |
| -11 | ERR_RATE_CTL | 速率控制初始化失败 |
| -12 | ERR_MEMORY | 内存分配失败 |
| -13 | ERR_EPOLL | epoll 操作失败 |
| -14 | ERR_TEST_SETUP | 测试模式初始化失败（socketpair/TAP 创建失败） |


### 7.1 错误处理策略

| 场景 | 策略 | 相关章节 |
|------|------|---------|
| 物理 NIC I/O 错误 | 记录日志，尝试重开；持续失败退出 | §3.2.2/3.2.3 |
| 内存分配失败 | 关闭对应连接，不影响其他 | §3.7.3 session_alloc |
| WAN TCP2 连接失败 | 关闭 session，更新失败统计 | §3.6.7 proxy_connect |
| WAN 链路中断 | keepalive 检测超时后清理 | §3.7.3 timeout_scan |
| 连接数达上限 | 拒绝新 SYN，记录 WARN | §3.6.6 proxy_accept |
| tcp_hook 注册失败 | 初始化阶段退出（关键路径）| §3.5.2 |
| SCPS-TP 协商失败 | 降级为标准 TCP（BBR/SACK 仍生效）| §5.3 |
| 速率控制队列溢出 | RED 丢包，更新统计，不影响其他连接 | §3.8.5 |
| rate_ctl 初始化失败 | 初始化阶段退出（lkl_mutex_alloc 失败） | §3.1.3 步骤 12 |
| MAC pending 表满 | 丢弃 SYN，递增 mac_pending_overflow | §3.2.4 adapter_rx, §3.7.1 |
| 测试模式初始化失败 | 退出，释放已创建资源 | §6.3 |

---

## 8. 内存预算

| 组件 | 每 session | 4096 session | 说明 |
|------|-----------|-------------|------|
| session 结构体 | ~200 B | ~0.8 MB | `struct ipacc_session` + 双向缓冲区指针 |
| 双向缓冲 | 4×BDP | 4×BDP×4096 | 每方向 `clamp(2×BDP, 64KB, 32MB)`，双向共 4×BDP |
| 全局上下文 | — | ~1 MB | netio rings + rate_ctl queue + misc |
| **总计** | — | **视 BDP 而定** | 主内存消耗在 session 缓冲 |

缓冲区大小 = `clamp(2 × BDP, 64KB, sess_buf_cap)`，其中 `sess_buf_cap` 若通过 `--sess-buf-max` 指定则取其值，否则默认 32MB。示例：
- 100Mbps × 500ms RTT: BDP=6.25MB, 双向共缓冲=25MB/session
- 10Mbps × 200ms RTT: BDP=256KB, 双向共缓冲=1MB/session
- 1Gbps × 800ms RTT: BDP=100MB, 双向共缓冲=64MB/session (上限截断)

高并发场景下 BDP 可能很大，需根据主机内存容量合理设置 max_sessions 限制。

---

## 9. 关键时序

### 9.1 Session 建立过程 (gw1 侧)

```
事件                              时间(ms)    说明
──────────────────────────────────────────────────────────
host1 SYN 到达 LAN NIC            T+0        LAN netio ops->rx()
classify → TCP → 注入 LKL netdev  T+0.01     virtio RX queue
tcp_hook pkt_type=PACKET_HOST     T+0.02     LKL 内核 netif_receive_skb
LKL TCP 投递到 listen socket      T+0.05     TCP 协议栈
epoll 返回 EPOLLIN                T+0.1      proxy poll
accept() 完成                     T+0.12
创建 WAN socket + bind + connect  T+0.15
gw1 SYN 发出到 WAN NIC            T+0.2      LKL → WAN virtio_net TX → netio TX
... (WAN 延迟, 400-1500ms) ...
gw1 收到 SYN-ACK                  T+400~1500 WAN netio ops->rx() → LKL → epoll
WAN socket connect 完成           T+400~1500
session ESTABLISHED              T+400+     开始双向 relay
```

### 9.2 数据中继路径 (gw1 LAN→WAN)

```
事件                              时间(μs)  说明
──────────────────────────────────────────────────────────
host1 数据到达 LAN NIC            T+0        LAN netio ops->rx()
classify → 注入 LKL netdev        T+2        virtio RX queue
tcp_hook → LKL TCP recv           T+5        LKL 协议栈
epoll → proxy_relay()             T+10       host 主循环
lkl_read() → lkl_write()          T+15       LKL 协议栈内 (socket A → socket B)
LKL TCP 出向 → WAN virtio_net TX T+50       WAN netdev TX
WAN netio ops->tx() → rate_ctl → WAN NIC T+100 host userspace TX
```

数据中继在 LKL 协议栈内完成（socket A 读到 socket B 写），不跨 LKL↔host 边界。

---

## 10. 构建步骤

### 10.1 首次构建

```bash
# 以下命令均在仓库根目录执行
# 1. 确保 netmap 内核模块已安装 (lsmod | grep netmap)
# 2. 首次构建（生成 .config + kernel.config）
make ARCH=lkl basic_defconfig            # 仅首次，生成 .config
touch tools/lkl/Makefile.autoconf        # 触发 kernel.config 自动生成
make -C tools/lkl ARCH=lkl KCONFIG=basic_defconfig
```

### 10.2 后续增量构建

```bash
make -C tools/lkl ARCH=lkl KCONFIG=basic_defconfig
```

### 10.3 仅编译 ipacc-ng

```bash
make -C tools/lkl ARCH=lkl KCONFIG=basic_defconfig ipacc-ng/ipacc-ng
```

### 10.4 kernel.config 更新触发

修改 `tools/lkl/kernel.config` 后，需 `touch tools/lkl/Makefile.autoconf` 并重新构建以触发该文件重新生成合并到 `.config`。

### 10.5 链接依赖

速率控制模块 RED 算法使用 `exp()` 计算 EWMA 空闲衰减（见 §3.8.5），需链接数学库 `-lm`。在 `tools/lkl/Targets` 中确保 ipacc-ng 链接行包含 `-lm`：

```
ipacc-ng/ipacc-ng: $(ipacc-ng-y)
	$(CC) -o $@ $^ $(LDFLAGS) -lm -lpthread
```

---

## 11. 运行时使用

### 11.1 基本运行

```bash
# 生产环境 (netmap 模式)
ipacc-ng --lan eth0 --wan eth1 --wan-bandwidth 100 --wan-rtt 500

# raw socket 回退模式
ipacc-ng --lan eth0 --wan eth1 --wan-bandwidth 100 --wan-rtt 500 --io-mode rawsock

# 测试模式
ipacc-ng --test-mode --wan-bandwidth 100 --wan-rtt 500
```

### 11.2 信号操作

```bash
# 优雅关闭
kill -TERM $(pidof ipacc-ng)

# 打印统计信息
kill -USR1 $(pidof ipacc-ng)
```

---

## 12. 需求追溯矩阵

| 需求编号 | 详细设计覆盖 |
|---------|------------|
| FR-1.1 (双网卡) | §3.2 — netio 封装 LAN/WAN 物理网卡 |
| FR-1.2 (netmap 接入) | §3.2.2 — netio_netmap.c 零拷贝实现 |
| FR-1.3 (raw socket 回退) | §3.2.3 — netio_rawsock.c TPACKET v3 实现 |
| FR-1.4 (host 共享 NIC) | §3.2.2 — netmap generic 模式 |
| FR-2.1 (LKL 内部转发) | §3.4 — netio 适配层内联 L2 转发 (host userspace 等效实现) |
| FR-2.2 (无 IP) | §3.6.4 — gateway 无 IP 地址，纯 L2 |
| FR-2.3 (非TCP 转发) | §3.4 — netio 适配层内联转发 |
| FR-2.4 (ARP 穿越) | §3.4 — ARP 帧经 netio 适配层 L2 转发穿越 WAN |
| FR-2.5 (MAC 保留) | §3.8.10 — MAC 头重写保留原始 MAC |
| FR-3.1 (三段 TCP) | §3.6.2/3.6.8 — 三段独立 TCP |
| FR-3.2 (独立 seq/window) | §3.6.2 — 各自独立 socket |
| FR-3.3 (保留五元组) | §3.6.6 — IP_TRANSPARENT 绑定原始 IP:Port |
| FR-3.4 (每流独立) | §3.7.1 — 每 session 一对 socket |
| FR-4.1 (BBR) | §4.1 — wan_socket_setup() |
| FR-4.2 (BDP 缓冲) | §4.1 — 2×BDP 自动计算 |
| FR-4.3 (SACK) | §4.1 — TCP_SACK |
| FR-4.4 (Window Scaling) | §4.1 — 默认启用 |
| FR-4.5 (Timestamps) | §4.1 — TCP_TIMESTAMP |
| FR-4.6 (减少小包) | §3.6.9 + §4.1 — TCP_CORK 聚合 + TCP_NODELAY |
| FR-4.7 (慢启动保持) | §4.1 — sysctl tcp_slow_start_after_idle=0 |
| FR-4.8 (长丢包恢复) | §4.1 — TCP_RETRANS_RETRIES=15 |
| FR-4.9 (禁用 Nagle) | §4.1 — TCP_NODELAY |
| FR-4.10 (PMTU) | §4.1 — IP_MTU_DISCOVER |
| FR-4.11 (发送速率控制) | §3.8.5 — Token Bucket |
| FR-4.12 (RED 丢包) | §3.8.5 — RED 算法 |
| FR-4.13 (RED 参数) | §3.8.3 — rate_ctl_cfg |
| FR-4.14 (全部 WAN 流量) | §3.8.5 — TCP+非TCP 统一速率控制 |
| FR-4.15 (TCP 优先) | §3.8.8 — rate_ctl_pick_next() |
| FR-4.16 (最小非TCP带宽) | §3.8.8 — min_non_tcp_ratio |
| FR-5.1 (Option 20 协商) | §5.2/5.3 — Option 20 TLV 格式与 SYN 协商 |
| FR-5.2 (LAN 不启用) | §3.6.7 — 仅 WAN socket 调用 wan_socket_setup() |
| FR-5.3 (编译开关) | §5.6 — CONFIG_TCP_SCPS_TP Kconfig |
| FR-6.1 (事件驱动) | §3.6.5 — epoll 管理所有 fd |
| FR-6.2 (并发限制) | §3.7.3 — session_alloc() 超限拒绝 |
| FR-6.3 (连接超时) | §3.7.3 — session_timeout_scan() |
| FR-6.4 (keepalive) | §4.1 — SO_KEEPALIVE + TCP_KEEPIDLE/INTVL/CNT |
| FR-6.5 (生命周期) | §3.6.3 — session 状态机 |
| FR-6.6 (双向缓冲) | §3.7.1 — sess_buf[2] |
| FR-7.1 (启动参数) | §3.9.2 — 命令行参数 |
| FR-7.2 (必选参数) | §3.9.2 — --lan/--wan/--wan-bandwidth/--wan-rtt |
| FR-7.3 (可选参数) | §3.9.2 — 完整参数列表 (含 --sess-buf-max, --listen-port, --keepalive-*) |
| FR-7.4 (运行时统计) | §3.11 — SIGUSR1 触发 ipacc_stats_dump() |
| FR-8.1 (分级日志) | §3.10 — LOG_DEBUG/INFO/WARN/ERR |
| FR-8.2 (日志输出) | §3.10 — 文件或 stderr |
| FR-8.3 (统计指标) | §3.11 — 活跃/total/失败/字节计数 |
| FR-9.1 (优雅关闭) | §3.1.3/3.1.4 — SIGTERM → ipacc_shutdown() |
| FR-9.2 (信号统计) | §3.1.5 — SIGUSR1 → ipacc_stats_dump() |
| NFR-1.1 (零拷贝) | §3.2.2 — netmap 零拷贝 |
| NFR-1.2 (内存可控) | §8 — 内存预算 |
| NFR-1.3 (低延迟) | §9.2 — 数据中继路径 <100μs |
| NFR-2.1 (WAN 中断检测) | §3.7.3 — keepalive 超时 |
| NFR-2.2 (内存降级) | §7.1 错误处理策略 + §3.7.3 session_alloc |
| NFR-2.3 (超限不崩溃) | §3.7.3 — session_alloc() 返回 NULL |
| NFR-3.1 (仅处理 TCP) | §3.3.2 — classify_packet() 仅拦截 TCP |
| NFR-3.2 (非目标原样转发) | §3.4 — 非 TCP L2 原样转发 |
| NFR-4.1 (测试模式) | §6 — 测试模式设计 |
| NFR-4.2 (多实例) | §6.1 — 命名空间隔离 |

---

## 13. 开放问题

（当前无开放问题，全部已决。）

## 14. 已决问题

| 编号 | 问题 | 决策 | 影响范围 |
|------|------|------|---------|
| D-Q1 | tcp_hook 注册机制：procfs vs LKL 内部调用 | **LKL 内部 syscall 直调**，新增 `sys_tcp_hook_register/unregister`，跳过 procfs | §3.5.2 userspace 实现，§5.1/5.5 内核 patch |
| D-Q2 | TCP 缓冲区惰性分配 vs 一次性分配 | **一次性分配**，session 建立时根据带宽和 RTT 计算 BDP 后分配 2×BDP 大小 | §3.7.1 `sess_buf` 分配策略，§4.1 BDP 计算，§8 内存预算 |
| D-Q3 | Session MAC 查找是否用 hash | **hash + 3-entry LRU cache**（`SESS_CACHE_ENTRIES=3`），五元组 hash 表 O(1) 查找 + 小容量 LRU cache 加速热点流。每个分组出向均需此查找，性能关键 | §3.7.2 `session_lookup_by_tuple()`，§3.8.10 MAC 头重写 |
| D-Q4 | VLAN 帧支持 | **支持**，classify 自动识别 VLAN 标签并记录 TPID 和 TCI，MAC 重写时保留原始 VLAN 头（含 TPID） | §3.3.2 classify 逻辑，§3.7.1 session VLAN 字段，§3.8.10 MAC 头重写 |
| D-Q5 | RED w_q 运行时调整 | **不支持运行时调整**，使用固定可配置值，已有配置参数 `red_w_q`（见 §3.8.3 `rate_ctl_cfg`） | §3.8.1 `red_state.w_q` |
| D-Q6 | MAC pending 表仅存储 SYN 帧 | **仅 SYN 帧存储 MAC**，非 SYN 数据帧跳过。避免已建立 session 的数据包反复创建无法回收的幽灵条目，防止 MAC 表被数据洪泛填满 | §3.3.2 `pkt_info.is_syn` 新增字段，§3.1.6 RX 数据流 SYN 判定逻辑 |
| D-Q7 | 端口过滤实现方式 | **通配端口监听 + adapter_rx 分类过滤**，`--listen-port=0` 全端口通配监听；非零时在 adapter_rx 中将非目标端口 TCP 按非TCP 转发 | §3.2.4 adapter_rx 端口过滤分支，§3.6.4 lkl_proxy_init listen_port 绑定，§3.9.2 参数 |
| D-Q8 | Session 缓冲区上限可配置 | **新增 `--sess-buf-max` 参数**，>0 时取代默认 32MB 上限，0=自动取 `min(32MB, 2×BDP)`。高带宽×高时延场景通过增大上限提升吞吐 | §3.7.3 session_alloc 缓冲区计算，§3.9.1 cfg 结构，§7.1 参数表 |
| D-Q9 | TCP_CORK 小包合并策略 | **v1.0 主动使用**，WAN socket relay 写入前设 cork=1，写入完成后清 cork=0（部分写入/EAGAIN 保持 cork，EPOLLOUT drain 完成后清）。与 TCP_NODELAY 各司其职 | §3.6.9 proxy_relay cork 逻辑，§3.6.8 EPOLLOUT cork 清空，§4.1 item 13 |
| D-Q10 | TCP keepalive 默认参数 | **`--keepalive-time=60s, --keepalive-intvl=10s, --keepalive-cnt=3`**，总检测时间约 90s，适配高时延链路 | §3.9.1 cfg 结构，§4.1 wan_socket_setup |
