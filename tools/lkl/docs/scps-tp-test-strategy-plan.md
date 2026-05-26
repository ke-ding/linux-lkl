# SCPS-TP 透明网关 (ipacc-ng) 测试策略与计划

## 1. 引言

### 1.1 范围

本文档定义 SCPS-TP 透明 TCP 性能增强代理网关（ipacc-ng）的测试策略与计划，覆盖从单元测试到端到端系统测试的全部测试活动。测试目标：验证 ipacc-ng 满足 [需求分析文档 v2](./scps-tp-requirements-analysis.md) 中定义的全部功能需求（FR）与非功能需求（NFR），并在高时延 WAN 场景下稳定可靠运行。

### 1.2 参考文档

| 文档 | 路径 |
|------|------|
| 需求分析 v2 | `tools/lkl/docs/scps-tp-requirements-analysis.md` |
| 概要设计 v3 | `tools/lkl/docs/scps-tp-high-level-design.md` |
| 详细设计 v3 | `tools/lkl/docs/scps-tp-detailed-design.md` |
| 内核 patch 规格 | `tools/lkl/docs/scps-tp-kernel-patches.txt` |

### 1.3 被测系统概述

```
host1 <--LAN(RTT<5ms)--> [gw1: ipacc-ng + LKL] <--WAN(RTT 400-1500ms)--> [gw2: ipacc-ng + LKL] <--LAN--> host2
```

- 网关成对部署，无 IP 地址（纯 L2 bump-in-the-wire）
- 三段 TCP 代理模型（TCP1 LAN / TCP2 WAN / TCP3 LAN），全部使用原始 host IP + `IP_TRANSPARENT`
- WAN 侧 TCP 经 SCPS-TP 优化（BBR、SACK、大缓冲区、Option 20）
- WAN 出口 Token Bucket + RED 速率控制
- 4 线程模型：主线程 + LKL 内核线程 + LAN/WAN poll 线程

### 1.4 测试目标

1. 验证全部功能需求正确实现
2. 验证高时延（400-1500ms RTT）环境下 TCP 性能加速效果
3. 验证速率控制（Token Bucket + RED）的正确性和稳定性
4. 验证可靠性与错误处理能力
5. 验证测试模式可用的端到端测试能力

---

## 2. 测试策略

### 2.1 总体策略

采用**分层递进测试策略**，自底向上验证：

```
层级          测试类型               执行环境
────────────────────────────────────────────
L1 单元测试    模块级接口测试         开发机，无需物理网卡
L2 组件测试    多模块集成测试         开发机，测试模式（虚拟链路）
L3 系统测试    端到端功能测试         开发机/测试环境，测试模式或物理网卡
L4 性能测试    吞吐/时延/并发测试     专用测试环境，物理网卡 + netmap
L5 压力测试    极限负载/长时稳定性    专用测试环境
```

### 2.2 测试优先级

| 优先级 | 范围 | 准入标准 |
|--------|------|---------|
| P0 (阻塞发布) | TCP 透明代理、L2 转发、SCPS-TP 协商、速率控制核心路径 | 100% 通过 |
| P1 (必须修复) | 错误处理、配置管理、日志统计、信号处理 | 100% 通过 |
| P2 (常规修复) | 备选接入方式（raw socket）、非功能需求边界条件 | 95% 通过 |
| P3 (可延后) | 极端压力场景、不常见平台兼容性 | 不阻塞发布 |

### 2.3 测试环境策略

- **单元/组件测试**：使用测试模式（`--test-mode`），TAP + socketpair 虚拟链路，无需物理网卡
- **系统测试**：优先使用测试模式；关键路径增加物理网卡 + netmap 验证
- **性能/压力测试**：专用硬件，netmap 模式，`tc netem` 模拟 WAN 时延

### 2.4 测试数据策略

- 使用 iperf3 生成标准 TCP 吞吐量测试流量
- 使用 scapy 构造异常 TCP 包（畸形 SYN、乱序包、重复包）
- 使用自定义工具验证 L2 帧 MAC 地址保留、VLAN 标签保持

---

## 3. 测试环境

### 3.1 开发测试环境（单元/组件）

```
主机: x86_64 Linux
依赖: LKL 编译环境, netmap 头文件 (编译需要)
工具: iperf3, scapy, ip netns, tc netem, tcpdump
运行模式: --test-mode (TAP + socketpair)
```

### 3.2 系统测试拓扑（测试模式 — 同进程 fork 方式，推荐）

```
                  父进程 fork
               ┌──────────────┐
               │  test_harness │
               │  (pytest)     │
               └──┬────────┬──┘
                  │        │
         ┌────────▼──┐  ┌──▼────────┐
         │ gw1(ipacc) │  │ gw2(ipacc) │
         │            │  │            │
         │ LAN: tap0  │  │ LAN: tap1  │
         │ WAN: sv[0] │◄─┤ WAN: sv[0] │  ← 同一 socketpair 两端 (fork 继承)
         └─────┬──────┘  └─────┬──────┘
               │               │
         ┌─────▼──┐       ┌────▼───┐
         │ Client │       │ Server │
         │ (netns)│       │ (netns)│
         │10.0.0.1│       │10.0.0.2│
         └────────┘       └────────┘
              ▲               ▲
              └─── tap0 ──────┘  (同一 tap 对)
              └─── tap1 ──────┘
```

**关键连接说明：**
- 父进程通过 `socketpair(AF_UNIX, SOCK_STREAM)` 创建 sv[0]↔sv[1] 双向通道
- fork 后 gw1 继承 sv[0]、gw2 继承 sv[1]，两个 ipacc-ng 实例均以此 socketpair 作为 WAN netdev 后端（`lkl_netdev_fd_create(fd, fd)`）
- WAN 时延通过在该 socketpair 两侧分别应用 `tc netem` 规则模拟（或使用 `setsockopt` 级别的流量控制）
- LAN 侧各使用独立 TAP 设备 (tap0, tap1)，client/server 分别在隔离的网络命名空间中绑定 TAP

**备选方案（独立进程 + fd 传递）：**
- 两 ipacc-ng 实例独立启动，各创建自己的 socketpair
- 外部控制脚本通过 UNIX domain socket + SCM_RIGHTS 将各实例的 peer fd 传递给对端
- 适用于无法 fork（跨主机调试、CI 环境）的场景

### 3.3 系统测试拓扑（物理网卡）

```
 host1 (eth0) ──── [gw1: eth3(LAN) + eth4(WAN)] ──── [gw2: eth4(WAN) + eth3(LAN)] ──── host2 (eth0)
                    WAN 链路经 tc netem 叠加 400-1500ms 单向时延
```

### 3.4 测试工具清单

| 工具 | 用途 | 版本要求 |
|------|------|---------|
| iperf3 | TCP 吞吐量测试 | ≥ 3.9 |
| scapy | 构造/发送自定义包 | ≥ 2.4 |
| tcpdump | 抓包验证 | 任意 |
| tc netem | WAN 时延/丢包模拟 | iproute2 ≥ 5.0 |
| ip netns | 网络命名空间隔离 | 任意 |
| stress-ng | 系统压力生成 | 可选 |
| valgrind | 内存泄漏检测 | ≥ 3.18 |

---

## 4. 需求追溯与测试覆盖矩阵

### 4.1 覆盖矩阵

