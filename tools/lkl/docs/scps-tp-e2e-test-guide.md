# SCPS-TP ipacc-ng E2E 测试计划与执行步骤

## 1. 概述

本文档描述 ipacc-ng 端到端集成测试的完整执行计划与操作步骤。测试目标是验证 ipacc-ng 透明 TCP 代理网关在高时延 WAN 场景下的功能和稳定性。

### 参考文档

| 文档 | 路径 | 关系 |
|------|------|------|
| 需求分析 v2 | `tools/lkl/docs/scps-tp-requirements-analysis.md` | 被测功能需求来源 |
| 测试策略与计划 | `tools/lkl/docs/scps-tp-test-strategy-plan.md` | 本文档的上层策略文档，定义完整的分层测试策略 |
| 验收测试用例 | `tools/lkl/docs/scps-tp-acceptance-tests.md` | 本文档的验收标准来源，定义 Gherkin 格式的逐条验收场景 |
| 概要设计 v3 | `tools/lkl/docs/scps-tp-high-level-design.md` | 系统架构参考 |
| 详细设计 v3 | `tools/lkl/docs/scps-tp-detailed-design.md` | 实现细节参考 |

> **文档定位**: 本文档是连接"测试策略计划"与"验收测试用例"的执行层文档。策略计划定义测什么、怎么分层；验收用例定义每条需求的通过标准；本文档定义具体如何执行、操作步骤和故障排查。

### 测试拓扑

```
client_ns (10.0.0.1) <--veth--> [gw1: ipacc-ng] <--socketpair--> [delay_relay] <--socketpair--> [gw2: ipacc-ng] <--veth--> server_ns (10.0.0.2)
                                    |                                                       |
                                    |<-------------------- WAN (RTT 时延) ----------------->|
```

- 网关成对部署，无 IP 地址（纯 L2 bump-in-the-wire）
- WAN 链路通过独立 `delay_relay` 进程模拟双向 RTT 时延（默认 500ms，可配 400-1500ms，支持抖动和丢包）
- delay_relay 部署方式：parent 进程创建两个 socketpair（sv1 和 sv2），fork 后 delay_relay 子进程持有 sv1[0] 和 sv2[0]，gw1 持有 sv1[1]，gw2 持有 sv2[1]；delay_relay 双向转发：从 sv1[0] 收到的分组在半 RTT 后写入 sv2[0]，反之亦然
- LAN 侧使用 veth pair + 网络命名空间隔离 client/server（pytest fixture），或 TAP 设备（手动搭建）
- 测试数据使用 iperf3 生成

---

## 2. 前置条件

### 2.1 系统要求

| 项目 | 要求 |
|------|------|
| 操作系统 | x86_64 Linux |
| 权限 | root（创建 veth/TAP、netns 需要） |
| 物理网卡 | 不需要（测试模式使用虚拟链路） |

### 2.2 依赖工具

| 工具 | 用途 | 安装 |
|------|------|------|
| iperf3 (>= 3.9) | TCP 吞吐量测试 | `apt install iperf3` |
| ip (iproute2 >= 5.0) | 网络命名空间和 veth/TAP 管理 | 系统自带 |
| tcpdump | 抓包验证 | `apt install tcpdump` |
| python3 | E2E 测试框架 | 系统自带 |
| pytest | Python 测试运行器 | `pip install pytest` |
| scapy (>= 2.4) | 构造自定义包（异常 TCP、VLAN 帧） | `pip install scapy` |
| valgrind (>= 3.18) | 内存泄漏检测 | `apt install valgrind` |
| tc (iproute2) | netem 时延/丢包模拟（备选方案） | 系统自带 |
| arping | ARP 连通性测试（手动搭建时使用） | `apt install iputils-arping` |

### 2.3 编译产物

| 文件 | 路径 | 说明 |
|------|------|------|
| ipacc-ng | `tools/lkl/ipacc-ng/ipacc-ng` | 主程序 |
| boot | `tools/lkl/boot` | LKL 内核镜像 |

编译命令（遵循 CLAUDE.md 约定）：

