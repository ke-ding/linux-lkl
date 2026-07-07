# SCPS-TP 透明网关概要设计文档 v4

## 1. 引言

### 1.1 范围

本文档描述 SCPS-TP 透明 TCP 性能增强代理网关（ipacc-ng）的概要设计，涵盖系统架构、模块划分、模块间接口、关键数据流与核心机制。

### 1.2 设计输入

- [SCPS-TP 透明网关需求分析文档 v2](./scps-tp-requirements-analysis.md)
- [SCPS-TP 透明网关详细设计文档 v4](./scps-tp-detailed-design.md)
- [SCPS-TP 透明网关测试策略与计划](./scps-tp-test-strategy-plan.md)
- LKL 现有代码库架构（`tools/lkl/lib/`、`tools/lkl/include/`）
- Linux LKL virtio_net 框架

### 1.3 设计目标

以最小侵入方式在 LKL 现有架构上扩展，复用已有的 netdev 框架与构建系统。新增代码模块化，通过 feature flag 控制是否包含。

### 1.4 关键设计约束

- 网关本身无 IP 地址（纯 L2 bump-in-the-wire），所有链路上均使用原始 host IP 进行通信
- LAN/WAN 物理网卡须工作在混杂模式（promiscuous），以接收目标 MAC 非本机的帧
- netmap 运行在 host userspace，使用主机物理网卡收发数据后注入 LKL；不集成进 LKL 内核
- TCP 流量劫持使用自定义 L2 netdev hook（LAN 和 WAN 两侧 netdev 均需），不使用 netfilter REDIRECT/TPROXY
- 所有代理 socket（LAN 侧和 WAN 侧）均使用 `IP_TRANSPARENT` 绑定非本地 IP 地址
- LKL 内核无 SCPS-TP TCP Option 20 支持，需新增实现
- WAN 出口通过内核侧 HTB+FQ qdisc 实现速率控制，管控全部流量（TCP + 非TCP），超限时 HTB 调度丢包
- 支持 TCP 流量优先调度和最小非TCP带宽保留
- v1.0 仅支持 IPv4（架构预留 IPv6 扩展空间，但当前不实现）
- 支持 x86_32/x86_64/arm/arm64 多平台交叉编译（复用 LKL 现有构建体系）
- gw↔gw 通信使用标准 TCP 协议，无私有头部
- 运行时模型为 4 线程：主线程（epoll 代理循环）、LKL 内核线程、LAN poll 线程、WAN poll 线程。物理 I/O 由 LKL poll 线程通过 netio 适配层驱动，主机主循环不直接 poll 物理网卡
- LAN/WAN 物理网卡分别由独立的 LKL poll 线程轮询，包分类和非 TCP 转发在 netio 适配层的 `ops->rx()` / `ops->tx()` 中完成
- VLAN 帧（802.1Q/802.1ad）须原样透传，TCP 出向帧须重建原始 VLAN 标签
- 启动时须检测 LKL 内核关键特性（`CONFIG_TCP_SCPS_TP`、`CONFIG_IP_TRANSPARENT_PROXY`、`CONFIG_LKL_TCP_PROXY`），缺失时记录 WARN 或拒绝启动

---

## 2. 系统架构总览

### 2.1 整体部署拓扑

```
 host1 <--LAN(RTT<5ms)--> [gw1: ipacc-ng + LKL] <--WAN(RTT 400-1500ms)--> [gw2: ipacc-ng + LKL] <--LAN--> host2
```

两台网关均无 IP 地址，对 host1 和 host2 完全透明。

### 2.2 IP 透明模型

网关在所有链路上均使用原始 host IP，通过 `IP_TRANSPARENT` socket 选项绑定和连接非本地地址。三段 TCP 的 IP 视图：

```
       TCP1 (LAN)                TCP2 (WAN)                TCP3 (LAN)
  host1 ───→ gw1                gw1 ───→ gw2              gw2 ───→ host2
  src: host1_IP                 src: host1_IP             src: host1_IP
  dst: host2_IP                 dst: host2_IP             dst: host2_IP

  gw1 代理以 host2 身份         gw1 代理以 host1 身份     gw2 代理以 host1 身份
  响应 host1                    连接 gw2                  连接 host2
```

- **TCP1**: gw1 的 LAN listen socket（`IP_TRANSPARENT + INADDR_ANY:0`）accept 后获得 socket，其 local 地址自然为 host2_IP:Port，host1 看到的是 host2 在响应
- **TCP2**: gw1 的 WAN socket 绑定 host1 的 IP:Port（`IP_TRANSPARENT`），连接 host2 的 IP:Port；gw2 的 WAN listen socket（`IP_TRANSPARENT + INADDR_ANY:0`）接受连接，accept 后 local 地址自然为 host2_IP。WAN 链路上 IP 头为 host1→host2
- **TCP3**: gw2 的 LAN socket 绑定 host1 的 IP:Port（`IP_TRANSPARENT`），连接 host2；host2 看到的是 host1 在发起连接

**关键：** 全程不使用虚拟 IP 或内部 IP。TCP2 自身携带 host1→host2 的 IP 信息，gw2 从 TCP2 连接的（src, dst）直接获得发起 TCP3 所需的全部信息，无需额外传递机制。

**MAC 层透明性：** 所有流量（TCP 和非 TCP）均保留原始帧的 sMAC/dMAC。非 TCP 流量直接 L2 帧原样转发。TCP 流量在 session 建立时从首帧记录原始 sMAC/dMAC 存入 session 结构，出向发送时在 netio TX 路径重写 L2 头。

### 2.3 网关内部结构

```
 +------------------------------------------------------------------------+
 |  ipacc-ng (host userspace process)                                     |
 |                                                                        |
 |  Thread: LAN poll (LKL virtio_net)                                     |
 |  +------------------------------------------------------------------+  |
 |  | LAN netio Adapter (netio.c)                                      |  |
 |  |  ┌─ ops->rx():                                                  |  |
 |  |  │  1. netmap/rawsock/fd 从 LAN NIC 读 L2 帧                    |  |
 |  |  │  2. classify_packet() → TCP / 非TCP                          |  |
 |  |  │  3. 非TCP: AF_PACKET raw socket → WAN NIC (经内核 qdisc)     |  |
 |  |  │  4. TCP SYN: ipmac_update() + mac_pending_store()             |  |
 |  |  │     + 返回帧给 LKL                                           |  |
 |  |  └─ ops->tx():                                                  |  |
 |  |     1. ipmac_lookup() → MAC 头重写                               |  |
 |  |     2. 直接发出到 LAN NIC                                       |  |
 |  +------------------------------------------------------------------+  |
 |                                                                        |
 |  Thread: WAN poll (LKL virtio_net)                                     |
 |  +------------------------------------------------------------------+  |
 |  | WAN netio Adapter (netio.c)                                      |  |
 |  |  ┌─ ops->rx():                                                  |  |
 |  |  │  1. netmap/rawsock/fd 从 WAN NIC 读 L2 帧                    |  |
 |  |  │  2. classify_packet() → TCP / 非TCP                          |  |
 |  |  │  3. 非TCP: 直接发出到 LAN NIC (不经过速率控制)               |  |
 |  |  │  4. TCP SYN: ipmac_update() + mac_pending_store()             |  |
 |  |  │     + 返回帧给 LKL                                           |  |
 |  |  └─ ops->tx():                                                  |  |
 |  |     1. ipmac_lookup() → MAC 头重写 + VLAN 重建                  |  |
 |  |     2. 若命中: 经内核 HTB+FQ qdisc → WAN NIC                   |  |
 |  |     3. 若未命中(stale): tx_stale_drop++ → 丢弃                  |  |
 |  +------------------------------------------------------------------+  |
 |                                                                        |
 |  Thread: LKL kernel                                                    |
 |  +------------------------------------------------------------------+  |
 |  |  LKL TCP/IP Stack                                                |  |
 |  |  +-------------------+  +-------------------+                    |  |
 |  |  | LAN virt netdev   |  | WAN virt netdev   |                    |  |
 |  |  | [tcp_hook]        |  | [tcp_hook]        |                    |  |
 |  |  | RX: pkt_type→HOST |  | RX: pkt_type→HOST |                    |  |
 |  |  +--------+----------+  +--------+----------+                    |  |
 |  |           |                      |                                |  |
 |  |  +--------v----------------------v----------+                    |  |
 |  |  | TCP Proxy Engine (proxy.c)              |                    |  |
 |  |  | - 三段 TCP 模型 (IP_TRANSPARENT)        |                    |  |
 |  |  | - SCPS-TP Option 20 (kernel patch)      |                    |  |
 |  |  | - Session 状态机 + 双向 relay           |                    |  |
 |  |  +-----------------------------------------+                    |  |
 |  |                                                                |  |
 |  |  +--------------------------------------------------------+    |  |
 |  |  | Kernel HTB+FQ Qdisc (WAN 出口速率控制)                 |    |  |
 |  |  | - 三层 HTB: root→inner(100%)→TCP class + non-TCP class |    |  |
 |  |  | - cls_flower TCP 分类                                   |    |  |
 |  |  | - FQ 子 qdisc 每 class                                  |    |  |
 |  |  +--------------------------------------------------------+    |  |
 |  +------------------------------------------------------------------+  |
 |                                                                        |
 |  Thread: main                                                          |
 |  +------------------------------------------------------------------+  |
 |  |  ┌─ epoll 代理事件循环 (新连接 accept + 数据 relay + 超时扫描)   |  |
 |  |  ├─ 信号处理 (SIGTERM/SIGINT/SIGUSR1)                            |  |
 |  |  └─ Config & Monitor/Stats                                       |  |
 |  +------------------------------------------------------------------+  |
 |                                                                        |
 |  Shared:                                                               |
 |  +------------------------------------------------------------------+  |
 |  | IP-MAC Table (ipmac.c): 256-bucket hash + 8-slot CLOCK cache    |  |
 |  | MAC Pending Table: SYN 帧五元组暂存 → accept 后 session 获取    |  |
 |  | Session Registry: hash table (4096 bucket)                      |  |
 |  +------------------------------------------------------------------+  |
 +------------------------------------------------------------------------+
```