| 需求编号 | 需求简述 | 测试方法 | 测试环境 | 优先级 | 对应测试用例 |
|---------|---------|---------|---------|--------|------------|
| FR-1.1 | 双物理网卡接入 | 功能测试 | 物理网卡 | P0 | TC-NETIO-001 |
| FR-1.2 | netmap 零拷贝 I/O | 性能测试 | 物理网卡 | P0 | TC-NETIO-002 |
| FR-1.3 | raw socket 回退 | 功能测试 | 测试模式 | P2 | TC-NETIO-003 |
| FR-1.4 | host 共享 NIC | 功能测试 | 物理网卡 | P1 | TC-NETIO-004 |
| FR-2.1 | L2 内部转发 (注: userspace 等效实现，见详细设计 §3.4 偏差说明) | 功能测试 | 测试模式 | P0 | TC-FWD-006 |
| FR-2.2 | 网关无 IP | 功能测试 | 测试模式 | P0 | TC-FWD-002 |
| FR-2.3 | 非 TCP 直接转发 | 功能测试 | 测试模式 | P0 | TC-FWD-001 |
| FR-2.4 | ARP 穿越 | 功能测试 | 测试模式 | P0 | TC-FWD-003 |
| FR-2.5 | MAC 地址保留 | 功能测试 | 测试模式 | P0 | TC-FWD-004 |
| — (设计衍生) | VLAN 帧支持 (802.1Q/802.1ad) | 功能测试 | 测试模式 | P1 | TC-FWD-005 |
| FR-3.1 | 三段 TCP 模型 | 功能测试 | 测试模式 | P0 | TC-PROXY-001 |
| FR-3.2 | 独立 seq/window | 抓包验证 | 测试模式 | P0 | TC-PROXY-002 |
| FR-3.3 | 五元组保留 + IP_TRANSPARENT | 抓包验证 | 测试模式 | P0 | TC-PROXY-003 |
| FR-3.4 | 每流独立处理 | 功能测试 | 测试模式 | P0 | TC-PROXY-004 |
| FR-3 (衍生) | host2→host1 反向数据流 | 功能测试 | 测试模式 | P0 | TC-PROXY-005 |
| FR-4.1 | BBR 拥塞控制 | 功能测试 | 测试模式 | P0 | TC-WANOPT-001 |
| FR-4.2 | BDP 缓冲区自动设置 | 功能测试 | 测试模式 | P0 | TC-WANOPT-002 |
| FR-4.3 | SACK 启用 | 抓包验证 | 测试模式 | P0 | TC-WANOPT-003 |
| FR-4.4 | Window Scaling | 抓包验证 | 测试模式 | P0 | TC-WANOPT-004 |
| FR-4.5 | TCP Timestamps | 抓包验证 | 测试模式 | P0 | TC-WANOPT-005 |
| FR-4.6 | 减少小包发送 | 抓包验证 | 测试模式 | P1 | TC-WANOPT-006 |
| FR-4.7 | 空闲后保持 cwnd | 功能测试 | 测试模式 | P1 | TC-WANOPT-007 |
| FR-4.8 | 长丢包恢复 | 鲁棒性测试 | 测试模式 | P1 | TC-WANOPT-008 |
| FR-4.9 | 禁用 Nagle | 抓包验证 | 测试模式 | P0 | TC-WANOPT-009 |
| FR-4.10 | PMTU 探测 | 功能测试 (测试模式仅代码审查) | 物理网卡 | P1 | TC-WANOPT-010 |
| FR-4.11 | 发送速率控制 | 功能+性能 | 测试模式 | P1 | TC-RATE-001 |
| FR-4.12 | RED 丢包 | 功能测试 | 测试模式 | P1 | TC-RATE-002 |
| FR-4.13 | RED 参数可配置 | 配置测试 | 测试模式 | P1 | TC-RATE-003 |
| FR-4.14 | 全流量速率控制 | 功能测试 | 测试模式 | P1 | TC-RATE-004 |
| FR-4.15 | TCP 优先发送 | 功能测试 | 测试模式 | P1 | TC-RATE-005 |
| FR-4.16 | 最小非TCP带宽 | 功能测试 | 测试模式 | P2 | TC-RATE-006 |
| — (设计衍生) | 速率控制锁安全 (多线程并发) | 压力测试 | 测试模式 | P1 | TC-RATE-007 |
| FR-5.1 | Option 20 协商 | 功能测试 | 测试模式 | P0 | TC-SCPS-001 |
| FR-5.2 | LAN 不启用 Option 20 | 抓包验证 | 测试模式 | P0 | TC-SCPS-002 |
| FR-5.3 | 编译开关 | 构建测试 | 开发环境 | P0 | TC-BUILD-001 |
| FR-5 (衍生) | SCPS-TP 降级协商 (对端不支持/能力无交集) | 功能测试 | 测试模式 | P0 | TC-SCPS-003 |
| FR-6.1 | 事件驱动模型 | 代码审查 | N/A | P0 | — |
| FR-6.2 | 最大并发限制 | 压力测试 | 测试模式 | P1 | TC-SESS-001 |
| FR-6.3 | 连接超时 | 功能测试 | 测试模式 | P1 | TC-SESS-002 |
| FR-6.4 | keepalive 死连接检测 + 参数可配 | 可靠性测试 | 测试模式 | P1 | TC-SESS-003 |
| FR-6.5 | session 生命周期 | 功能测试 | 测试模式 | P1 | TC-SESS-004 |
| FR-6.6 | 双向独立缓冲 | 功能测试 | 测试模式 | P1 | TC-SESS-005 |
| — (设计衍生) | session 关闭后 stale 分组丢弃 | 功能测试 | 测试模式 | P1 | TC-SESS-006 |
| FR-7.1 | 启动参数/配置文件 | 配置测试 | 测试模式 | P1 | TC-CFG-001 |
| FR-7.2 | 必选参数 | 配置测试 | 测试模式 | P1 | TC-CFG-002 |
| FR-7.3 | 可选参数 | 配置测试 | 测试模式 | P1 | TC-CFG-003 |
| — (设计衍生) | 配置参数无效值/边界值 | 配置测试 | 测试模式 | P1 | TC-CFG-004 |
| FR-7.4 | 运行时统计查询 | 功能测试 | 测试模式 | P1 | TC-STAT-001 |
| FR-8.1 | 分级日志 | 功能测试 | 测试模式 | P1 | TC-LOG-001 |
| FR-8.2 | 日志输出 | 功能测试 | 测试模式 | P1 | TC-LOG-002 |
| FR-8.3 | 统计指标 | 功能测试 | 测试模式 | P1 | TC-STAT-002 |
| FR-9.1 | SIGTERM/SIGINT 优雅关闭 | 功能测试 | 测试模式 | P0 | TC-SIG-001 |
| FR-9.2 | SIGUSR1 统计输出 | 功能测试 | 测试模式 | P0 | TC-SIG-002 |
| NFR-1.1 | 线速吞吐 | 性能测试 | 物理网卡 | P1 | TC-PERF-001 |
| NFR-1.2 | 每 session 内存可控 | 资源监测 | 物理网卡 | P1 | TC-PERF-002 |
| NFR-1.3 | 低事件延迟 | 性能测试 | 物理网卡 | P2 | TC-PERF-003 |
| NFR-2.1 | WAN 中断检测 | 可靠性测试 | 测试模式 | P1 | TC-REL-001 |
| NFR-2.2 | 内存分配失败降级 | 故障注入 | 测试模式 | P1 | TC-REL-002 |
| NFR-2.3 | 连接数超限不崩溃 | 压力测试 | 测试模式 | P1 | TC-REL-003 |
| — (设计衍生) | 快速 session churn 稳定性 | 压力测试 | 测试模式 | P1 | TC-REL-004 |
| NFR-3.1 | 仅处理 TCP | 安全测试 | 测试模式 | P1 | TC-SEC-001 |
| NFR-3.2 | 非目标原样转发 | 安全测试 | 测试模式 | P1 | TC-SEC-002 |
| NFR-4.1 | 测试模式无物理网卡 | 功能测试 | 测试模式 | P2 | TC-TM-001 |
| NFR-4.2 | 多实例并行隔离 | 功能测试 | 测试模式 | P2 | TC-TM-002 |

---

## 5. 功能测试用例详述

### 5.1 物理接口测试 (FR-1)

#### TC-NETIO-001: 双物理网卡接入 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 主机有两块可用物理网卡（如 eth3, eth4），已加载 netmap 内核模块 |
| **步骤** | 1. 启动 ipacc-ng `--lan eth3 --wan eth4 --wan-bandwidth 100 --wan-rtt 500`<br>2. 检查日志确认两块网卡打开成功<br>3. 检查混杂模式是否启用 |
| **预期结果** | LAN/WAN 网卡均成功打开，日志显示接口名和 MAC 地址，网卡处于混杂模式 |
| **验证方法** | 检查 ipacc-ng 日志输出；`ip link show eth3` / `ip link show eth4` 查看 PROMISC 标志 |

#### TC-NETIO-002: netmap 零拷贝 I/O (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | netmap 内核模块已加载，两块物理网卡可用 |
| **步骤** | 1. 启动 ipacc-ng (netmap 模式)<br>2. 从 host1 发起 iperf3 TCP 流<br>3. 监控 CPU 使用率 |
| **预期结果** | 转发正常，CPU 使用率明显低于 raw socket 模式同吞吐量场景 |
| **验证方法** | 对比 netmap vs rawsock 模式下同吞吐的 CPU 使用率（netmap 应低 30%+） |