```bash
# 首次编译（.config 不存在时）
make -C tools/lkl ARCH=lkl KCONFIG=basic_defconfig -j12

# 后续增量编译（.config 已存在时直接 make，不需要重新 basic_defconfig）
make -C tools/lkl ARCH=lkl -j12

# 注意：不要删除 tools/lkl/kernel.config，删除后需 touch tools/lkl/Makefile.autoconf 触发重新生成
```

---

## 3. 测试分层

采用分层递进策略，自底向上验证：

| 层级 | 类型 | 测试数量 | 执行环境 | 运行方式 |
|------|------|---------|---------|---------|
| L1 单元测试 | 8 个 C 模块级测试 | 109 条 | 开发机 | `./run_tests.sh --smoke` 或 `--core` 或 `--all` |
| L2 组件测试 | 5 个 C 集成测试 | 32 条 | 开发机，测试模式 | `./run_tests.sh --core` 或 `--all` |
| L3 系统测试 | 7 个 Python E2E 文件 | ~40 条 | 开发机，pytest + 虚拟链路 | `./run_tests.sh --e2e` 或 `--core` 或 `--all` |
| L4 性能测试 | 吞吐/时延基准 | — | 物理网卡 + netmap | 手动执行 |
| L5 压力测试 | 长稳/极限/churn | — | 专用环境 | 手动执行 |

---

## 4. 测试运行模式

### 4.1 快速命令参考

```bash
cd tools/lkl/tests

# 检查前置条件
./run_tests.sh --check-prereq

# 列出所有测试
./run_tests.sh --list

# 冒烟测试 (~3 min): C 单元测试 + smoke 标记 E2E 子集
./run_tests.sh --smoke

# 核心功能测试 (~20 min): C 单元 + C 集成 + 全部 Python E2E
./run_tests.sh --core

# 仅 Python E2E (~10 min)
./run_tests.sh --e2e

# 全量测试 (~30 min): C 单元 + C 集成 + 全部 Python E2E
./run_tests.sh --all
```

### 4.2 环境变量

```bash
export E2E_WAN_BW=100      # WAN 带宽 Mbps (默认 100)
export E2E_WAN_RTT=500      # WAN 时延 ms (默认 500)
export E2E_WAN_LOSS=0       # WAN 随机丢包率 % (默认 0)
export E2E_WAN_JITTER=0     # WAN 随机抖动 ms (默认 0)
```

---

## 5. 详细执行步骤

### Phase 1: 清理残留（每次测试前必须执行）

> 以下命令可在任意目录执行（使用绝对路径引用）。

> **WARNING**: 以下清理命令会杀死本机**所有** ipacc-ng 和 delay_relay 进程。如果本机运行着非测试用途的 ipacc-ng 实例，请不要执行此清理步骤，改为手动筛选特定测试进程。

```bash
# 1) 先尝试优雅关闭
pkill -TERM ipacc-ng 2>/dev/null || true
pkill -TERM -f delay_relay 2>/dev/null || true
sleep 1

# 2) 强制清理残留（SIGKILL 确保无残留阻塞下次测试）
#    注：若 pkill 不可用（精简发行版），可用 killall 替代
pkill -9 ipacc-ng 2>/dev/null || killall -9 ipacc-ng 2>/dev/null || true
pkill -9 -f delay_relay 2>/dev/null || killall -9 delay_relay 2>/dev/null || true

# 3) 清理测试用的网络命名空间
for ns in e2e_client_ns e2e_server_ns; do
    ip netns del "$ns" 2>/dev/null || true
done

# 4) 清理 TAP/veth 设备
for dev in ipacc-tap0 ipacc-tap1 e2e-tap0 e2e-tap1; do
    ip link del "$dev" 2>/dev/null || true
done

# 5) 清理临时文件
rm -f /tmp/ipacc-e2e-*.log /tmp/ipacc-test-*.conf /tmp/ipacc-e2e-*.pcap /tmp/ipacc-e2e-test-*.bin
```

### Phase 2: 编译

> 以下命令在**项目根目录** (`/home/milo/linux-lkl.cc`) 执行。