**数据流总览：**

1. **LAN poll 线程** 从 LAN NIC 读取原始 L2 帧（netmap/rawsock/fd）
2. **包分类** 在 netio 适配层 `ops->rx()` 中完成（L2→L3→L4 解析），分离 TCP / 非TCP
3. **非 TCP 流量 (LAN→WAN)**：LAN netio `ops->rx()` 中通过 AF_PACKET raw socket 发出，经内核 HTB+FQ qdisc 调度后到达 WAN NIC
4. **非 TCP 流量 (WAN→LAN)**：WAN netio `ops->rx()` 中直接发出到 LAN NIC（不经过速率控制）
5. **TCP 流量 (入口)**：所有 TCP 帧（SYN 和数据包）返回给 LKL virtio netdev，进入 LKL TCP/IP 协议栈。**TCP SYN 帧同时**通过 `ipmac_update()` 更新 IP→MAC 映射表和 `mac_pending_store()` 暂存五元组
6. TCP 包被两侧 netdev 上的 tcp_hook 设置 `pkt_type = PACKET_HOST`，投递到本地代理 socket。**SYN 包**由 listen socket accept 创建新 session；**非 SYN 数据包**由 LKL TCP 协议栈根据四元组 demux 到对应的已建立 socket
7. 代理执行三段 TCP 模型（全部使用原始 host IP + `IP_TRANSPARENT`）。accept 完成后通过 `mac_pending_lookup()` 获取五元组匹配，再由 `ipmac_lookup()` 获取原始 MAC 地址存入 session
8. **TCP 出向 (WAN)**：WAN netio `ops->tx()` 中 `ipmac_lookup()` → MAC 头重写（含 VLAN 重建）→ 经内核 HTB+FQ qdisc → WAN NIC。session 已关闭的 stale 分组在此丢弃
9. **TCP 出向 (LAN)**：LAN netio `ops->tx()` 中 `ipmac_lookup()` → MAC 头重写 → 直接发出到 LAN NIC（不经过速率控制）
10. **主线程 epoll 循环** 处理新连接 accept、双向数据 relay、session 超时扫描

**关键设计点：**
- 物理 I/O 全部由 LKL poll 线程驱动，主线程不直接 poll 物理网卡
- 包分类、非TCP 转发、MAC 暂存均在 poll 线程上下文的 netio 适配层中完成（hot path），减少线程间通信
- WAN 出口统一经过内核 HTB+FQ qdisc 速率控制（非TCP LAN→WAN 通过 AF_PACKET raw socket 进入 qdisc，TCP 从 WAN netdev TX 路径进入 qdisc），由内核调度出队
- WAN→LAN 方向所有流量均不经过速率控制
- LAN→WAN 方向所有流量均经过速率控制

### 2.4 分层架构

```
 +----------------------------------------------------+
 |  Host Userspace Layer                              |
 |  - netmap/rawsock/fd 包 I/O                        |
 |  - TCP/非TCP 包分类                                |
 |  - 非TCP L2 直接转发（AF_PACKET raw socket）       |
 |  - IP→MAC 映射表 (ipmac)                           |
 |  - 配置加载、统计收集、日志输出                    |
 +----------------------------------------------------+
 |  LKL Embedded Layer (linked as liblkl.a)           |
 |  +------------------------------------------------+|
 |  |  Proxy Core                                    ||
 |  |  - TCP 透明代理 (三段, IP_TRANSPARENT)         ||
 |  |  - Session 状态管理 & 数据中继                 ||
 |  |  - epoll 事件循环                              ||
 |  +------------------------------------------------+|
 |  +------------------------------------------------+|
 |  |  LKL TCP/IP Stack                              ||
 |  |  - BBR 拥塞控制                                ||
 |  |  - SCPS-TP Option 20 (内核 patch)              ||
 |  |  - SACK, window scaling, timestamps            ||
 |  +------------------------------------------------+|
 |  +------------------------------------------------+|
 |  |  Netdev Layer (virtio_net)                     ||
 |  |  - LAN 虚拟接口 [tcp_hook]                     ||
 |  |  - WAN 虚拟接口 [tcp_hook]                     ||
 |  +------------------------------------------------+|
 +----------------------------------------------------+
```

### 2.5 设计决策

| 决策点 | 方案 | 理由 |
|--------|------|------|
| IP 透明模型 | 全部使用原始 host IP + `IP_TRANSPARENT` | 网关无虚拟 IP，所有链路上 IP 均为 host1↔host2，真正全透明 |
| TCP 拦截方式 | LAN/WAN netdev 均注册自定义 L2 hook | TCP 包无论来自 LAN 侧还是 WAN 侧，均被拦截投递到本地代理 |
| 非 TCP 转发 | host userspace 直接 L2 转发 | 简单高效，不进入 LKL（偏离 FR-2.1 的 LKL 内部转发要求，但结果等价——帧仍在 LAN↔WAN 间双向流转）|
| 代理位置 | LKL 内部（基于 LKL socket API） | 复用 LKL 完整 TCP 协议栈 |
| 三段 TCP 管理 | 每 session = LAN socket + WAN socket | 各自独立 seq/window/timestamp |
| gw→gw 连接信息 | 无需额外传递，TCP2 IP 头即包含 | TCP2 的 (src, dst) = (host1, host2)，gw2 直接从中获取 TCP3 所需信息 |
| gw1/gw2 角色判定 | 自动检测，无静态角色配置 | 同一二进制，SYN 到达 LAN→gw1 角色，SYN 到达 WAN→gw2 角色；成对部署时自然分离 |
| 全端口 TCP 拦截 | LKL 内核 TCP 监听查找增加通配端口支持（`INADDR_ANY:0` + `IP_TRANSPARENT`） | 无需端口重写；tcp_hook 仅设 pkt_type；accept 直接获得原始端口；零帧数据修改 |
| SCPS-TP Option 20 | 现有文件 patch + `#ifdef CONFIG_TCP_SCPS_TP` 条件编译 | 分散在少数现有文件中，与其他 TCP option 实现风格一致 |
| WAN Rate Control | 内核侧 HTB+FQ qdisc，位于 LKL WAN netdev TX 路径 | 管控全部 WAN 出口流量；HTB 分层调度保证 TCP/非TCP 带宽分配；FQ 减少缓冲时延；支持 TCP 优先调度和最小非TCP带宽保留 |
| Rate Control 位置 | LKL 内核 WAN netdev TX 路径 | 非 TCP 通过 AF_PACKET raw socket 注入 qdisc，TCP 经 LKL netdev TX 进入 qdisc，内核统一调度 |
| 线程模型 | 4 线程：主线程 + LKL 内核 + LAN poll + WAN poll | LKL virtio_net 框架为每个 netdev 创建独立 poll 线程；物理 I/O 全部由 poll 线程驱动，主线程仅负责代理 epoll |
| I/O 集成点 | netio 适配层在 `ops->rx()` / `ops->tx()` 中嵌入分类+转发+ipmac 查找 | hot path 逻辑在 poll 线程上下文中完成，减少跨线程通信；主线程不介入物理 I/O；速率控制由内核 qdisc 处理 |
| MAC 地址保留 | IP-MAC 映射表 (ipmac) + MAC Pending Table | ipmac 维护 IP→MAC+VLAN 持久映射（SYN 帧更新，TX 时查找）；MAC Pending Table 暂存五元组供 accept 时匹配；表容量 256 条目，超时 5s 清理 |
| VLAN 帧支持 | 802.1Q/802.1ad 透传：入向帧 VLAN 信息存入 session → 出向帧重建 VLAN 头。QinQ (802.1ad 外层 + 802.1Q 内层) 识别最外层 TPID，内层标签随 payload 透传 | TCP 包经 LKL 后 L2 头需重建，非 TCP 帧原样透传保留 VLAN |
| Session 查找 | 五元组 hash table（4096 bucket，对称 hash） | 每个出向分组的 MAC 重写均需 session lookup（hot path），O(1) 查找保证性能 |
| Stale 分组处理 | session 关闭后 TX 路径 lookup 失败的残留分组直接丢弃 | 防止已关闭 session 的滞留分组被错误转发；统计 tx_stale_drop 计数 |
| 端口过滤 | 可选 `--listen-port` 参数限定代理目标端口，默认全端口 | 全端口模式通过通配端口监听实现；端口过滤模式下非目标端口 TCP 按非TCP 处理 |
| 启动内核特性检测 | 启动时检查 `CONFIG_TCP_SCPS_TP`、`CONFIG_IP_TRANSPARENT_PROXY`、`CONFIG_LKL_TCP_PROXY` | 缺失关键特性时记录 WARN 并拒绝启动（tcp_hook 依赖）；SCPS-TP 缺失仅 WARN 且 `--scps-tp` 无效 |