#### TC-NETIO-003: raw socket 回退 (P2)

| 字段 | 内容 |
|------|------|
| **前置条件** | 主机无 netmap（或指定 `--io-mode rawsock`） |
| **步骤** | 1. 启动 ipacc-ng `--io-mode rawsock --lan eth3 --wan eth4 --wan-bandwidth 100 --wan-rtt 500`<br>2. 验证转发正常 |
| **预期结果** | 使用 AF_PACKET raw socket 收发，转发功能正常 |
| **验证方法** | 日志确认 "io_mode=rawsock"；iperf3 验证 TCP 连通性 |

#### TC-NETIO-004: host 共享 NIC (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | netmap generic 模式 |
| **步骤** | 1. ipacc-ng 使用 eth3 作为 LAN 口<br>2. 同时在 host 上通过 eth3 进行管理通信（如 SSH） |
| **预期结果** | ipacc-ng 正常转发的同时 host 可正常使用该网卡 |
| **验证方法** | 并发操作验证 |

### 5.2 L2 透明转发测试 (FR-2)

#### TC-FWD-001: 非 TCP 直接 L2 转发 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，gw1+gw2 已配对运行 |
| **步骤** | 1. 从 test client 发送 UDP 包到 test server（如 `iperf3 -u`）<br>2. 从 test client 发送 ICMP echo 到 test server<br>3. 在 WAN 虚拟链路上抓包 |
| **预期结果** | UDP/ICMP 包出现在 WAN 链路对端，内容原样不变（含 MAC 地址），不进入 TCP 代理 |
| **验证方法** | tcpdump 抓包对比入口和出口的 L2 帧内容；检查 ipacc-ng 日志无非 TCP 代理日志 |

#### TC-FWD-002: 网关无 IP 地址 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，gw1+gw2 已配对运行 |
| **步骤** | 1. 在 host1 上对 host2 发起 `arping`<br>2. 抓包检查 ARP 请求/响应中的 MAC 地址 |
| **预期结果** | ARP 穿越网关后到达对端，ARP 包中不出现网关的 MAC 地址（仅 host1 和 host2 的 MAC） |
| **验证方法** | tcpdump 在 test server 侧抓包，确认 ARP 请求的 sender MAC 为 host1 MAC |

#### TC-FWD-003: ARP 帧穿越 WAN (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，gw1+gw2 运行中 |
| **步骤** | 1. host1 侧 `arping -I tap0 10.0.0.2`<br>2. host2 侧 tcpdump 抓 ARP 包 |
| **预期结果** | ARP request 到达 host2，host2 回复 ARP reply 到达 host1 |
| **验证方法** | tcpdump 双向抓包，ARP 交互完整 |

#### TC-FWD-004: MAC 地址保留 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，TCP session 已建立 |
| **步骤** | 1. 从 host1 发 TCP 数据到 host2<br>2. 在 WAN 链路和 host2 侧分别抓包<br>3. 对比源 MAC / 目的 MAC |
| **预期结果** | WAN 链路上的 TCP 帧保留原始 host1→host2 的 MAC 地址（sMAC=host1, dMAC=host2），IP 地址为 host1→host2 |
| **验证方法** | tcpdump 抓包，逐字段对比 sMAC/dMAC/sIP/dIP |

#### TC-FWD-005: VLAN 帧支持 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，发送端构造 802.1Q VLAN 标记帧 |
| **步骤** | 1. 通过 scapy 发送带 VLAN tag 的 TCP SYN<br>2. 建立 session 后发送数据<br>3. 在出口抓包验证 VLAN tag<br>4. 通过 scapy 发送带 VLAN tag 的非 TCP 帧 (UDP/ARP) |
| **预期结果** | TCP 出口帧保留原始 VLAN TPID/TCI；802.1ad (0x88a8) 同样支持；非 TCP VLAN 帧同样原样透传 |
| **验证方法** | tcpdump `-e vlan` 验证 VLAN 头完整保留，TCP 和非 TCP 路径均验证 |

#### TC-FWD-006: L2 内部转发实现验证 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，gw1+gw2 配对运行 |
| **步骤** | 1. 从 client 发送非 TCP 帧 (UDP/ICMP) 到 server<br>2. 在 gw1 LAN 入口、gw1 WAN 出口、gw2 WAN 入口、gw2 LAN 出口四处抓包 |
| **预期结果** | 帧完整穿越网关对，内容逐字节保持不变（含 sMAC/dMAC/sIP/dIP）；注意设计偏差：非 TCP 在 host userspace 转发而非 LKL 内部 |
| **验证方法** | 入口/出口帧 payload md5 校验一致 |

### 5.3 三段 TCP 代理测试 (FR-3)

#### TC-PROXY-001: 完整三段 TCP 模型 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，gw1+gw2 运行中 |
| **步骤** | 1. host1 发起 TCP 连接到 host2（iperf3 或 nc）<br>2. 在 TCP1 (LAN gw1)、TCP2 (WAN)、TCP3 (LAN gw2) 三处分别抓包<br>3. 比对三段 TCP 的 seq 号 |
| **预期结果** | 三处均有完整的 SYN→SYN-ACK→ACK 三次握手；三段 seq 号各不相同（各自独立）；数据正确传输 |
| **验证方法** | tcpdump 三处抓包，对比 ISN (Initial Sequence Number) |

#### TC-PROXY-002: 独立 TCP 状态 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，TCP session 已建立 |
| **步骤** | 1. 观察 TCP1/TCP2/TCP3 的 seq/ack 号演进<br>2. 观察窗口大小变化 |
| **预期结果** | TCP1/TCP2/TCP3 的 seq 号独立演进，窗口大小独立调整（TCP2 窗口明显大于 TCP1/TCP3） |
| **验证方法** | tcpdump + Wireshark TCP stream 分析 |

#### TC-PROXY-003: 五元组保留 + IP_TRANSPARENT 验证 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，TCP session 已建立 |
| **步骤** | 1. 在 host2 侧抓包<br>2. 检查接收到的 TCP 包中的 src IP:Port<br>3. 通过 LKL syscall (getsockopt) 验证代理 socket 已设置 `IP_TRANSPARENT`<br>4. 验证代理 socket 的 local address 为非本地 host IP |
| **预期结果** | host2 收到的 TCP 包 src=host1_IP:Port, dst=host2_IP:Port，完全透明；`getsockopt(SOL_IP, IP_TRANSPARENT)` 返回 1；socket local addr 为原始 host IP |
| **验证方法** | tcpdump 对比 host1 发出的和 host2 收到的 IP 五元组；代码审查 socket option 设置路径 |

#### TC-PROXY-004: 每流独立处理 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，gw1+gw2 运行中 |
| **步骤** | 1. 同时从 host1 发起 10 条 TCP 连接到 host2（不同端口）<br>2. 验证每条流的数据正确性<br>3. 关闭其中 3 条流，验证其余 7 条不受影响 |
| **预期结果** | 每条流数据独立正确传输；关闭部分连接不影响其他连接 |
| **验证方法** | 多条 iperf3 并行，各自校验数据完整性（iperf3 内置校验） |

#### TC-PROXY-005: host2→host1 反向数据流 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，gw1+gw2 运行中，TCP session ESTABLISHED |
| **步骤** | 1. host1→host2 建立 TCP 连接<br>2. host2 主动发送 10MB 数据到 host1（iperf3 `--reverse` 或 `--bidir`）<br>3. 验证反向数据完整性和五元组保留 |
| **预期结果** | host2→host1 数据完整传输；反向五元组正确（src=host2, dst=host1）；正向和反向可同时进行（双向 iperf3 `--bidir`） |
| **验证方法** | iperf3 双向结果均无错误；抓包确认 host1 收到的 src=host2 |

### 5.4 WAN TCP 优化测试 (FR-4.1–4.10)

#### TC-WANOPT-001: BBR 拥塞控制 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，LKL 内核编译包含 `CONFIG_TCP_CONG_BBR=y` |
| **步骤** | 1. 启动 gw1+gw2，WAN 链路叠加 800ms RTT<br>2. 建立 TCP session<br>3. 通过统计输出检查 WAN socket 拥塞算法 |
| **预期结果** | WAN socket (TCP2) 使用 BBR 拥塞控制算法 |
| **验证方法** | 日志/统计输出确认；代码中 `wan_socket_setup()` 设置 `TCP_CONGESTION="bbr"` |