```bash
# 编译 ipacc-ng 和 LKL 内核
# 注：KCONFIG=basic_defconfig 直接引用 arch/lkl/configs/basic_defconfig，无需先 make basic_defconfig
make -C tools/lkl ARCH=lkl KCONFIG=basic_defconfig -j12

# 编译 C 单元测试
make -C tools/lkl/tests/unit clean all

# 编译 C 集成测试
make -C tools/lkl/tests/integration clean all
```

### Phase 3: 前置检查

```bash
cd tools/lkl/tests
./run_tests.sh --check-prereq
```

确认所有项目显示 OK，特别是：
- root 权限（非 root 时 C 测试仍可运行，Python E2E 会跳过）
- `--test-mode` 和 `--wan-fd` 标志被 ipacc-ng 识别（确认 test mode 编译使能）

### Phase 4: 冒烟测试

```bash
./run_tests.sh --smoke
```

冒烟测试包含：
- 全部 8 个 C 单元测试
- E2E 冒烟标记子集（pytest markers: `smoke`, `e2e_smoke`）

预期：全部 PASS，耗时至多 3 分钟。

### Phase 5: Python E2E 测试

```bash
./run_tests.sh --e2e
```

执行 7 个 Python E2E 测试文件：

| 文件 | 验证内容 | 对应验收用例 |
|------|---------|-------------|
| `test_integration.py` | TC-E2E-001~005: 单流双向传输、高时延吞吐、32 流并发、混合流量、Session 生命周期 | FR-3.1~3.4, FR-6.5, NFR-1.1 |
| `test_proxy.py` | 三段 TCP 代理模型（TCP1/TCP2/TCP3 独立、ISN 无关、地址保留） | FR-3.1~3.4 |
| `test_forward.py` | L2 转发：ICMP/UDP 穿透、ARP 穿越、MAC 地址保留、网关无 IP | FR-2.1~2.5 |
| `test_rate_ctl.py` | Token Bucket 限速、RED 丢包、TCP 优先调度、非 TCP 最小带宽 | FR-4.11~4.16 |
| `test_scps.py` | SCPS-TP Option 20 协商、LAN 侧禁用、降级协商、编译开关 | FR-5.1~5.3 |
| `test_signal.py` | SIGTERM/SIGINT 优雅关闭、SIGUSR1 统计输出 | FR-9.1~9.2 |
| `test_config.py` | CLI 参数解析、默认值、边界值/无效值校验、配置文件加载 | FR-7.1~7.4 |

预期：所有 P0/P1 用例 PASS，部分 P2 可 SKIP。

### Phase 6: 全量测试

```bash
./run_tests.sh --all
```

执行 C 单元 + C 集成 + Python E2E 的全部测试。

---

## 6. E2E 测试用例详述

### TC-E2E-001: 单流 TCP 双向传输 (P0)

| 配置 | WAN 100Mbps, RTT 800ms |
|------|------------------------|
| BDP 分析 | BDP = 100Mbps × 0.8s = 10MB；socket buffer 2×BDP = 20MB < SESS_BUF_MAX(32MB)，buffer 不构成瓶颈 |
| 步骤 | 1. host1→host2 iperf3 传输 100MB<br>2. host2→host1 反向 100MB (`--reverse`)<br>3. 双向同时传输 (`--bidir`) |
| 验收标准 | 数据完整（iperf3 无错误，md5 校验一致）；吞吐 >= 85Mbps (>= 85% 线速，参考 acceptance-tests.md NFR-1.1)；BBR + SACK 生效 |

### TC-E2E-002: WAN 高时延吞吐 (P0)

| 配置 | WAN 100Mbps, RTT = 400ms / 800ms / 1500ms |
|------|--------------------------------------------|
| BDP 分析 | 400ms: BDP=5MB, 800ms: BDP=10MB, 1500ms: BDP=18.75MB。1500ms 下 socket buffer 2×BDP=37.5MB 略超 SESS_BUF_MAX(32MB)，实际可用 buffer=32MB，理论最大吞吐=32MB/1.5s≈170Mbps>100Mbps 线速，不构成瓶颈 |
| 步骤 | 每种 RTT 配置下传输 50MB |
| 验收标准 | 吞吐维持 > 85Mbps；RTT 增大不应导致吞吐崩溃；对比无代理直连的吞吐提升比例 |