---

## 3. 模块设计

### 3.1 源文件组织

```
tools/lkl/
├── ipacc-ng/                  # 新增：透明网关主程序
│   ├── main.c                 # 入口、初始化、事件循环、信号处理、qdisc 配置
│   ├── main.h                 # 全局上下文 struct ipacc_ctx，宏定义
│   ├── netio.c                # netio 适配层（netdev 创建、分类+转发嵌入）
│   ├── netio.h                # netio 接口定义（ops 结构）
│   ├── netio_netmap.c         # netmap 物理网卡 I/O 实现
│   ├── netio_rawsock.c        # raw socket 物理网卡 I/O 实现（fallback）
│   ├── netio_fd.c             # fd 物理网卡 I/O 实现（测试模式，socketpair）
│   ├── netio_udp_tunnel.c     # UDP 隧道封装（ETH/IP/UDP 包装 WAN 链路）
│   ├── netio_udp_tunnel.h     # UDP 隧道接口
│   ├── classify.c             # L2 包分类器
│   ├── classify.h
│   ├── proxy.c                # TCP 代理核心（三段模型 + IP_TRANSPARENT）
│   ├── proxy.h
│   ├── ipmac.c                # IP→MAC 映射表（256-bucket hash + 8-slot CLOCK cache）
│   ├── ipmac.h
│   ├── session.c              # Session 生命周期管理 + MAC Pending Table + hash table
│   ├── session.h
│   ├── tcp_hook.c             # L2 netdev hook（LAN+WAN 两侧 TCP 包拦截）
│   ├── tcp_hook.h
│   ├── config.c               # 配置解析（配置文件 + 命令行）
│   ├── config.h
│   ├── stats.c                # 统计收集
│   ├── stats.h
│   ├── log.c                  # 分级日志（文件或 stderr）
│   ├── log.h
│   ├── license.c              # 许可证验证（Zynq FPGA DNA + NIC MAC）
│   ├── license.h
│   ├── anti_re.c              # 反逆向工程保护（ptrace/完整性/断点扫描/时序）
│   ├── anti_re.h
│   └── ipacc-ng.conf          # 示例配置文件
├── include/lkl/linux/
│   └── tcp_scps_tp.h          # 新增：SCPS-TP Option 20 userspace 常量（setsockopt/getsockopt）
```

各模块均有对应的 `.h` 头文件定义对外接口。

### 3.2 模块职责与接口

#### 3.2.1 主程序模块 (main.c)

**职责：** 系统初始化、启动时序编排、顶层事件循环驱动、信号处理。

**线程模型：** ipacc-ng 运行在 4 个线程中：

| 线程 | 创建者 | 职责 |
|------|-------|------|
| 主线程 (main) | 进程入口 | 初始化、信号处理、epoll 代理循环 (新连接 + relay + 超时) |
| LKL 内核线程 | `lkl_start_kernel()` | 运行 LKL 内核（TCP/IP 协议栈、网络子系统） |
| LAN poll 线程 | `lkl_netdev_add()` → `virtio_net.c:poll_thread` | poll LAN netio 后端，驱动 LAN netdev 的 RX/TX |
| WAN poll 线程 | `lkl_netdev_add()` → `virtio_net.c:poll_thread` | poll WAN netio 后端，驱动 WAN netdev 的 RX/TX |

物理 I/O 全部由 LAN/WAN poll 线程通过 netio 适配层驱动。主线程仅负责代理 epoll 事件循环和速率控制出队，不直接 poll 物理网卡。

**LKL 内核启动参数：**
- `mem=<N>M` — 设置 LKL 内核可用内存大小（默认 64MB，可通过 `--lkl-memory` 配置）
- `tcp_slow_start_after_idle=0` — 禁用空闲后慢启动复位，满足 FR-4.7

**启动流程概要：**
1. 反逆向工程早期初始化（`anti_re_early_init()`）
2. 解析配置文件（`-f`/`--config-file`）
3. 初始化日志系统
4. 注册信号处理器（SIGTERM/SIGINT → 优雅关闭；SIGUSR1 → 统计输出）
5. 代码完整性校验 + 断点扫描（`anti_integrity_check()` + `anti_bp_scan()`）
6. 许可证验证（`check_license()`，含时序保护）
7. 配置验证
8. 创建 LAN/WAN netio 后端（netmap、raw socket 或 fd），设置混杂模式
9. 启动 LKL 内核（`lkl_start_kernel(cmdline)`），根据 BDP 自动计算内核内存大小
10. 初始化 IP-MAC 映射表和 MAC Pending Table，必须在 netdev 创建前完成（poll 线程会在 `ops->rx()` 中访问）
11. 创建 LAN/WAN virtio netdev（`lkl_netdev_add()`，内部创建 poll 线程）
12. 在 LAN netdev 和 WAN netdev 上各注册一个 tcp_hook 实例（仅 RX 路径，设置 `pkt_type = PACKET_HOST`）
13. 创建代理监听 socket：LAN listen fd + WAN listen fd（`IP_TRANSPARENT` + `SO_BINDTODEVICE`，绑定 `INADDR_ANY:0` 通配端口），加入 epoll
14. UP 各接口（LAN/WAN netdev UP 后 poll 线程开始产生有效事件）
15. 创建 AF_PACKET raw socket（用于非 TCP LAN→WAN 转发注入内核 qdisc）
16. 配置内核 HTB+FQ qdisc（三层 HTB 层次 + cls_flower TCP 分类 + FQ 子 qdisc）
17. 进入主循环：epoll 代理事件循环 + 信号检测

**主循环：**
```
while (ctx->running) {
    lkl_proxy_poll(ctx);          // epoll: accept 新连接 + relay 数据 + 超时扫描
    if (ctx->sig.terminate) ipacc_shutdown(ctx);
    if (ctx->sig.stats) { ipacc_stats_dump(ctx); ctx->sig.stats = 0; }
}
```

**信号处理：** SIGTERM/SIGINT 触发优雅关闭（停止 accept → 清理所有 session → 注销 tcp_hook → 关闭 netdev 和物理网卡 → 输出统计）；SIGUSR1 触发统计信息输出（不退出）。

**epoll 超时策略：** `lkl_proxy_poll()` 内部 `epoll_wait` 超时值取所有待处理定时器的最小剩余时间：`min(connect_timeout_remain, keepalive_remain, MAC_PENDING_TTL_MS)`。无活跃定时器时默认超时 1000ms。epoll 事件优先处理（accept / relay），超时到期后执行超时扫描（CONNECTING 超时清理、keepalive 死连接清理、MAC pending 过期回收）。

#### 3.2.2 物理 I/O 模块 (netio.c / netio_netmap.c / netio_rawsock.c)