#### TC-WANOPT-002: BDP 缓冲区自动计算 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 配置 WAN 带宽 100Mbps, RTT 500ms |
| **步骤** | 1. 启动 gw1+gw2<br>2. 建立 TCP session<br>3. 检查 WAN socket 缓冲区大小 |
| **预期结果** | BDP = 100Mbps × 500ms / 8 = 6.25MB；socket 缓冲区 ≥ 2×BDP = 12.5MB（受限于 32MB 上限、不低于 64KB） |
| **验证方法** | 代码审查 BDP 计算公式 `BDP_BYTES(bw_bps, rtt_ms)`；`getsockopt(SO_SNDBUF/SO_RCVBUF)` 验证 |

#### TC-WANOPT-003: SACK 启用 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 1. 建立 session<br>2. WAN 链路丢包<br>3. 抓包查看 SACK 选项 |
| **预期结果** | WAN 侧 TCP 包携带 SACK permitted 选项（SYN 中）和 SACK 块（数据包中） |
| **验证方法** | tcpdump 抓 WAN 链路包，检查 TCP option kind=5（SACK）和 kind=4（SACK permitted） |

#### TC-WANOPT-004: Window Scaling 启用 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | SYN 抓包检查 TCP option |
| **预期结果** | WAN socket 的 SYN 中携带 Window Scale option (kind=3) |
| **验证方法** | tcpdump 抓 SYN 包 |

#### TC-WANOPT-005: TCP Timestamps 启用 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 抓包检查 TCP option |
| **预期结果** | WAN socket 的数据包中携带 Timestamps option (kind=8) |
| **验证方法** | tcpdump 抓包 |

#### TC-WANOPT-006: 小包合并 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，800ms RTT |
| **步骤** | 1. 从 host1 连续发送 10 个小 write (各 100 字节)<br>2. 在 WAN 链路抓包观察分段 |
| **预期结果** | WAN 链路上可见 TSO/GSO 合并后的大段（MSS 倍数），小包数量明显减少 |
| **验证方法** | tcpdump 抓包统计 WAN 侧 TCP 报文平均大小 |

#### TC-WANOPT-007: 空闲后 cwnd 保持 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，session 已建立并传输数据 |
| **步骤** | 1. 停止数据传输 10 秒<br>2. 恢复数据传输<br>3. 对比暂停前后的 cwnd 大小 |
| **预期结果** | 空闲后 cwnd 未重置为初始值（`tcp_slow_start_after_idle=0` 生效） |
| **验证方法** | ss 或 getsockopt 查看 cwnd 变化 |

#### TC-WANOPT-008: 长丢包恢复 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，800ms RTT |
| **步骤** | 1. 建立 session<br>2. WAN 链路随机丢包 5%<br>3. 传输 10MB 数据 |
| **预期结果** | 数据完整传输（iperf3 无错误），重传超时值较大（适应高时延） |
| **验证方法** | iperf3 结果无数据校验错误；tcpdump 统计重传但不过度 |

#### TC-WANOPT-009: Nagle 禁用 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 1. 连续发送小 write<br>2. 抓包查看发送间隔 |
| **预期结果** | 小包立即发送，不等待 ACK 合并（Nagle 禁用） |
| **验证方法** | tcpdump 抓包检查小包发送间隔 < 1ms |

#### TC-WANOPT-010: PMTU 探测 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 物理网卡环境（socketpair 无 PMTU 概念，测试模式下仅做代码审查） |
| **步骤** | 1. 建立 session<br>2. 传输大数据<br>3. 检查 WAN 侧 TCP MSS |
| **预期结果** | WAN socket 自动发现路径 MTU，MSS 适配 PMTU 值 |
| **验证方法** | 物理环境：`IP_MTU_DISCOVER` socket option 验证 + 抓包看 MSS；测试模式：代码审查 `IP_MTU_DISCOVER` 已在 `wan_socket_setup()` 中设置 |

### 5.5 WAN 速率控制测试 (FR-4.11–4.16)

#### TC-RATE-001: Token Bucket 速率限制 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，gw1+gw2 运行，WAN 带宽设置为 50Mbps |
| **步骤** | 1. host1 发起 iperf3 TCP 测试（尝试超过 50Mbps）<br>2. 监控 WAN 出口实际速率<br>3. 验证速率不超过 50Mbps（允许 5% 突发） |
| **预期结果** | WAN 出口速率稳定在 50Mbps 附近（不持续超过）；`rate_ctl` 统计自洽（入队总数 = 出队总数 + 丢包总数 + 队列残留） |
| **验证方法** | 速率统计输出（含 drain 出队计数）；tcpdump + pcap 统计吞吐量；统计计数器自洽性校验 |

#### TC-RATE-002: RED 丢包行为 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，WAN 带宽 50Mbps，流量超过 50Mbps |
| **步骤** | 1. 持续发流超过 WAN 带宽<br>2. 监控 RED 统计（丢包数、丢包概率）<br>3. 验证丢包概率随队列增长而增加 |
| **预期结果** | 队列超过 min_th 后开始丢包，概率线性增长；队列超过 max_th 后 100% 丢包 |
| **验证方法** | 速率控制统计输出；iperf3 重传统计 |

#### TC-RATE-003: RED 参数可配置 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 1. 以不同 RED 参数启动：`--red-min-th 20 --red-max-th 80 --red-max-p 10`<br>2. 验证 RED 行为符合配置 |
| **预期结果** | RED 丢包阈值和最大丢包概率按配置生效 |
| **验证方法** | 对比不同参数下的丢包起止点和丢包率 |

#### TC-RATE-004: 全流量速率控制 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 1. 同时发起 TCP（iperf3）+ UDP（iperf3 -u 大带宽）<br>2. 监控总出口速率 |
| **预期结果** | 总出口速率（TCP + UDP）不超过配置的 WAN 带宽 |
| **验证方法** | tcpdump 统计 TCP+UDP 总吞吐量 |

#### TC-RATE-005: TCP 优先发送 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，`--tcp-priority` 启用 |
| **步骤** | 1. 同时发送 TCP 和 UDP 流量（总速率超过 WAN 带宽）<br>2. 观察 TCP 和 UDP 各自的完成时间/吞吐量 |
| **预期结果** | TCP 流量获得优先调度（出队顺序优先），UDP 流量被延迟但不完全饿死 |
| **验证方法** | 速率统计中 TCP class 发送量占比高于非 TCP class |

#### TC-RATE-006: 最小非TCP带宽保留 (P2)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，`--tcp-priority --min-non-tcp-ratio 20` |
| **步骤** | 1. TCP 流量满载<br>2. 同时发送 UDP 流量<br>3. 观察 UDP 获得的最小带宽 |
| **预期结果** | UDP 流量至少获得 20% WAN 带宽（不低于 `min_non_tcp_ratio`） |
| **验证方法** | 统计 UDP 发送速率，确认 ≥ WAN 带宽 × 20% |

#### TC-RATE-007: 速率控制多线程锁安全 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，WAN 带宽 50Mbps |
| **步骤** | 1. 建立 32 条 TCP session<br>2. 所有流同时满带宽发送（触发 WAN poll 线程和主线程 drain 路径高并发 enqueue/dequeue）<br>3. 持续运行 10 分钟，监控无死锁、无数据竞态 |
| **预期结果** | 无死锁、无崩溃；速率控制统计计数一致（入队总数 = 出队总数 + 丢包总数 + 队列残留） |
| **验证方法** | 长时间运行后检查进程存活；统计计数器自洽性（enqueue_cnt == dequeue_cnt + drop_cnt + qlen） |

### 5.6 SCPS-TP Option 20 测试 (FR-5)

#### TC-SCPS-001: Option 20 协商 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | LKL 内核 `CONFIG_TCP_SCPS_TP=y`，ipacc-ng `--scps-tp` |
| **步骤** | 1. gw1+gw2 启动（均启用 SCPS-TP）<br>2. 建立 TCP session<br>3. 在 WAN 链路抓 TCP SYN/SYN-ACK 包 |
| **预期结果** | TCP2 的 SYN 中携带 Option 20 TLV (kind=20, length=4, 2-byte capabilities)；SYN-ACK 中确认 Option 20；统计显示 `scps_tp_negotiated` > 0 |
| **验证方法** | tcpdump 抓包检查 TCP option kind=20；SIGUSR1 统计输出 |