### TC-E2E-003: 32 流并发 (P1)

| 配置 | WAN 100Mbps, RTT 500ms, max_sessions=64 |
|------|----------------------------------------|
| 步骤 | 32 条 TCP 连接同时传输各 10MB |
| 验收标准 | 全部成功完成；总吞吐接近 100Mbps；无 session 泄漏（测试结束后 active_sessions=0）；流间公平性偏差 < 20% |
| 对应 | FR-3.4（每流独立处理）, FR-6.2（并发限制）, NFR-1.3（高并发不降吞吐） |

### TC-E2E-004: 混合流量 (P1)

| 配置 | WAN 100Mbps, RTT 500ms |
|------|------------------------|
| 步骤 | TCP 数据 + UDP 流 (iperf3 -u) + ICMP ping 同时传输 |
| 验收标准 | TCP 数据完整；UDP 到达（可能被 RED 丢弃部分）；ICMP 正常穿越（ping 有回复）；TCP 和 非 TCP 均不被对方阻塞 |
| 对应 | FR-2.3（非 TCP L2 转发）, FR-4.14（全流量速率控制）, NFR-3.2（非目标流量正常转发） |

### TC-E2E-005: Session 生命周期 (P0)

| 步骤 | 建立连接 → 传输数据 → host1 主动关闭（FIN） → host2 关闭 |
|------|----------------------------------------------------------|
| 验收标准 | FREE → ACCEPTING → CONNECTING → ESTABLISHED → HALF_CLOSE → CLOSED；每个状态变迁有时间戳日志；CLOSED 后 session 内存和 fd 均已释放 |
| 对应 | FR-6.5 |

> **注**: 以下场景属于 Session 生命周期范畴但由 `test_signal.py` 独立覆盖：RST 立即清理（@FR-6.5 Scenario 3，不等待对端确认）；半关闭状态下反向数据仍可中继（@FR-6.5 Scenario 2）。Stale 分组丢弃（TC-SESS-006）在 C 集成测试 `test_data_path` 中覆盖。

---

## 7. E2E 核心 Fixture（conftest.py）

测试环境由 `conftest.py` 中的 pytest fixture 自动搭建和拆除：

| Fixture | Scope | 功能 | 实现方式 |
|---------|-------|------|---------|
| `test_prerequisites` | session | root 权限、ipacc-ng 二进制、LKL 内核、test-mode 支持 | 进程启动前检查 |
| `tap_pair` | function | 创建 veth pair + 两个隔离网络命名空间 (e2e_client_ns, e2e_server_ns) | `ip link add ... type veth` |
| `delay_relay` | function | 在 WAN 路径上引入双向时延/丢包/抖动 | 独立子进程，socketpair 间排队延迟释放 |
| `gateway_pair` | function | 启动 gw1 和 gw2 两个 ipacc-ng 实例（--test-mode） | subprocess.Popen，注入 WAN fd |
| `iperf3_server` | function | 在 server_ns 中启动 iperf3 服务端 | `ip netns exec server_ns iperf3 -s` |
| `e2e_env` | function | 组合 fixture，返回所有 E2E 测试所需的句柄 | 依赖上述全部 fixture |

Fixture 依赖链（pytest 自动按拓扑顺序解析）：

```
test_prerequisites
  └── tap_pair
        ├── delay_relay (依赖 socketpair)
        │     └── gateway_pair (依赖 delay_relay + tap_pair)
        │           └── iperf3_server (依赖 gateway_pair + tap_pair)
        └── e2e_env (组合以上全部)
```

---

## 8. 测试环境搭建（手动方式）

如果不使用 pytest fixture，可手动搭建测试环境：