**职责：** 封装 netmap 和 raw socket 两种物理网卡接入方式。`netio.c` 为适配层，将 `ipacc_netio_ops`（内部抽象接口）适配为 LKL 内核需要的 `struct lkl_dev_net_ops`，并在适配函数中嵌入包分类、MAC 暂存、非TCP L2 转发和速率控制逻辑。

**关键设计：** 适配层的 `ops->rx()` 和 `ops->tx()` 在 LKL poll 线程上下文中执行，hot path 逻辑（classify + MAC store + L2 forward + rate_ctl enqueue）全部在此完成，无需主线程参与物理 I/O。

**netio_netmap.c：** netmap generic 模式实现，基于 `netmap_user.h` API。共享内存 ring buffer 实现零拷贝。初始化时设置网卡为混杂模式。若运行时 netmap 内核模块未加载或网卡不支持 netmap，自动回退到 raw socket 模式并记录 WARN（满足 FR-1.3 运行时回退要求）。

**netio_rawsock.c：** raw socket fallback 实现，使用 `AF_PACKET + SOCK_RAW`。优先尝试 TPACKET v3 零拷贝，失败则回退到 `recvfrom/sendto` 模式。

**netio_fd.c：** 测试模式专用（`LKL_HOST_CONFIG_IPACC_TEST_MODE`），将任意文件描述符（如 socketpair 端点）包装为 netio 后端。使用合成 MAC 地址 `02:00:00:00:00:00`。

**netio_udp_tunnel.c：** 可选的 ETH/IP/UDP 隧道封装层，透明包装 WAN netio。TX 方向添加 42 字节外层头（ETH 14 + IP 20 + UDP 8），RX 方向验证并剥离外层头。通过 `ipacc_udp_tunnel_wrap()` 包装现有 netio，对上层透明。

**对外接口：** `ipacc_netio_create()`, `ipacc_netio_destroy()`, `ipacc_netio_rx()`, `ipacc_netio_tx()`, `ipacc_netdev_create()` (适配层，创建 LKL netdev 并注册 netio ops)

#### 3.2.3 包分类器模块 (classify.c)

**职责：** 在 host userspace（netio 适配层 `ops->rx()` 上下文中）对原始 L2 帧进行快速分类（L2→L3→L4 头解析），输出包类型（TCP / 非TCP / ARP）及五元组。支持 VLAN 帧解析（802.1Q TPID=0x8100, 802.1ad TPID=0x88a8）。所有 TCP 包（不论 SYN 或数据包）均注入 LKL netdev，由 tcp_hook 统一拦截。

**IP 分片处理：** 分类前先检查 IP 头的 MF（More Fragments）标志或 Fragment Offset 字段。若非首分片（offset > 0），缺少 L4 头无法分类，直接作为非 TCP 透传。首分片（含 TCP 头）正常分类后注入 LKL，由 LKL 内核 IP 分片重组机制（`ip_defrag`）完成重组。IP 分片重组失败或超时由 LKL 协议栈处理。

**对外接口：** `classify_packet()` — 返回 pkt_type，输出 `struct pkt_info`（含五元组、MAC 地址、VLAN 信息、is_syn 标志）

#### 3.2.4 L2 转发

**职责：** 非 TCP L2 转发逻辑已集成至 netio 适配层（netio.c）的 `ops->rx()` 路径中。LAN→WAN 方向非 TCP 帧直接 `rate_ctl_enqueue()` 后发出到 WAN NIC；WAN→LAN 方向非 TCP 帧直接发出到 LAN NIC（不经速率控制）。ARP 帧经此路径正常穿越到对端。原始帧数据保持不变（含 MAC/IP）。

**实现位置：** netio 适配层 `ops->rx()` 中 `classify_packet()` 后对非 TCP 帧的分支处理。（原 `forward.c` 模块已移除并合并至 netio 适配层。）

#### 3.2.5 TCP 劫持模块 (tcp_hook.c)

**职责：** 在 LAN 和 WAN 两侧 virtio netdev 的 rx 路径上拦截所有 TCP 包（不论 SYN 或数据包），设置 `skb->pkt_type = PACKET_HOST`，使其进入 LKL 本地 TCP 协议栈而非被 bridge forward。不修改帧数据（MAC/IP/Port 全部保持原样），仅修改内核元数据 `pkt_type`。

**每网关需要两个 hook 实例：**
- LAN netdev hook：拦截来自本地 host 的 TCP 包（TCP1 入口）
- WAN netdev hook：拦截来自对端网关的 TCP 包（TCP2 入口，即对端网关发来的 host1→host2 连接）

Hook 在 `__netif_receive_skb_core()` 中插入调用点，实现于内核 patch `arch/lkl/net/tcp_hook.c`。tcp_hook 仅负责 `pkt_type` 修改；MAC 地址暂存由 netio 适配层 `ops->rx()` 中的 `mac_pending_store()` 完成。

**对外接口：** `tcp_hook_register()`, `tcp_hook_unregister()`

#### 3.2.5b WAN 速率控制（内核侧 HTB+FQ qdisc）

**职责：** 在 LKL 内核 WAN netdev TX 路径上实现全部出口流量的速率控制。基于 HTB（Hierarchical Token Bucket）分层调度保证 TCP/非TCP 带宽分配，FQ（Fair Queueing）减少缓冲时延。

**位置：** LKL 内核侧，WAN netdev TX 路径。通过 `tc` netlink 接口在 `ipacc_init()` 中配置。

**核心机制：**

1. **三层 HTB 层次结构：**
   - root qdisc (1:0) — HTB，default class 为 non-TCP 1:20
   - inner class (1:1) — HTB，rate=100% WAN 带宽，ceil=100%
   - TCP leaf class (1:10) — HTB，rate=(100-N)% WAN 带宽，prio=1，挂载 FQ 子 qdisc
   - non-TCP leaf class (1:20) — HTB，rate=N% WAN 带宽，prio=2，挂载 FQ 子 qdisc
   - N 默认为 10（`max_non_tcp_pct` 配置项）

2. **TCP 流量分类：** 使用 `cls_flower` 过滤器匹配 IP 协议号 6（TCP），将 TCP 流量导向 TCP class 1:10。未匹配的流量进入 default non-TCP class 1:20。

3. **FQ 子 qdisc：** 每个 HTB leaf class 挂载一个 FQ qdisc，实现包级别的公平排队，减少头端阻塞。

4. **突发控制：** HTB burst 参数由 `pacing_burst` 配置项控制（默认 128KB），匹配 TCP 窗口突发量。

**非 TCP 流量注入：** LAN→WAN 方向的非 TCP 流量通过 LKL 内的 AF_PACKET raw socket 发送，自动经过 WAN 接口上的 HTB qdisc 调度。无需 userspace 入队/出队操作。

**对外接口：** `qdisc_setup(ctx)` — 在 `ipacc_init()` 中调用，通过 LKL netlink 接口配置 qdisc 层次结构。

#### 3.2.6 LKL 代理模块 (proxy.c) — 核心模块

**职责：** 实现三段 TCP 代理模型。所有 socket 使用 `IP_TRANSPARENT` 绑定/连接原始 host IP。

**代理状态机（每 session）：**

```
                 TCP SYN 到达 (经 tcp_hook 投递)
                        │
                   +----v----+
                   |  FREE   |
                   +----+----+
                        │  session_alloc()
              +---------v---------+
              | ACCEPTING (3WHS)  |  ← accept 完成 → mac_pending_lookup() 获取 MAC
              +--------+----------+
                       │
                 +-----v------+
                 | CONNECTING  |  ← 创建对端 socket，发起 TCP2/TCP3
                 +-----+------+    │ 超时 → session_timeout_scan() 清理
                       │           │ 对端 RST → 立即清理
                 +-----v------+
                 | ESTABLISHED |  ← 连接建立，双向 relay
                 +--+------+---+    │ keepalive 超时 → session_timeout_scan() 清理
                    │      │        │ 任一侧 RST → 立即清理
            +-------v--+  +--v--------+
            | HALF_CLOSE|  | CLOSED    |  (FIN 清理)
            +----+------+  +-----------+
                 │
            +----v------+
            |  CLOSED    |
            +------------+
```

**角色自动判定：** 同一二进制同时承担 gw1 和 gw2 角色，每 session 角色由 TCP SYN 到达方向自动判定：
- SYN 到达 LAN listen socket → 执行 gw1 流程（LAN accept → WAN connect）
- SYN 到达 WAN listen socket → 执行 gw2 流程（WAN accept → LAN connect）