#### TC-SCPS-002: LAN 侧不启用 Option 20 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 同 TC-SCPS-001 |
| **步骤** | 1. 在 TCP1 (host1↔gw1 LAN) 和 TCP3 (gw2↔host2 LAN) 抓 SYN 包 |
| **预期结果** | TCP1 和 TCP3 的 SYN 中不包含 Option 20 |
| **验证方法** | tcpdump 抓包验证 |

#### TC-SCPS-003: SCPS-TP 降级协商 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | LKL 内核 `CONFIG_TCP_SCPS_TP=y` |
| **步骤** | 1. gw1 启用 SCPS-TP (`--scps-tp`)，gw2 不启用<br>2. 建立 TCP session<br>3. 在 WAN 链路抓 SYN/SYN-ACK 包<br>4. 检查统计中 `scps_tp_fallback` 计数<br>5. 验证连接正常建立，数据正常传输<br>6. 交换角色重复（gw1 不启用、gw2 启用） |
| **预期结果** | 启用方的 SYN 携带 Option 20，未启用方的 SYN-ACK 不携带 Option 20；连接成功建立；统计 `scps_tp_fallback=1`；数据传输正常（降级为标准 TCP，BBR/SACK 仍生效） |
| **验证方法** | tcpdump 抓包；SIGUSR1 统计输出；iperf3 数据完整性校验 |

### 5.7 Session 管理测试 (FR-6)

#### TC-SESS-001: 最大并发限制 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，`--max-sessions 10` |
| **步骤** | 1. 从 host1 发起 15 条 TCP 连接到 host2<br>2. 观察第 11 条的连接行为 |
| **预期结果** | 前 10 条正常建立；第 11 条被拒绝（SYN 不响应或 RST），日志输出 WARN；统计 `sessions_dropped` > 0 |
| **验证方法** | iperf3 结果统计；日志输出 |

#### TC-SESS-002: 连接超时 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，`--connect-timeout 5000`（5秒） |
| **步骤** | 1. gw1 收到 LAN SYN 后，gw2 不响应 WAN SYN（模拟 gw2 离线）<br>2. 等待超过 5 秒 |
| **预期结果** | gw1 在 5 秒后关闭该 session；统计 `sessions_timeout` > 0 |
| **验证方法** | 日志时间戳验证超时间隔；统计输出 |

#### TC-SESS-003: TCP keepalive 死连接检测 + 参数可配 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，session 已建立，`--keepalive-time 30 --keepalive-intvl 5 --keepalive-cnt 3` |
| **步骤** | 1. 断开虚拟 WAN 链路（模拟物理链路中断）<br>2. 等待 keepalive 超时（`keepalive-time + keepalive-intvl × keepalive-cnt = 30 + 5×3 = 45s`）<br>3. 通过 `getsockopt(TCP_KEEPIDLE/TCP_KEEPINTVL/TCP_KEEPCNT)` 验证 socket 参数 |
| **预期结果** | 死连接在 ~45s 后被清理；`session_registry` 中对应条目释放；日志记录；socket option 值与配置一致 |
| **验证方法** | 超时后检查 session 数量下降；日志确认清理时间；`getsockopt` 验证 keepalive 参数 |

#### TC-SESS-004: Session 生命周期（半关闭） (P1)

#### TC-SESS-004: Session 生命周期（半关闭） (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，TCP session ESTABLISHED |
| **步骤** | 1. host1 调用 `shutdown(SHUT_WR)` 半关闭<br>2. host2 仍可发送数据<br>3. 最终 host2 也关闭 |
| **预期结果** | Session 状态 ESTABLISHED → HALF_CLOSE（host1 FIN 一侧） → CLOSED（host2 也 FIN） |
| **验证方法** | 日志输出 session 状态变迁 |

#### TC-SESS-005: 双向独立缓冲 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，单向 WAN 带宽不足 |
| **步骤** | 1. host1 → host2 满带宽发送<br>2. 同时 host2 → host1 发送小数据<br>3. 验证反向数据不受正向拥塞影响 |
| **预期结果** | LAN→WAN 方向缓冲满不影响 WAN→LAN 方向数据传输；两个方向独立 |
| **验证方法** | 检查 session 的 `buf[DIR_LAN2WAN]` 和 `buf[DIR_WAN2LAN]` 独立管理 |

#### TC-SESS-006: Session 关闭后 stale 分组丢弃 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，TCP session ESTABLISHED |
| **步骤** | 1. host1 发送大数据流<br>2. 在传输中途发送 RST 立即关闭 session<br>3. 检查 LKL TX queue 中残留分组是否被丢弃<br>4. 查询统计中 `tx_stale_drop` 计数 |
| **预期结果** | session 关闭后，残留在 netdev TX queue 中的分组被查找失败丢弃；`tx_stale_drop > 0`；进程不崩溃 |
| **验证方法** | SIGUSR1 统计查询 `tx_stale_drop`；valgrind 验证关闭释放无泄漏 |

### 5.8 配置管理测试 (FR-7)

#### TC-CFG-001: 命令行参数解析 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 以完整参数启动：`ipacc-ng --test-mode --wan-bandwidth 100 --wan-rtt 500 --max-sessions 4096 --cc-algo bbr --connect-timeout 10000 --keepalive-time 60 --log-file /tmp/ipacc.log --log-level info --red-min-th 30 --red-max-th 70 --red-max-p 5 --tcp-priority --min-non-tcp-ratio 15 --scps-tp` |
| **预期结果** | 所有配置项正确解析，日志输出对应的配置值 |
| **验证方法** | 启动日志中打印的配置信息逐项核对 |

#### TC-CFG-002: 必选参数缺失 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 非测试模式 |
| **步骤** | 1. 缺少 `--wan-bandwidth` 启动<br>2. 缺少 `--lan` 启动 |
| **预期结果** | 启动失败，输出明确的错误信息，退出码非零 |
| **验证方法** | 检查退出码和 stderr |

#### TC-CFG-003: 可选参数默认值 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 以最小参数启动：`ipacc-ng --test-mode --wan-bandwidth 100 --wan-rtt 500` |
| **预期结果** | 可选参数使用文档定义默认值：`--max-sessions 4096`, `--cc-algo bbr`, `--connect-timeout 30000` 等 |
| **验证方法** | 日志输出默认值核对 |

#### TC-CFG-004: 配置参数无效值/边界值校验 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 依次以无效参数启动：<br>1. `--wan-bandwidth 0` → 应拒绝<br>2. `--wan-bandwidth -100` → 应拒绝<br>3. `--wan-rtt 0` → 应拒绝<br>4. `--wan-rtt -500` → 应拒绝<br>5. `--cc-algo no_such_algo` → 应拒绝<br>6. `--max-sessions -1` → 应拒绝<br>7. `--max-sessions 0` → 应拒绝<br>8. `--red-min-th 80 --red-max-th 20` (min > max) → 应拒绝<br>9. `--lkl-memory 0` → 应拒绝 |
| **预期结果** | 所有无效输入被拒绝，输出明确错误信息（指明哪个参数、合法范围），退出码非零 |
| **验证方法** | 检查退出码和 stderr 错误信息 |

### 5.9 日志与统计测试 (FR-8)

#### TC-LOG-001: 分级日志 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 1. 以 `--log-level debug` 启动<br>2. 执行各种操作（建立连接、传输数据、关闭）<br>3. 以 `--log-level error` 启动<br>4. 相同操作 |
| **预期结果** | debug 级别输出详细调试信息；error 级别仅输出错误；WARN 包含 session 超限/超时；INFO 包含 session 建立/关闭；ERROR 包含 I/O 失败 |
| **验证方法** | 对比不同级别的日志输出 |

#### TC-LOG-002: 日志文件输出 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 1. `--log-file /tmp/ipacc-test.log` 启动<br>2. 运行后 `kill -TERM`<br>3. 检查文件内容 |
| **预期结果** | 日志正确写入指定文件；stderr 无输出；优雅关闭日志记录完整 |
| **验证方法** | 检查文件存在且内容完整 |

### 5.10 统计查询测试 (FR-7.4, FR-8.3)