```bash
#!/bin/bash
set -e

WAN_BW=100           # Mbps
WAN_RTT=500          # ms (双向总时延)
WAN_RTT_HALF=250     # ms (单向时延)

# 1. 创建 LAN 侧 veth pairs
ip link add e2e-veth0 type veth peer name e2e-veth0-peer
ip link add e2e-veth1 type veth peer name e2e-veth1-peer
ip link set e2e-veth0 up
ip link set e2e-veth1 up
ip link set e2e-veth0-peer up
ip link set e2e-veth1-peer up

# 2. 配置 client/server 网络命名空间
ip netns add client_ns
ip netns add server_ns
ip link set e2e-veth0-peer netns client_ns
ip link set e2e-veth1-peer netns server_ns
ip netns exec client_ns ip addr add 10.0.0.1/24 dev e2e-veth0-peer
ip netns exec client_ns ip link set e2e-veth0-peer up
ip netns exec server_ns ip addr add 10.0.0.2/24 dev e2e-veth1-peer
ip netns exec server_ns ip link set e2e-veth1-peer up

# 3. 创建 WAN socketpair 并应用时延 (备选: tc netem 代替 delay_relay)
#    方式 A: 使用 delay_relay (推荐，与 pytest fixture 一致)
#    方式 B: 在 veth 上使用 tc netem 叠加时延
#       tc qdisc add dev e2e-veth0 root netem delay "${WAN_RTT_HALF}ms"
#       tc qdisc add dev e2e-veth1 root netem delay "${WAN_RTT_HALF}ms"
#       # 叠加丢包: tc qdisc change dev e2e-veth0 root netem delay "${WAN_RTT_HALF}ms" loss 1%

# 4. 启动 gw1 + gw2
#    注：完整手动测试需要通过 python 脚本创建 socketpair 并用 --wan-fd 传递 fd
#    以下为简化方式（使用 --test-mode 自带默认 LAN 行为，适用于基本连通性测试）：
#    实际使用时需要指定 --lan 参数连接 veth：
#      ./ipacc-ng --test-mode --lan e2e-veth0 --wan-bandwidth $WAN_BW --wan-rtt $WAN_RTT ...
./ipacc-ng --test-mode --wan-bandwidth $WAN_BW --wan-rtt $WAN_RTT \
    --log-file /tmp/gw1.log --log-level debug &
GW1_PID=$!

./ipacc-ng --test-mode --wan-bandwidth $WAN_BW --wan-rtt $WAN_RTT \
    --log-file /tmp/gw2.log --log-level debug &
GW2_PID=$!

sleep 2

# 5. 连通性测试
echo "=== ARP + ICMP 连通性测试 ==="
ip netns exec client_ns arping -c 3 -I e2e-veth0-peer 10.0.0.2
ip netns exec client_ns ping -c 3 10.0.0.2 || echo "WARN: ping failed"

# 6. TCP 吞吐测试
echo "=== iperf3 TCP 吞吐量测试 ==="
ip netns exec server_ns iperf3 -s -D --logfile /tmp/iperf3-server.log
sleep 1
ip netns exec client_ns iperf3 -c 10.0.0.2 -t 10

# 7. 双向吞吐测试
echo "=== iperf3 双向吞吐测试 ==="
ip netns exec client_ns iperf3 -c 10.0.0.2 -t 10 --bidir

# 8. 数据完整性验证（传输已知文件并校验 md5）
echo "=== 数据完整性验证 ==="
dd if=/dev/urandom of=/tmp/e2e-test-data.bin bs=1M count=50 2>/dev/null
ip netns exec server_ns iperf3 -s -D --logfile /tmp/iperf3-server2.log -1
sleep 1
ip netns exec client_ns iperf3 -c 10.0.0.2 -F /tmp/e2e-test-data.bin
# iperf3 内置校验会比对发送和接收的数据，校验失败会报错

# 9. 清理
kill -TERM $GW1_PID $GW2_PID 2>/dev/null || true
wait $GW1_PID $GW2_PID 2>/dev/null || true
ip netns del client_ns 2>/dev/null || true
ip netns del server_ns 2>/dev/null || true
ip link del e2e-veth0 2>/dev/null || true
ip link del e2e-veth1 2>/dev/null || true
rm -f /tmp/iperf3-server*.log /tmp/e2e-test-data.bin
```

---

## 9. pytest 常用选项