网关成对部署时，host1 侧网关自然只收到 LAN SYN（host1 发起连接），host2 侧网关自然只收到 WAN SYN（gw1 发起 TCP2），角色自动分离。

**gw1 侧（LAN accept → WAN connect）：** LAN netdev 收到 SYN → netio 适配层 `mac_pending_store()` 暂存 MAC → accept 获得 lan_fd → `mac_pending_lookup()` 获取原始 MAC 地址存入 session → 创建 wan_fd，通过 `SO_BINDTODEVICE` 绑定 WAN netdev，`IP_TRANSPARENT` + 原始 host1 IP:Port 连接 host2 → 双向 relay。

**gw2 侧（WAN accept → LAN connect）：** WAN netdev 收到 TCP2 SYN → netio 适配层暂存 MAC → accept 获得 wan_fd，直接获得 host1/host2 地址 → 查 MAC pending 表获取原始 MAC → 创建 lan_fd，通过 `SO_BINDTODEVICE` 绑定 LAN netdev，`IP_TRANSPARENT` + host1 身份连接 host2 → 双向 relay。

**Session 查找：** 使用五元组 hash table（4096 bucket，对称 hash）+ 3-entry LRU cache 实现 O(1) 查找。每个出向分组（MAC 头重写）和每个入向分组（epoll 事件分发到 session fd）均需通过 hash table 快速定位对应 session。

**事件循环：** 基于 LKL epoll（主线程）管理 lan_listen_fd + wan_listen_fd + 所有 session fd。epoll_wait 超时用于：session 建立超时判定（CONNECTING 阶段超时关闭）、定时清理过期 session（keepalive 超时检测）、MAC pending 表过期条目回收。

**对外接口：** `lkl_proxy_init()`, `lkl_proxy_poll()`, `lkl_proxy_shutdown()`

---

## 4. 核心数据结构

### 4.1 全局上下文

`struct ipacc_ctx` — 聚合配置、LAN/WAN 物理 I/O 状态、LKL netdev 句柄、session 注册表、统计信息、信号标志。进程级单例。

### 4.2 Session

`struct ipacc_session` — 每条活跃代理连接。关键字段：

| 字段 | 说明 |
|------|------|
| lan_fd / wan_fd | 一对 LKL socket fd |
| state | 当前状态机状态 |
| orig_src / orig_dst | host1 IP:Port, host2 IP:Port（从 accepted socket 提取）|
| orig_smac / orig_dmac | 原始 sMAC/dMAC（session 首帧通过 MAC Pending Table 记录，出向发送时回填）|
| has_vlan / orig_vlan_tpid / orig_vlan_tci | VLAN 信息（802.1Q/802.1ad），出向帧需重建 VLAN 头 |
| 双向字节计数 | LAN→WAN, WAN→LAN |
| last_activity | 最近活跃时间（超时判定依据）|
| 双向数据缓冲 | 对端不可写时暂存 |

**缓冲区常量：**
- `SESS_BUF_MIN = 256KB`（下限）
- `SESS_BUF_MAX = 256MB`（上限）
- 缓冲区大小 = `clamp(2 × BDP, SESS_BUF_MIN, SESS_BUF_MAX)`
- `BDP_BYTES(bw_bps, rtt_ms) = (bw_bps × rtt_ms) / 8000`

### 4.3 Session 注册表

`struct session_registry` — 管理所有活跃 session。维护链表 + 五元组 hash table（4096 bucket，对称 hash）。跟踪 active/total/failed 计数和最大容量限制。操作需加互斥锁。

**Session Hash Table：** 使用对称 hash `(src_ip ^ dst_ip ^ src_port ^ dst_port) % 4096`，确保正向和反向分组的 MAC 重写均能查找到同一 session。每个出向分组（MAC 头重写）均需通过此表定位 session。

### 4.4 MAC Pending Table

`struct mac_pending_table` — 在 netio 适配层 `ops->rx()` 中，TCP SYN 帧到达时暂存五元组信息。Session 创建（accept 完成）后通过五元组查找匹配，确认原始连接信息。MAC/VLAN 信息已从 MAC Pending Table 分离，由独立的 IP-MAC 映射表 (ipmac) 维护。条目超时（5s）后自动清理。

| 参数 | 值 | 说明 |
|------|-----|------|
| MAC_PENDING_MAX | 256 | 最大条目数 |
| MAC_PENDING_TTL_MS | 5000 | 条目超时时间 (ms) |

操作：`mac_pending_store()`（SYN 帧到达时调用，重复 SYN 更新 timestamp）、`mac_pending_lookup()`（accept 后获取 MAC）、`mac_pending_remove()`（session 创建后清除）、`mac_pending_timeout()`（定期清理过期条目）。表满时丢弃 SYN 并统计 `mac_pending_overflow++`。

**容量设计：** 256 条目 / 5s TTL → 最大新建连接速率约 51 conn/s（稳态：accept 完成即移除，实际受限于 accept 速率而非此表）。典型部署场景（单流或数十并发流）远低于此上限；高 churn 场景（如 TC-REL-004 的 20 conn/s）仍有余量。若未来需要更高连接速率，增大 `MAC_PENDING_MAX` 即可（受内存影响极小，每条目约 40 字节）。

被 LAN/WAN poll 线程（`ops->rx()` 路径）和主线程（accept 路径）并发访问，需 mutex 保护。

### 4.5 IP-MAC 映射表 (ipmac)

`struct ipmac_table` — 维护 IP 地址到 MAC 地址 + VLAN 信息的持久映射。在 netio 适配层 `ops->rx()` 中，TCP SYN 帧到达时通过 `ipmac_update()` 更新源和目的 IP 的映射。出向发送时通过 `ipmac_lookup()` 查找 IP 对应的 MAC 地址，用于重写以太网帧头。

| 参数 | 值 | 说明 |
|------|-----|------|
| IPMAC_HASH_BUCKETS | 256 | hash 桶数 |
| IPMAC_CACHE_SIZE | 8 | CLOCK 替换算法 cache 槽位数 |

**无锁设计：** 条目只增不删，仅原地更新。使用 `__sync_synchronize()` 全内存屏障保证弱序 CPU（ARM）安全。`ipmac_update()` 和 `ipmac_lookup()` 均无需加锁。

**CLOCK cache：** 8 槽位 CLOCK 替换算法，8 次整数比较即可快速命中热点 IP。cache 未命中时回退到 hash 桶链表遍历。

存储 VLAN 信息（tpid, tci）用于正确的 L2 头重建。

### 4.6 速率控制（内核 qdisc 配置）

WAN 出口速率控制由内核侧 HTB+FQ qdisc 实现（详见 §3.2.5b）。userspace 通过配置参数控制 qdisc 行为：

| 参数 | 默认值 | 说明 |
|------|--------|------|
| pacing_burst | 131072 (128KB) | HTB 突发容量（字节）|
| max_non_tcp_pct | 10 | 非 TCP 最小带宽保证百分比 |

---

## 5. 关键机制

### 5.1 四线程事件模型

ipacc-ng 运行在 4 个线程中，通过 LKL virtio netdev 和共享数据结构协作：

| 线程 | 职责 | 关键操作 |
|------|------|---------|
| 主线程 (main) | epoll 代理循环 + 信号处理 | `lkl_proxy_poll()`: accept 新连接、双向 relay、超时扫描 |
| LKL 内核线程 | TCP/IP 协议栈（BBR、SACK、SCPS-TP 等）| 处理 TCP 状态机、拥塞控制、数据分段/重组 |
| LAN poll 线程 | LAN NIC 物理 I/O + 包分类 + 非TCP 转发 | `netio ops->rx()`: classify → MAC store (SYN) / L2 forward (非TCP)；`ops->tx()`: MAC 重写 → 直接发出 |
| WAN poll 线程 | WAN NIC 物理 I/O + 包分类 + 非TCP 转发 | `netio ops->rx()`: classify → MAC store (SYN) / L2 forward to LAN (非TCP，不经 rate_ctl)；`ops->tx()`: session lookup → MAC 重写 → rate_ctl_enqueue / stale drop |

**线程间通信：**
- LKL virtio_net 内部队列：poll 线程 ↔ LKL 内核线程（RX/TX 数据传递）
- MAC Pending Table（mutex 保护）：poll 线程写入（SYN 帧）→ 主线程读取（accept 后）
- Session Registry（mutex 保护）：主线程创建/销毁 → poll 线程 lookup（TX MAC 重写）
- 内核 qdisc（内核锁保护）：LAN poll 通过 AF_PACKET raw socket 注入非 TCP、WAN poll 通过 LKL netdev TX 注入 TCP，内核统一调度