#### TC-STAT-001: SIGUSR1 统计输出 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，有活跃 session |
| **步骤** | 1. 建立 3 条 session<br>2. `kill -USR1 $(pidof ipacc-ng)`<br>3. 检查输出内容 |
| **预期结果** | 输出 active sessions=3, total sessions=3, 双向字节计数, MAC pending hits, SCPS-TP negotiated count 等 |
| **验证方法** | 核对输出字段与 `struct ipacc_stats` / `struct session_registry` 定义一致 |

#### TC-STAT-002: 连接统计准确性 (P1)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式 |
| **步骤** | 1. 成功建立 5 条连接<br>2. 故意让 2 条连接失败（对端不响应）<br>3. 查询统计 |
| **预期结果** | `sessions_established=5`, `sessions_failed=2`, `sessions_active` 反映当前实际数 |
| **验证方法** | 统计输出与实际操作对比 |

### 5.11 信号处理测试 (FR-9)

#### TC-SIG-001: SIGTERM/SIGINT 优雅关闭 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，有 5 条活跃 session |
| **步骤** | 1. 建立 session<br>2. `kill -TERM $(pidof ipacc-ng)` → 等待退出 → 检查资源释放<br>3. 重新启动，建立 session<br>4. `kill -INT $(pidof ipacc-ng)` → 等待退出 → 检查资源释放 |
| **预期结果** | SIGTERM 和 SIGINT 均触发相同关闭流程：停止 accept → 清理所有 session → 注销 tcp_hook → 关闭 netdev → 输出统计 → 退出；无 fd 泄漏、无内存泄漏 |
| **验证方法** | 日志确认关闭顺序；valgrind 验证无泄漏；`lsof` 检查 fd 已关闭 |

#### TC-SIG-002: SIGUSR1 不退出 (P0)

| 字段 | 内容 |
|------|------|
| **前置条件** | 测试模式，运行中 |
| **步骤** | `kill -USR1` 多次 |
| **预期结果** | 每次输出统计，进程继续运行不退出 |
| **验证方法** | 进程持续运行 |

### 5.12 测试模式测试 (NFR-4)

#### TC-TM-001: 测试模式无物理网卡 (P2)

| 字段 | 内容 |
|------|------|
| **前置条件** | 无物理网卡可用 |
| **步骤** | `ipacc-ng --test-mode --wan-bandwidth 100 --wan-rtt 500` |
| **预期结果** | 正常启动，使用 TAP + socketpair 替代物理网卡 |
| **验证方法** | 进程正常启动；iperf3 可建立连接 |

#### TC-TM-002: 多实例隔离 (P2)

| 字段 | 内容 |
|------|------|
| **前置条件** | 同一主机 |
| **步骤** | 启动 2 对 gw1/gw2 实例（不同 TAP 名 + socketpair） |
| **预期结果** | 两对实例各自独立工作，互不干扰 |
| **验证方法** | 两对同时运行 iperf3，各自流量正确隔离 |

---

## 6. 集成测试用例

### 6.1 端到端场景

#### TC-E2E-001: 单流 TCP 大文件双向传输 (P0)

| 字段 | 内容 |
|------|------|
| **配置** | WAN 100Mbps, RTT 800ms |
| **步骤** | 1. host1 → host2 通过 iperf3 传输 100MB 数据<br>2. host2 → host1 反方向传输 100MB（`--reverse`）<br>3. 双向同时传输（`--bidir`） |
| **预期结果** | 数据完整，iperf3 无错误；吞吐量接近 100Mbps（允许 5% 偏差）；TCP2 使用 BBR + SACK；双向时正反向吞吐独立 |
| **验证方法** | iperf3 结果报告；md5 校验双向传输文件 |

#### TC-E2E-002: WAN 高时延下吞吐验证 (P0)

| 字段 | 内容 |
|------|------|
| **配置** | WAN 100Mbps, RTT 分别 400ms / 800ms / 1500ms<br>注: 100Mbps×1500ms BDP=18.75MB，缓冲区上限 32MB 不构成瓶颈，100Mbps 接近线速可达 |
| **步骤** | 每种 RTT 配置下传输 50MB |
| **预期结果** | 吞吐量维持在 100Mbps 附近（典型值 > 85Mbps）；RTT 增大不应导致吞吐崩溃 |
| **验证方法** | iperf3 吞吐量对比；对比无代理直连的吞吐提升比例 |

#### TC-E2E-003: 多流并发传输 (P1)

| 字段 | 内容 |
|------|------|
| **配置** | WAN 100Mbps, RTT 500ms, max_sessions=64 |
| **步骤** | host1 同时发起 32 条 TCP 连接到 host2（不同端口），每条传输 10MB |
| **预期结果** | 32 条流全部成功完成；总吞吐接近 100Mbps；无 session 泄漏 |
| **验证方法** | iperf3 汇总结果；统计输出 session 计数 |

#### TC-E2E-004: 混合流量传输 (P1)

| 字段 | 内容 |
|------|------|
| **配置** | WAN 100Mbps, RTT 500ms |
| **步骤** | 同时传输 TCP 数据 + UDP 流 + ICMP ping |
| **预期结果** | TCP 数据完整；UDP 流到达（可能部分被 RED 丢弃）；ICMP 正常穿越 |
| **验证方法** | 各协议连通性测试；速率控制统计 UDP 丢包记录 |

#### TC-E2E-005: Session 建立→传输→关闭完整生命周期 (P0)

| 字段 | 内容 |
|------|------|
| **步骤** | 1. 建立连接<br>2. 发送数据<br>3. host1 主动关闭<br>4. 观察 session 状态变迁 |
| **预期结果** | FREE → ACCEPTING → CONNECTING → ESTABLISHED → HALF_CLOSE → CLOSED |
| **验证方法** | 日志或统计输出状态变迁时间戳 |

---

## 7. 非功能测试

### 7.1 性能测试 (NFR-1)

#### TC-PERF-001: 吞吐量基准 (P1)

| 字段 | 内容 |
|------|------|
| **环境** | 物理网卡 + netmap |
| **配置** | WAN 1Gbps, RTT 0ms（直连基准）<br>WAN 1Gbps, RTT 400ms<br>WAN 1Gbps, RTT 800ms |
| **步骤** | 每种配置 iperf3 单流传输 60 秒 |
| **度量** | 吞吐量 (Gbps)；CPU 使用率；中断数 |
| **目标** | 零时延吞吐 > 0.9 Gbps；400ms RTT 吞吐 > 0.45 Gbps；800ms RTT 吞吐 > 0.22 Gbps |

**性能目标推导依据：** session 缓冲区上限 `SESS_BUF_MAX = 32MB`（详细设计 §3.7.1）构成 TCP receive window 硬上限：
- 400ms RTT: 理论最大 = 32MB / 0.4s = 640Mbps，保守目标 450Mbps（效率系数 ~0.7）
- 800ms RTT: 理论最大 = 32MB / 0.8s = 320Mbps，保守目标 220Mbps（效率系数 ~0.7）

若后续提升 SESS_BUF_MAX（如增至 64MB），需同步更新此目标值。当前目标为 32MB 缓冲区约束下的可达值。

#### TC-PERF-002: 多流吞吐 (P2)

| 字段 | 内容 |
|------|------|
| **配置** | WAN 1Gbps, RTT 400ms, 10/50/100 并发流 |
| **度量** | 总吞吐量、per-flow 公平性 |
| **目标** | 总吞吐 > 0.8 Gbps；流间公平性偏差 < 20% |

#### TC-PERF-003: 内存占用 (P1)

| 字段 | 内容 |
|------|------|
| **配置** | max_sessions=4096, WAN 100Mbps, RTT 500ms |
| **步骤** | 逐步建立 session，每 100 条记录 RSS |
| **度量** | RSS 增长是否线性；每 session 内存是否接近 2×BDP×2（双向） |
| **目标** | 每 session 内存偏差不超过预算 30% |

### 7.2 可靠性测试 (NFR-2)

#### TC-REL-001: WAN 链路中断恢复 (P1)

| 字段 | 内容 |
|------|------|
| **步骤** | 1. 建立 10 条 session<br>2. 断开 WAN 虚拟链路<br>3. 等待 keepalive 超时<br>4. 检查 session 清理<br>5. 恢复链路<br>6. 建立新 session |
| **预期结果** | 所有死连接在 keepalive 超时后清理；链路恢复后新连接可正常建立 |
| **验证方法** | session 计数归零后重建成功 |