### 9.1 可用 Markers

| Marker | 说明 |
|--------|------|
| `smoke` | 冒烟测试标记，在 `--smoke` 模式下执行 |
| `e2e_smoke` | E2E 冒烟子集，在 `--smoke` 模式下执行 |
| `p0` | P0 优先级用例 |
| `p1` | P1 优先级用例 |
| `slow` | 耗时较长的测试（如多流并发、高时延） |

### 9.2 命令行示例

```bash
cd tools/lkl/tests

# 运行全部 E2E 测试（详细输出）
python3 -m pytest -v --tb=short --color=yes test_integration.py test_proxy.py \
    test_forward.py test_rate_ctl.py test_scps.py test_signal.py test_config.py

# 运行特定测试文件
python3 -m pytest -v --tb=short test_integration.py

# 运行特定测试类
python3 -m pytest -v --tb=short test_integration.py::TestE2E001SingleStream

# 运行特定测试函数
python3 -m pytest -v --tb=short test_integration.py::TestE2E001SingleStream::test_forward_transfer

# 按 marker 过滤
python3 -m pytest -v -m smoke
python3 -m pytest -v -m "p0 and not slow"

# 遇到第一个失败停止
python3 -m pytest -v -x

# 失败后从上次失败处继续（需要 pytest-rerunfailures 或 --lf）
python3 -m pytest -v --lf

# 显示 stdout/stderr（查看 ipacc-ng 日志输出）
python3 -m pytest -v -s

# 仅收集测试不执行
python3 -m pytest --collect-only -q test_integration.py

# 输出 junit XML 报告（用于 CI）
python3 -m pytest -v --junitxml=/tmp/pytest-report.xml
```

---

## 10. WAN 参数组合测试

### 10.1 时延变化矩阵

```bash
# 低时延基线
E2E_WAN_BW=100 E2E_WAN_RTT=10 ./run_tests.sh --e2e

# 中等时延
E2E_WAN_BW=100 E2E_WAN_RTT=400 ./run_tests.sh --e2e

# 高时延（默认）
E2E_WAN_BW=100 E2E_WAN_RTT=500 ./run_tests.sh --e2e

# 高时延
E2E_WAN_BW=100 E2E_WAN_RTT=800 ./run_tests.sh --e2e

# 极端时延
E2E_WAN_BW=100 E2E_WAN_RTT=1500 ./run_tests.sh --e2e
```

### 10.2 带宽变化矩阵（用于 RED 和速率控制测试）

```bash
# 低带宽 RED 测试（丢包概率更明显）
E2E_WAN_BW=10 E2E_WAN_RTT=100 ./run_tests.sh --e2e

# 中等带宽
E2E_WAN_BW=50 E2E_WAN_RTT=200 ./run_tests.sh --e2e

# 高带宽线速（验证速率控制上限）
E2E_WAN_BW=200 E2E_WAN_RTT=100 ./run_tests.sh --e2e
```

### 10.3 丢包 + 时延组合（鲁棒性验证，参考 acceptance-tests.md FR-4.8）

```bash
# 1% 随机丢包 + 中等时延
E2E_WAN_BW=100 E2E_WAN_RTT=500 E2E_WAN_LOSS=1 ./run_tests.sh --e2e

# 1% 随机丢包 + 高时延 (验收标准: 吞吐 >= 60% BDP ≈ 60Mbps)
E2E_WAN_BW=100 E2E_WAN_RTT=1000 E2E_WAN_LOSS=1 ./run_tests.sh --e2e

# 3% 随机丢包 + 中等时延（极限鲁棒性）
E2E_WAN_BW=100 E2E_WAN_RTT=500 E2E_WAN_LOSS=3 ./run_tests.sh --e2e

# 抖动 10ms + 中等时延（模拟真实卫星链路）
E2E_WAN_BW=100 E2E_WAN_RTT=500 E2E_WAN_JITTER=10 ./run_tests.sh --e2e
```
> **注**: `E2E_WAN_LOSS` 和 `E2E_WAN_JITTER` 环境变量需 delay_relay fixture 支持。如 delay_relay 不支持，可改用 tc netem 备选方案（见 §8 步骤 3）。