**锁序：** session_registry lock（外层）→ netio tx_lock（内层）。内核 qdisc 由内核自身锁保护，与 userspace 锁无嵌套关系。

### 5.2 WAN Socket 优化策略

对每个 WAN socket（TCP2）自动配置：

1. **拥塞控制** → BBR
2. **缓冲区** → 根据 BDP（带宽×RTT）自动计算
3. **SACK** → 启用
4. **Window Scaling** → 启用
5. **TCP Timestamps** → 启用
6. **Nagle** → 禁用（`TCP_NODELAY=1`）
7. **TCP_CORK** → 适当使用，合并小包减少 WAN 链路传输。机制：代理 relay 数据时先 `setsockopt(TCP_CORK, 1)` 聚合多次小 write，达到 MSS 倍数或超时（如 2ms）后 `setsockopt(TCP_CORK, 0)` 一次性发出。注意与 Nagle 的关系：TCP_CORK 设置后优先级高于 TCP_NODELAY（数据在 cork 期间被阻塞不发送），因此 Nagle 禁用（避免 ACK 等待延迟）和 CORK 聚合（主动批量发送）各司其职不冲突
8. **Keepalive** → 启用，参数可配置：`--keepalive-time`（默认 60s）、`--keepalive-intvl`（默认 10s）、`--keepalive-cnt`（默认 3）
9. **慢启动保持** → 通过 LKL 内核启动参数 `tcp_slow_start_after_idle=0` 禁用空闲后慢启动复位（FR-4.7）
10. **长丢包恢复** → 增加重传容忍度，适应高时延链路。依赖 BBR 在丢包环境下的吞吐保持能力
11. **PMTU 探测** → 启用 WAN 路径 MTU 自动探测（`setsockopt(IP_MTU_DISCOVER, IP_PMTUDISC_PROBE)`），适配低于默认值的路径 MTU
12. **SCPS-TP Option 20** → 启用（`setsockopt(TCP_SCPS_TP_OPT, 1)`），WAN socket 间进行能力协商

### 5.3 数据中继与背压

socket A 读 → socket B 写。B 不可写时数据暂存 session 缓冲区，B 的 epoll 增加 EPOLLOUT 监听。B 可写后从缓冲区继续写出，清空后恢复仅 EPOLLIN。

### 5.4 WAN 出口速率控制

WAN 出口所有流量经内核侧 HTB+FQ qdisc 速率控制。HTB 分层调度保证 TCP 和非 TCP 流量的带宽分配，FQ 子 qdisc 减少头端阻塞和缓冲时延。

**TCP 优先调度：** HTB 优先级机制天然实现——TCP class (prio=1) 优先于 non-TCP class (prio=2)。当 TCP 流量不足时，non-TCP 可借用剩余带宽（ceil=100%）。

**非 TCP 流量注入：** LAN→WAN 方向的非 TCP 流量通过 LKL 内的 AF_PACKET raw socket 发送，自动经过 WAN 接口上的 HTB qdisc 调度。无需 userspace 入队/出队操作，消除了 userspace 速率控制的线程间通信开销。

**突发控制：** HTB burst 参数（默认 128KB）控制允许的最大突发量，匹配 TCP 窗口突发行为。

### 5.5 优雅关闭

SIGTERM/SIGINT → 停止 I/O 和新连接 accept → 遍历所有 session shutdown+close → 注销 tcp_hook → lkl_sys_halt() 停止 LKL 内核（触发 poll 线程退出）→ 释放 rate_ctl 资源 → 关闭 netdev 和物理网卡 → 输出最终统计。

优雅关闭含超时机制（默认 30s），超时后强制关闭所有 session 并退出。

### 5.6 MAC 地址保留机制

TCP 帧经 LKL 协议栈处理后 L2 头信息丢失，需通过 MAC Pending Table 机制保留原始 MAC 地址：

1. **入向 SYN 帧**（netio 适配层 `ops->rx()`）：`classify_packet()` 识别 TCP SYN → `mac_pending_store()` 将五元组 + sMAC/dMAC + VLAN 信息存入 MAC Pending Table
2. **Session 创建**（主线程 accept 后）：`mac_pending_lookup()` 通过五元组查找获取 MAC/VLAN → 存入 `ipacc_session.orig_smac/orig_dmac/orig_vlan_*`
3. **Session 创建后**：`mac_pending_remove()` 清除 pending 条目
4. **出向帧**（netio 适配层 `ops->tx()`）：通过 session lookup 获取 session → 用 `orig_smac/orig_dmac` 重写以太网帧头 → 若原始帧有 VLAN，重建 VLAN 头（插入 TPID+TCI）
5. **过期清理**（主循环定时）：`mac_pending_timeout()` 回收超过 5s 未建立 session 的条目

**非 TCP 流量**不经过此机制——帧原样透传，MAC 地址自然保留。

### 5.7 Stale 分组丢弃

Session 关闭后，LKL TX queue 或 rate_ctl 队列中可能残留该 session 的分组。TX 路径处理：

1. WAN netio `ops->tx()`：从帧解析五元组 → `session_lookup_by_tuple()`
   - 命中：MAC 头重写 + rate_ctl_enqueue
   - 未命中（stale）：丢弃帧，`stats.tx_stale_drop++`
2. LAN netio `ops->tx()`：同上，未命中时丢弃

此机制防止已关闭 session 的滞留分组被错误转发到对端。

---

## 6. SCPS-TP TCP Option 20 实现方案

### 6.1 实现范围

在 LKL TCP 协议栈新增 SCPS-TP Option 20（kind=20），全部通过 patch 现有文件 + `#ifdef CONFIG_TCP_SCPS_TP` 条件编译实现，不新增 `.c` 文件。涉及约 5 个现有文件：

| 子项 | 说明 |
|------|------|
| Option 20 格式 | TLV 结构，包含 Capabilities 位图，用于 WAN 链路 gw↔gw 能力协商 |
| SYN 协商 | 发起方 SYN 中携带，应答方 SYN-ACK 中确认，能力取交集 |
| per-socket 控制 | `setsockopt(TCP_SCPS_TP_OPT)` 启用/禁用 |
| 能力位 | v1.0 最小集：大窗口、SACK 等基本能力位 |
| sysctl | `net.ipv4.tcp_scps_tp` 全局开关 |

注意：原始连接信息（host1→host2 IP:Port）已由 TCP2 的 IP 头自然携带，Option 20 仅用于能力协商，无需用于信息传递。

### 6.2 内核修改位置（全部为现有文件 patch）

| 文件 | 修改 |
|------|------|
| `include/net/tcp.h` | 添加 `TCPOPT_SCPS_TP` (=20) |
| `include/linux/tcp.h` | `tcp_sock` 增加能力位字段；添加 `TCP_SCPS_TP_OPT` setsockopt 常量 |
| `net/ipv4/tcp_input.c` | SYN/SYN-ACK option 解析路径处理 kind=20（`#ifdef CONFIG_TCP_SCPS_TP`）|
| `net/ipv4/tcp_output.c` | SYN/SYN-ACK option 构造路径插入 kind=20（`#ifdef CONFIG_TCP_SCPS_TP`）|
| `net/ipv4/tcp.c` | `setsockopt`/`getsockopt` 处理 `TCP_SCPS_TP_OPT`/`TCP_SCPS_TP_CAPS` |
| `net/ipv4/sysctl_net_ipv4.c` | 添加 `tcp_scps_tp` sysctl |

### 6.3 对外接口

- `setsockopt(fd, SOL_TCP, TCP_SCPS_TP_OPT, &enable)` — 启用/禁用
- `getsockopt(fd, SOL_TCP, TCP_SCPS_TP_CAPS, &caps)` — 读取协商后能力位（可选）

仅 WAN socket 启用 SCPS-TP；LAN socket 保持标准 TCP。

### 6.4 TCP 通配端口监听查找

为支持代理监听 socket 使用 `INADDR_ANY:0` 通配端口接受任意端口的 TCP 连接，修改 LKL 内核 `net/ipv4/inet_hashtables.c` 中 `__inet_lookup()` 的监听查找逻辑：

- 当正常精确匹配（dst_IP, dst_port）未命中且收到 TCP SYN 时，额外扫描绑定 `INADDR_ANY:0` + `IP_TRANSPARENT` 的监听 socket
- 命中后直接以原始（dst_IP, dst_port）创建 established socket，无需端口重写
- 查找范围受 `SO_BINDTODEVICE` 约束，仅命中绑定对应 netdev 的监听 socket