#### TC-REL-002: 内存压力测试 (P1)

| 字段 | 内容 |
|------|------|
| **步骤** | 设置较小 LKL 内存（`--lkl-memory 16`），max_sessions=1000，持续建立连接<br>注：测试模式下 16MB LKL 内存可能仍足够容纳所有 session，需结合内核内存压力注入（如 `stress-ng --vm` 占用 host 内存间接施压）才能有效触发内存分配失败路径 |
| **预期结果** | 内存不足时关闭对应连接、记录日志；不影响其他正常连接；不崩溃 |
| **验证方法** | 无 SIGSEGV/SIGABRT；ERROR 日志记录内存失败 |

#### TC-REL-003: 24 小时长稳测试 (P1)

| 字段 | 内容 |
|------|------|
| **环境** | 测试模式或物理网卡 |
| **配置** | WAN 50Mbps, RTT 400ms, max_sessions=100 |
| **步骤** | 持续建立/拆除连接（每 60 秒一批），每批 5 条流各传输 10MB |
| **度量** | 24 小时后内存是否增长；是否有 fd 泄漏；进程是否存活 |
| **目标** | 内存增长 < 5%；fd 数量恒定；进程不退出 |

#### TC-REL-004: 快速 session churn 稳定性 (P1)

| 字段 | 内容 |
|------|------|
| **环境** | 测试模式 |
| **配置** | WAN 100Mbps, RTT 50ms, max_sessions=256 |
| **步骤** | 以每秒 20 条的速度持续创建/销毁 session（每条传输 1MB 后关闭），持续 10 分钟 |
| **度量** | 内存碎片化（RSS vs 理论预算偏差）；session_alloc/session_free 计数自洽；无 double-free / use-after-free |
| **目标** | 全部 session 正常建立/关闭；无内存泄漏；无崩溃；session registry count 正确归零 |

### 7.3 安全测试 (NFR-3)

#### TC-SEC-001: 非 TCP 流量不被篡改 (P1)

| 字段 | 内容 |
|------|------|
| **步骤** | 发送已知内容的 UDP 包、ICMP 包，抓包比对入口和出口 |
| **预期结果** | UDP/ICMP 包内容逐字节相同（含 IP 头和 MAC 地址） |
| **验证方法** | scapy 构造特定 payload，抓包 md5 校验 |

#### TC-SEC-002: 网关不可发现 (P1)

| 字段 | 内容 |
|------|------|
| **步骤** | 1. 从 host1 对网关所在网段做端口扫描<br>2. 尝试 ping 网关 IP（如果有）<br>3. 抓包看是否有来自网关的响应 |
| **预期结果** | 网关不响应任何探测（无 IP 地址）；对 host1 和 host2 完全透明 |
| **验证方法** | nmap 扫描无结果 |

---

## 8. 异常与边界测试

### 8.1 异常输入测试

| 用例 | 输入 | 预期 |
|------|------|------|
| TC-ERR-001 | 畸形以太网帧（长度 < 14） | 丢弃，不崩溃 |
| TC-ERR-002 | IP 分片到达 | 正常重组或透明转发（取决于实现） |
| TC-ERR-003 | TCP option 溢出（SYN 满载 option） | 正常处理，Option 20 可能被挤出但连接仍建立 |
| TC-ERR-004 | 端口 0 的 TCP 连接 | 正常拒绝 |
| TC-ERR-005 | 重复 SYN（重传） | 正确处理重复 SYN，不创建重复 session |
| TC-ERR-006 | RST 包处理 | 立即关闭对应 session，不泄漏 |
| TC-ERR-007 | 乱序到达的 TCP 包 | 依赖 LKL 协议栈正常重排 |
| TC-ERR-008 | 错误的 IP checksum | 依赖 LKL 协议栈丢弃 |
| TC-ERR-009 | VLAN 双层嵌套 (QinQ) | 识别最外层 VLAN，内层透传 |
| TC-ERR-010 | 配置值越界（如 max-sessions=0） | 拒绝启动，输出明确错误信息 |
| TC-ERR-011 | tcp_hook 注册失败 (nd_id 无效/LKL 内核未 patch) | 初始化阶段退出，日志记录错误原因 |
| TC-ERR-012 | MAC pending 表满 (>256 SYN 未完成 accept) | 第 257 个 SYN 被丢弃，统计 `mac_pending_overflow++`，日志 WARN |

### 8.2 边界条件测试

| 用例 | 条件 | 预期 |
|------|------|------|
| TC-BND-001 | 单字节 TCP payload | 正常传输 |
| TC-BND-002 | TCP window size = 0 (零窗口) | 暂停发送，等待窗口更新 |
| TC-BND-003 | WAN RTT = 0（直连） | 正常转发，速率控制仍生效 |
| TC-BND-004 | WAN RTT = 3000ms（极端） | 连接可建立，超时参数需适配 |
| TC-BND-005 | Buffer = SESS_BUF_MAX (32MB) | 不越界 |
| TC-BND-006 | 最大帧长 (IPACC_MAX_FRAME=1522) | 正常处理 |
| TC-BND-007 | session count = 0 时统计查询 | 不崩溃，输出零值 |
| TC-BND-008 | LKL cmdline `tcp_slow_start_after_idle=0` 生效 | TC-WANOPT-007 已验证 cwnd 不重置 |
| TC-BND-009 | LKL cmdline `mem=<N>M` 限制生效 | 检查 LKL 内核可用内存不超配置值 |
| TC-BND-010 | `--cc-algo cubic` (备选算法) | WAN socket 正确设置为 CUBIC 而非 BBR |
| TC-BND-011 | LKL 内核未 patch (CONFIG_LKL_TCP_PROXY=n) | ipacc-ng 启动时检测并记录 WARN；tcp_hook 注册失败，退出码非零 |
| TC-BND-012 | LKL 内核未 patch (CONFIG_TCP_SCPS_TP=n)，使用 `--scps-tp` | 启动时检测，记录 WARN "SCPS-TP not supported by kernel"，setsockopt 返回 -1，连接仍建立 |

---

## 9. 回归测试策略

### 9.1 触发条件

以下变更必须执行完整回归：

- 修改 `lkl_proxy.c`（代理核心）
- 修改 `netio_netmap.c` 或 `netio_rawsock.c`（I/O 路径）
- 修改 `rate_ctl.c`（速率控制）
- 修改 LKL 内核 patch（`tcp_input.c`, `tcp_output.c`, `inet_hashtables.c`）
- 修改 `session.c`（session 管理）
- 新增内核配置选项

### 9.2 回归测试套件（最小集）

| 套件 | 用例 | 耗时 |
|------|------|------|
| 冒烟测试 | TC-PROXY-001, TC-PROXY-005, TC-FWD-001, TC-SCPS-001, TC-SIG-001 | ~3 min |
| 核心功能 | 所有 P0 用例 (19 项) | ~20 min |
| 完整回归 | 所有 P0+P1 用例 (52 项) | ~60 min |

---

## 10. 测试自动化

### 10.1 自动化框架

推荐基于 shell 脚本 + Python (pytest) 的测试框架：

```
tools/lkl/tests/
├── run_tests.sh              # 测试入口脚本
├── conftest.py               # pytest 配置 + fixture（启动/停止 ipacc-ng 实例）
├── test_proxy.py             # TCP 代理功能测试
├── test_forward.py           # L2 转发功能测试
├── test_rate_ctl.py          # 速率控制测试
├── test_scps.py              # SCPS-TP Option 20 测试
├── test_signal.py            # 信号处理测试
├── test_config.py            # 配置测试
├── test_integration.py       # 集成测试
├── utils.py                  # 测试工具函数（iperf3 封装、抓包解析等）
└── fixtures/
    ├── tc_netem_setup.sh     # WAN 时延模拟设置
    └── tap_setup.sh          # TAP 设备创建
```

### 10.2 代码覆盖率采集

LKL 是嵌入式内核 library，标准 userspace gcov 无法直接使用。覆盖率采集方案：

- **关键模块单元覆盖率**：提取 `lkl_proxy.c`、`rate_ctl.c`、`session.c`、`classify.c` 的纯逻辑函数，在 host 环境下独立编译桩测试（不依赖 LKL 内核符号）
- **集成覆盖率**：LKL 内核编译时启用 `CONFIG_GCOV_KERNEL`（若内核支持），配合 `gcov-kernel` 或手动解析 `/sys/kernel/debug/gcov/` 获取
- **备选方案**：使用 `kcov`（若 LKL 内核支持）进行基于 fuzzing 的覆盖率统计
- **最低要求**：若无内核覆盖率工具，至少通过函数级代码审查确认热点路径已覆盖