---

## 11. 测试执行控制

### 11.1 暂停准则

以下任一条件触发，应立即暂停测试并排查根因：

- 任一 P0 用例连续失败 3 次
- 出现数据损坏（iperf3 校验失败、md5 不一致）
- 出现内核崩溃或 LKL 内核 panic
- 短测试（<= 30min）：RSS 在测试期间持续单调增长（不回落），或相比测试启动时的初始 RSS 绝对增长 > 20%
- 长稳测试（>= 1h）：RSS 增长率 > 10%/小时（以测试启动时的 RSS 为基准），或 24h 后 RSS 未收敛

### 11.2 退出准则

| 准则 | 目标 |
|------|------|
| P0 用例通过率 | 100% |
| P1 用例通过率 | 100% |
| P2 用例通过率 | >= 95% |
| 无崩溃 / 数据损坏 | 必须 |
| 24h 长稳无内存泄漏、fd 泄漏、崩溃 | 必须（L5 压力测试） |
| 关键模块覆盖率 | lkl_proxy.c > 80%, rate_ctl.c > 75%, session.c > 80% |

> **覆盖率采集说明**: LKL 是嵌入式内核 library，标准 userspace gcov 无法直接使用。test-strategy-plan §10.2 提供了备选方案（提取纯逻辑函数独立桩测试、内核 `CONFIG_GCOV_KERNEL` 等）。当前覆盖率目标为设计目标，实际采集方案待工具链就绪后实施。

---

## 12. 故障排查

### 12.1 常见问题

| 问题 | 原因 | 解决 |
|------|------|------|
| `--test-mode not recognized` | ipacc-ng 未以 test mode 编译 | 确认 `LKL_HOST_CONFIG_IPACC_TEST_MODE=y` 在 `Makefile.conf` 中 |
| `Permission denied` | 非 root 运行 | `sudo -E ./run_tests.sh --e2e` |
| `iperf3: command not found` | 未安装 | `apt install iperf3` |
| veth/netns 创建失败 | 残留上轮测试资源 | 执行 Phase 1 清理步骤 |
| 测试超时 | WAN RTT 过高或系统负载过重 | 降低 RTT 或减少并发流数 |
| `--wan-fd flag not recognized` | test mode 编译不完整 | 检查 fd_ops 后端是否编译（`netio_fd.c`） |
| LKL kernel not found | 未编译 boot 镜像 | `make -C tools/lkl ARCH=lkl -j12` |

### 12.2 Fixture 初始化故障

| 问题 | 原因 | 解决 |
|------|------|------|
| `socketpair() failed` | 系统 fd 耗尽 | 检查 ulimit -n；清理泄露的 fd 持有者 |
| `delay_relay` 进程启动失败 | 端口冲突或 socketpair 未就绪 | 确认 Phase 1 已执行；检查 `/tmp/delay_relay_*.sock` |
| `ipacc-ng` 启动后立即退出 | 缺少 LKL 内核 patch (CONFIG_LKL_TCP_PROXY=n) | 检查 LKL 内核编译配置；查看 `/tmp/gw1.log` |
| `iperf3_server` 启动失败 | server_ns 未就绪 | 检查 veth pair 是否成功移入 netns；`ip netns exec server_ns ip addr` 确认 |
| `tap_pair` 创建失败 | 系统不支持 veth 或 netns | 确认内核配置 `CONFIG_NET_NS=y`, `CONFIG_VETH=y` |

### 12.3 日志位置

| 日志 | 路径 | 说明 |
|------|------|------|
| gw1 日志 | `/tmp/gw1.log` | E2E 测试时由 gateway_pair fixture 管理 |
| gw2 日志 | `/tmp/gw2.log` | 同上 |
| delay_relay 输出 | 由 pytest fixture 捕获 | 添加 `-s` 参数可输出到终端 |
| tcpdump 抓包 | `/tmp/ipacc-e2e-*.pcap` | `tcpdump -r /tmp/ipacc-e2e-*.pcap` 读取 |
| pytest 报告 | 终端输出（或 `--junitxml=/tmp/pytest-report.xml`） | CI 集成使用 XML 报告 |