修改仅在 LKL 内核生效，不影响 host 内核。

**依赖内核配置:** `CONFIG_IP_TRANSPARENT_PROXY`（新增，控制该特性编译开关）

---

## 7. 配置与构建

### 7.1 配置项

配置通过配置文件（`-f`/`--config-file`）加载，key=value 格式。测试模式下额外支持 `--test-mode` 和 `--wan-fd` 命令行参数。

**必选配置项：**

| 配置项 | 说明 |
|--------|------|
| `lan` | LAN 接口名 |
| `wan` | WAN 接口名 |
| `wan_bandwidth` | WAN 带宽（Mbps，支持小数）|
| `wan_rtt` | WAN RTT（ms）|

**可选配置项（含默认值）：**

| 配置项 | 默认值 | 说明 |
|--------|--------|------|
| `max_tcp_connections` | 128 | 最大并发 TCP 连接数（内部×2 得 max_sessions）|
| `cc_algo` | bbr | 拥塞控制算法（bbr / cubic）|
| `connect_timeout` | 30000 (ms) | 连接建立超时 |
| `keepalive_timeout` | 120000 (ms) | TCP keepalive 超时 |
| `wan_mtu` | 1500 | WAN MTU |
| `scps_tp` | 1 | SCPS-TP Option 20 开关（0/1）|
| `io_mode` | netmap | 接入方式（netmap / rawsock）|
| `memory` | 0（自动计算） | LKL 内核内存大小（MB），0=根据 BDP 和 max_sessions 自动计算 |
| `pacing_burst` | 131072 (128KB) | HTB 突发容量（字节）|
| `max_non_tcp_pct` | 10 | 非 TCP 最小带宽保证百分比 |
| `log_level` | info | 日志级别（debug / info / warn / err）|
| `log_file` | （空=stderr）| 日志输出文件路径 |
| `udp_tunnel` | false | UDP 隧道封装开关 |
| `tunnel_src_mac` | — | 隧道源 MAC |
| `tunnel_dst_mac` | — | 隧道目的 MAC |
| `tunnel_src_ip` | — | 隧道源 IP |
| `tunnel_dst_ip` | — | 隧道目的 IP |
| `tunnel_src_port` | — | 隧道源端口 |
| `tunnel_dst_port` | — | 隧道目的端口 |

### 7.2 配置加载

配置文件（key=value 格式）通过 `-f`/`--config-file` 参数指定。运行时统计信息通过 SIGUSR1 信号触发输出。

**配置验证规则（启动时检查，失败则拒绝启动并输出明确错误信息）：**
- 必选配置项缺失 → 拒绝
- `wan_bandwidth <= 0`、`wan_rtt <= 0` → 拒绝
- `max_tcp_connections <= 0`、`memory < 0` → 拒绝
- 无效 `cc_algo` → 拒绝
- 无效 `io_mode` → 拒绝

### 7.3 构建集成

- **Feature flag:** `LKL_HOST_CONFIG_IPACC_NG`，`Makefile.autoconf` 中检测 netmap 头文件后自动设置；若无 netmap 则自动设置 `LKL_HOST_CONFIG_RAWSOCK`
- **目标类型:** `progs-y`，编译产出 `ipacc-ng`
- **依赖内核配置:** `CONFIG_TCP_CONG_BBR`、`CONFIG_TCP_SCPS_TP`、`CONFIG_IP_TRANSPARENT_PROXY`、`CONFIG_LKL_TCP_PROXY`、`CONFIG_LKL_FD_NETDEV`
- **启动时内核特性检测：** `CONFIG_LKL_TCP_PROXY=n` → tcp_hook 注册失败，启动退出；`CONFIG_TCP_SCPS_TP=n` → `--scps-tp` 无效，记录 WARN 后继续；`CONFIG_IP_TRANSPARENT_PROXY=n` → 通配端口监听失败，启动退出

详细 Makefile/Build/kernel.config 具体内容属于详细设计阶段。

---

## 8. 错误处理策略

| 场景 | 策略 |
|------|------|
| 物理 NIC I/O 错误 | 记录日志，尝试重开；持续失败退出 |
| 内存分配失败 | 关闭对应连接，不影响其他 |
| WAN TCP2 连接失败 | 关闭 session，更新失败统计 |
| WAN 链路中断 | keepalive 检测超时后清理 |
| 连接数达上限 | 拒绝新 SYN，记录 WARN |
| tcp_hook 注册失败 | 初始化阶段退出（关键路径）|
| listen socket 创建/绑定失败 | 初始化阶段退出，记录 ERROR（关键路径）|
| 内核特性缺失 | `CONFIG_LKL_TCP_PROXY=n` 或 `CONFIG_IP_TRANSPARENT_PROXY=n` → 启动退出；`CONFIG_TCP_SCPS_TP=n` → WARN，`--scps-tp` 无效 |
| SCPS-TP 协商失败 | 降级为标准 TCP（BBR/SACK 仍生效）|
| 速率控制队列溢出 | RED 丢包，更新统计，不影响其他连接 |
| MAC Pending 表满 | 超过 256 条目的新 SYN 被丢弃，`mac_pending_overflow++`，记录 WARN |
| TX 路径 session 未命中 | 丢弃 stale 分组，`tx_stale_drop++` |
| IP 分片（非首片） | 无 L4 头无法分类，作为非 TCP 透传；首片正常处理，LKL 内核负责重组 |
| 配置参数无效/越界 | 拒绝启动，输出明确错误信息，指明哪个参数和合法范围 |

---

## 9. 测试模式

测试模式下不使用物理网卡，以虚拟链路替代 LAN/WAN 物理链路：

- **LAN 侧：** TAP 设备（`lkl_netdev_tap_create()`），test client/server 在隔离网络命名空间中绑定 TAP
- **WAN 侧：** socketpair（`AF_UNIX, SOCK_STREAM`），两个 ipacc-ng 实例通过 socketpair 两端直连，模拟 WAN 链路
- **WAN 时延模拟：** 在 socketpair 两侧通过 `tc netem` 叠加单向时延 / 丢包
- **多实例隔离：** 不同 TAP 设备名 + 独立 socketpair，多对 gw1/gw2 实例互不干扰

**推荐测试方式（fork 模式）：** 父进程通过 `socketpair()` + `fork()` 创建 gw1 和 gw2，二者通过继承的 socketpair 直连。详见测试策略文档 §3.2。

```
父进程 fork
┌──────────────┐
│ test_harness │
└──┬────────┬──┘
   │        │
┌──▼────┐ ┌─▼─────┐
│ gw1   │ │ gw2   │
│ LAN:  │ │ LAN:  │
│ tap0  │ │ tap1  │
│ WAN:  │ │ WAN:  │
│ sv[0] │◄┤ sv[1] │  ← 同一 socketpair 两端
└──┬────┘ └──┬────┘
   │         │
┌──▼──┐  ┌──▼──┐
│Client│  │Server│
│tap0  │  │tap1  │
└─────┘  └─────┘
```

备选方案（独立进程 + fd 传递）适用于无法 fork 的场景。详细测试架构和工具链见测试策略文档。

---

## 10. 性能考量

- **数据中继** (hot)：socket relay 在 LKL 协议栈内部完成，不跨 LKL↔host 边界
- **物理 I/O** (hot)：netmap 零拷贝
- **包分类** (warm)：单次 L2→L4 解析
- **WAN Rate Control** (warm)：Token Bucket 令牌更新 + RED 队列平均长度计算
- **会话管理** (cold)：连接建立/关闭时执行
- **并发模型**：4 线程（主线程 + LKL 内核 + LAN poll + WAN poll），各线程通过 mutex 保护的共享数据结构协作

### 10.1 性能目标

WAN 1Gbps 基线，各 RTT 和丢包率条件下的吞吐目标：

| RTT | 丢包率 0% | 丢包率 < 4% | 丢包率 < 8% |
|-----|-----------|------------|------------|
| 400ms | >= 0.99 Gbps | >= 0.8 Gbps | >= 0.7 Gbps |
| 800ms | >= 0.99 Gbps | >= 0.8 Gbps | >= 0.7 Gbps |
| 1200ms | >= 0.99 Gbps | >= 0.8 Gbps | >= 0.7 Gbps |
| 1600ms | >= 0.99 Gbps | >= 0.8 Gbps | >= 0.7 Gbps |