### 10.3 CI 集成建议

```yaml
# 示例 .github/workflows/test.yml
test:
  runs-on: ubuntu-22.04
  steps:
    - uses: actions/checkout@v3
    - name: Build ipacc-ng
      run: make -C tools/lkl ARCH=lkl KCONFIG=basic_defconfig
    - name: Smoke Test
      run: cd tools/lkl/tests && ./run_tests.sh --smoke
    - name: Core Functional Test
      run: cd tools/lkl/tests && ./run_tests.sh --core
```

---

## 11. 测试时间表与资源

### 11.1 测试阶段

| 阶段 | 内容 | 预估工时 | 前置条件 |
|------|------|---------|---------|
| Phase 1 | 单元/组件测试（测试模式） | 3 人日 | ipacc-ng 编译通过 |
| Phase 2 | 系统功能测试（测试模式） | 6 人日 | Phase 1 通过 |
| Phase 3 | 系统功能测试（物理网卡） | 3 人日 | 物理网卡 + netmap 环境就绪 |
| Phase 4 | 性能测试 | 3 人日 | 物理网卡 + netmap + 专用测试仪 |
| Phase 5 | 压力/长稳测试（含 churn） | 4 人日 | Phase 3 通过 |
| Phase 6 | 回归测试 | 每轮 0.5 人日 | 代码变更 |

### 11.2 资源需求

| 资源 | 数量 | 配置 |
|------|------|------|
| 开发机 | 1 | 任意 x86_64 Linux |
| 性能测试机 | 2 | x86_64, ≥ 2 块物理网卡, netmap 支持, ≥ 8GB RAM |
| 测试网卡 | 4 | 支持 netmap 的物理网卡（如 Intel X520/X710） |

---

## 12. 风险与缓解

| 风险 | 概率 | 影响 | 缓解措施 |
|------|------|------|---------|
| 物理网卡环境不可用 | 中 | 高 | 优先完成测试模式全部用例；物理网卡测试可在后期补充 |
| 测试模式下行为与 netmap 模式不同 | 低 | 中 | 关键路径用例在两种模式下均验证 |
| LKL 内核 patch 未合并导致功能缺失 | 高 | 高 | 启动时检测关键内核特性，缺失时跳过对应 test case 并标记 SKIP |
| 高时延模拟不准确 | 低 | 低 | `tc netem` 相对可靠；物理测试时使用卫星链路模拟器 |
| SCPS-TP Option 20 对端不支持 | 中 | 低 | 设计上支持降级（FR-5 兜底），测试覆盖降级路径 |
| RED 参数调优未完成 | 中 | 中 | 使用设计文档默认值先通测，调优作为单独测试轮次 |

---

## 13. 暂停/退出准则

### 13.1 暂停准则

- 任一 P0 用例连续失败 3 次
- 出现数据损坏（校验和错误）或内核崩溃
- 内存泄漏超过 10%/小时

### 13.2 退出准则

| 准则 | 目标 |
|------|------|
| P0 用例通过率 | 100% |
| P1 用例通过率 | 100% |
| P2 用例通过率 | ≥ 95% |
| 24 小时长稳测试 | 无内存泄漏、无 fd 泄漏、无崩溃 |
| 性能达标 | 零时延吞吐 > 0.9 Gbps；高时延吞吐不低于目标 |
| 代码覆盖率（关键模块） | `lkl_proxy.c` > 80%, `rate_ctl.c` > 75%, `session.c` > 80% |

---

## 14. 缺陷管理

- 所有 P0/P1 缺陷必须在发布前修复并回归
- P2 缺陷需评估影响，可在发布说明中记录已知问题
- P3 缺陷记录到 backlog 后续修复

缺陷严重级别：

| 级别 | 定义 | 示例 |
|------|------|------|
| Blocker | 系统不可用、数据损坏 | 转发环崩溃、数据内容错误 |
| Critical | 核心功能不可用 | TCP 代理无法建立连接 |
| Major | 功能可用但有明显缺陷 | RED 丢包概率计算不准 |
| Minor | 边缘场景问题 | 日志格式不美观 |
| Trivial | 不影响功能 | 注释拼写错误 |

---

## 15. 附录

### A. 测试模式快速启动脚本（fork 方式，推荐）

```bash
#!/bin/bash
# quick_test.sh — fork 方式启动一对 ipacc-ng 实例进行手动测试
# 参考详细设计 §6.3 测试模式架构

set -e

GW1_LOG=/tmp/gw1.log
GW2_LOG=/tmp/gw2.log
WAN_BW=100           # Mbps
WAN_RTT=500          # ms
WAN_RTT_HALF=250     # ms (单向，tc netem 叠加在 WAN 链路)

# 1. 创建 WAN 虚拟链路 (socketpair)
#    由父进程创建，fork 后 gw1/gw2 各自继承一端
#    注意：实际测试中 socketpair 在 test harness 内部创建并通过 fd 传递

# 2. 创建 LAN 侧 TAP 设备
ip tuntap add dev ipacc-tap0 mode tap
ip tuntap add dev ipacc-tap1 mode tap
ip link set ipacc-tap0 up
ip link set ipacc-tap1 up

# 3. 分别在隔离网络命名空间中配置 client/server
ip netns add client_ns
ip netns add server_ns
ip link set ipacc-tap0 netns client_ns
ip link set ipacc-tap1 netns server_ns
ip netns exec client_ns ip addr add 10.0.0.1/24 dev ipacc-tap0
ip netns exec client_ns ip link set ipacc-tap0 up
ip netns exec server_ns ip addr add 10.0.0.2/24 dev ipacc-tap1
ip netns exec server_ns ip link set ipacc-tap1 up

# 4. 启动 gw1/gw2 (由外部 test harness fork 管理)
#    此处仅为示意，实际由 pytest fixture 控制生命周期
echo "=== 启动 gw1 ==="
./ipacc-ng --test-mode --wan-bandwidth $WAN_BW --wan-rtt $WAN_RTT \
    --log-file $GW1_LOG --log-level debug &
GW1_PID=$!

echo "=== 启动 gw2 ==="
./ipacc-ng --test-mode --wan-bandwidth $WAN_BW --wan-rtt $WAN_RTT \
    --log-file $GW2_LOG --log-level debug &
GW2_PID=$!

echo "gw1 PID: $GW1_PID"
echo "gw2 PID: $GW2_PID"
echo "Logs: $GW1_LOG, $GW2_LOG"

# 5. 执行基本连通性验证
sleep 2
echo "=== 运行基本连通性测试 ==="
ip netns exec client_ns ping -c 3 10.0.0.2 || echo "WARN: ping failed"

echo "=== 运行 iperf3 TCP 测试 ==="
ip netns exec server_ns iperf3 -s -D
sleep 1
ip netns exec client_ns iperf3 -c 10.0.0.2 -t 10

# 6. 清理
echo "=== 优雅关闭 ==="
kill -TERM $GW1_PID $GW2_PID 2>/dev/null
wait $GW1_PID $GW2_PID 2>/dev/null

ip netns del client_ns 2>/dev/null
ip netns del server_ns 2>/dev/null
ip link del ipacc-tap0 2>/dev/null
ip link del ipacc-tap1 2>/dev/null

echo "=== 测试完成 ==="
```

### B. WAN 时延模拟 (tc netem)

```bash
# 在 gw1↔gw2 之间的虚拟链路上叠加单向 400ms 时延
tc qdisc add dev <wan-veth> root netem delay 400ms

# 叠加时延 + 丢包
tc qdisc add dev <wan-veth> root netem delay 800ms loss 1%
```

### C. 缩略语

| 缩写 | 全称 |
|------|------|
| BBR | Bottleneck Bandwidth and Round-trip propagation time |
| BDP | Bandwidth-Delay Product |
| RED | Random Early Detection |
| SACK | Selective Acknowledgment |
| SCPS-TP | Space Communications Protocol Standards — Transport Protocol |
| TLV | Type-Length-Value |
| PMTU | Path Maximum Transmission Unit |
| TSO | TCP Segmentation Offload |
| GSO | Generic Segmentation Offload |