---

## 13. 需求追溯矩阵（E2E 测试 ↔ 验收用例）

下表列出 E2E 测试文件与 acceptance-tests.md 中验收场景的对应关系：

| E2E 测试文件 | 覆盖的验收 Scenario |
|-------------|-------------------|
| `test_integration.py` | @FR-3.1 三段独立 TCP, @FR-3.3 数据中继与地址保留, @FR-3.4 每流独立, @FR-6.5 Session 生命周期, @NFR-1.1 吞吐量基准, @NFR-1.3 事件延迟 |
| `test_proxy.py` | @FR-3.1 三段 TCP, @FR-3.2 独立 seq/窗口, @FR-3.3 双向中继, @FR-3.4 每流独立, @FR-6.6 双向独立缓冲 |
| `test_forward.py` | @FR-2.1 L2 转发, @FR-2.2 网关无 IP, @FR-2.3 非 TCP L2 转发, @FR-2.4 ARP 穿越, @FR-2.5 MAC 保留, @NFR-3.1 非目标端口, @NFR-3.2 非目标流量 |
| `test_rate_ctl.py` | @FR-4.11 速率控制, @FR-4.12 RED 丢包, @FR-4.13 RED 参数, @FR-4.14 全流量, @FR-4.15 TCP 优先, @FR-4.16 最小非 TCP 带宽 |
| `test_scps.py` | @FR-5.1 Option 20 协商, @FR-5.2 LAN 不启用, @FR-5.3 编译可配置 |
| `test_signal.py` | @FR-9.1 优雅关闭 (SIGTERM/SIGINT/超时强制), @FR-9.2 统计信号, @FR-6.5 RST 清理 |
| `test_config.py` | @FR-7.1 启动参数/配置文件, @FR-7.2 必选参数校验, @FR-7.3 可选参数 (cc-algo, keepalive, RED, WAN MTU), @FR-7.4 统计查询 |
| *E2E 隐式覆盖* | @FR-4.1 BBR (TC-E2E-001 验证), @FR-4.2 BDP 缓冲区 (TC-E2E-001/002 BDP 分析), @FR-4.3 SACK (抓包验证于 test_proxy), @FR-4.4 Window Scaling (抓包验证于 test_proxy), @FR-4.5 TCP Timestamps (抓包验证于 test_proxy), @FR-4.6 小包合并 (tcpdump 统计, TC-WANOPT-006), @FR-4.7 空闲保持 cwnd, @FR-4.8 丢包恢复, @FR-4.9 Nagle 禁用 |
| *C 集成测试覆盖* | `test_classify_session`: @FR-6.3 连接建立超时 (LAN+WAN), @FR-6.4 TCP keepalive 死连接检测; `test_mac_pending`: @FR-2.5 MAC 保留 (SYN 阶段); `test_session_rate`: @FR-4.11 速率控制 + @FR-4.2 BDP session 缓冲区; `test_data_path`: @FR-6.5 Session 生命周期 + TC-SESS-006 stale 分组丢弃; `test_classify_adapter`: @FR-6.1 事件驱动分类 |

> **注意**: 
> - FR-4.1 ~ FR-4.9（WAN TCP 优化）在 E2E 测试中被隐式覆盖（通过 iperf3 吞吐验证 + tcpdump 抓包分析），未对应独立 Python 测试文件。单独验证这些优化项时，需使用 tcpdump 抓包 + Wireshark 分析或 `getsockopt` 查询
> - 以下验收场景需要物理网卡环境或特殊条件，E2E 测试模式下标记为 SKIP 或仅做代码审查：
>   - FR-1.1 ~ FR-1.4（物理网卡/netmap/rawsock）：需物理网卡
>   - FR-4.10（PMTU 探测）：socketpair 无 PMTU 概念，测试模式仅代码审查
>   - NFR-1.1（线速吞吐）：需物理网卡 netmap 模式
>   - NFR-2.2（内存分配失败降级）：需配合故障注入或 stress-ng
>   - NFR-4.2（多实例隔离）：需额外手动测试