**吞吐上限约束：** 每 session 最大吞吐受限于 TCP receive window 上限 = `min(SESS_BUF_MAX, 实际 socket 缓冲区大小)`。单流理论吞吐上限 = `SESS_BUF_MAX / RTT`（窗口受限），实际约 `0.7 × SESS_BUF_MAX / RTT`（考虑协议开销和拥塞控制效率）。

达成上述性能目标所需的 SESS_BUF_MAX（按 2×BDP 计算，BDP = WAN带宽 × RTT / 8）：

| RTT | BDP (1Gbps) | 所需 SESS_BUF_MAX (= 2×BDP) | 默认 32MB 下可达吞吐 (0%丢包) |
|-----|-------------|---------------------------|---------------------------|
| 400ms | 48.8 MB | 97.7 MB | ~640 Mbps |
| 800ms | 97.7 MB | 195 MB | ~320 Mbps |
| 1200ms | 146 MB | 293 MB | ~213 Mbps |
| 1600ms | 195 MB | 391 MB | ~160 Mbps |

`SESS_BUF_MAX = 256MB`，适用于大多数部署场景。可通过调整 `max_tcp_connections` 控制总内存预算。

内存预算参考：每 session 缓冲区 = `2 × clamp(2×BDP, 64KB, SESS_BUF_MAX)`（双向各 2×BDP）。100Mbps×500ms RTT 场景约 25MB/session。4096 session 满载 × 25MB ≈ 100GB，因此 **实际部署须根据可用内存合理配置 `--max-sessions`**，不可盲目使用默认值。

**LKL 内核内存预算：** `setsockopt(SO_SNDBUF/SO_RCVBUF)` 设置的 socket 缓冲区从 LKL 内核堆分配（非 host userspace 缓冲区），因此 `--lkl-memory` 须覆盖 TCP 协议栈元数据 + socket 内核缓冲区按需分配。建议 `--lkl-memory` 取值不低于 `max(64MB, max_sessions × 64KB)`（64KB/session 为内核元数据经验值）。高吞吐场景下内核 socket 缓冲区峰值可能数倍于此，需根据实际压测调优。

---

## 11. 安全考量

- 代理仅处理 TCP 流量，非 TCP 原样 L2 转发
- 不修改原始 MAC/IP（L2 透明，IP 层使用原始 host IP）
- 网关无 IP，对外部网络不可见
- 缓冲区有长度限制

---

## 12. 需求追溯

| 需求 | 设计覆盖 |
|------|---------|
| FR-1 (物理接口接入) | §3.2.2 netio — netmap/rawsock |
| FR-2 (L2 透明转发) | §3.2.4 L2 转发 — 非 TCP 在 netio 适配层直接转发 |
| FR-3 (三段 TCP 代理) | §2.2/3.2.6 — IP_TRANSPARENT 全透明三段模型 |
| FR-4.1–4.10 (WAN TCP 优化) | §5.2 — BBR/SACK/PMTU/keepalive 等 |
| FR-4.11–4.16 (WAN 速率控制) | §3.2.5b + §4.6 + §5.4 — 内核 HTB+FQ qdisc + TCP 优先调度 + 最小非TCP带宽 |
| FR-5 (SCPS-TP Option 20) | §6.1–6.3 — 现有文件 patch 实现，`#ifdef CONFIG_TCP_SCPS_TP` |
| FR-6 (连接管理) | §4.2/4.3/4.4/5.3 — session 注册表 + hash table + MAC pending table + 超时 + 背压 |
| FR-7.1–7.3 (配置) | §7 — 配置项 + 默认值 + 验证规则 |
| FR-7.4 (运行时统计查询) | stats.c + §3.2.1 SIGUSR1 信号处理 |
| FR-8.1–8.2 (日志) | log.c — 分级日志，支持文件或 stderr |
| FR-8.3 (统计指标) | §4.2/4.3 session 计数 + stats.c — 活跃/总 session、双向字节、连接失败 |
| FR-9 (信号处理) | §3.2.1/5.5 — 优雅关闭（含超时强制）+ SIGUSR1 统计 |
| — (设计衍生) VLAN 帧支持 (802.1Q/802.1ad) | §3.2.3 classify + §4.2 session VLAN 字段 + §5.6 MAC 保留机制 |
| — (设计衍生) MAC 地址保留 | §4.4 MAC Pending Table + §5.6 MAC 地址保留机制 |
| NFR-1 (性能) | §10 — 四线程热路径分析 + §10.1 性能目标 |
| NFR-2 (可靠性) | §8 — 分级错误处理 + stale 丢弃 + 内核特性检测 |
| NFR-3 (安全性) | §11 |
| NFR-4 (可测试性) | §9 — 测试模式 + socketpair/TAP + 多实例隔离 |

---

## 13. 待定 / 已决问题

| 编号 | 问题 | 状态 | 备注 |
|------|------|------|------|
| Q1 | LKL 内核需 patch 现有文件实现 SCPS-TP Option 20，以及 patch `inet_hashtables.c` 实现通配端口监听查找 | 已决：详细方案已定 | §6.1–6.3（Option 20）+ §6.4（通配端口查找），均 patch 现有文件 + `#ifdef` 条件编译 |
| Q2 | TCP 劫持方案 | 已决：自定义 L2 hook | 每网关 LAN+WAN netdev 各一个 hook，在 `__netif_receive_skb_core()` 中插入调用点 |
| Q3 | netmap 在 host userspace，不集成进 LKL | 已决 | §2.3，由 LKL poll 线程通过 netio 适配层驱动 |
| Q4 | gw→gw 原始连接信息传递 | 已决：无需额外传递 | TCP2 自身 IP 头即为 host1→host2，gw2 从 accept socket 直接获取；见 §2.2 |
| Q5 | 网关透明性 | 已决：IP 全透明 | 不使用虚拟 IP，所有链路使用原始 host IP + IP_TRANSPARENT；见 §2.2 |
| Q6 | 速率控制阈值换算需参考 RTT | 已决：内核 qdisc burst 参数由 pacing_burst 配置控制 | burst 默认 128KB，见 §3.2.5b/§5.4 |
| Q7 | 速率控制对非TCP流量的丢包是否区分流量类型 | 已决：HTB 分层调度 | TCP 和非 TCP 分属不同 HTB class，各自独立调度，TCP class 优先级更高 |
| Q8 | VLAN 帧支持 (802.1Q/802.1ad) | 已决：透传 | 入向解析 VLAN TPID/TCI 存入 session，出向重建 VLAN 头；非 TCP 原样透传；见 §2.5/§5.6 |
| Q9 | 端口过滤模式 | 已决：可选 `--listen-port` | 默认 0=全端口通配监听；指定端口时仅代理目标端口 TCP，其余 TCP 按非TCP 转发；见 §7.1 |
| Q10 | 四线程并发模型 | 已决 | 主线程 + LKL 内核 + LAN poll + WAN poll，mutex 保护的共享结构；见 §5.1 |
| Q11 | 性能目标 SESS_BUF_MAX 取值 | 已决 | `SESS_BUF_MAX = 256MB`，覆盖绝大多数高带宽×高时延场景。通过 `max_tcp_connections` 控制总内存预算 |

---

## 14. 设计偏差说明

以下列出概要设计与需求分析文档之间的已知偏差及其理由：

| 偏差编号 | 需求 | 设计实现 | 理由 |
|---------|------|---------|------|
| DEV-1 | FR-2.1 "LKL 内部两个逻辑接口之间实现 L2 转发" | 非 TCP 流量在 host userspace（netio 适配层 `ops->rx()` 中）直接 L2 转发，不进入 LKL | 功能等价——帧仍在 LAN↔WAN 间双向流转；userspace 转发更简单高效，避免非 TCP 帧进入 LKL 协议栈的不必要开销 |
| DEV-2 | FR-3.3 "保留原始 sMAC/dMAC/sIP/dIP/sPort/dPort" | IP/Port 由 `IP_TRANSPARENT` socket 保证保留；MAC 地址通过 MAC Pending Table 机制重建（原始帧→存入→出向重写），非逐字节保留 | LKL TCP 协议栈处理后会重构 L2 头，无法逐字节保留原始帧；通过 MAC Pending Table 在出向时重建原始 MAC 头，结果等价 |
| DEV-3 | 无显式需求 | VLAN 帧支持 (802.1Q/802.1ad) 为设计衍生特性 | 实际部署中 VLAN 标签常见，透传 VLAN 是透明网关的基本要求 |

所有偏差在功能上等价于原始需求，不影响端到端透明性和协议正确性。偏差的验收由测试策略文档中对应测试用例覆盖（如 TC-FWD-006 验证 userspace 转发路径，TC-PROXY-003 验证五元组保留）。