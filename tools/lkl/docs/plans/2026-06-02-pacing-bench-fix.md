# Fix pacing_bench.py: Add Bidirectional TC Bandwidth Constraint

> **Status:** Design approved, awaiting implementation plan

## Problem

`pacing_bench.py` 的 `setup_netem()` 只在 WAN veth 对上加了 delay，**没有带宽约束**。
Pacing 模块被错误地当作唯一的速率控制者来评估，混淆了整形（shaping）和限速（policing）。

### 恶性循环机制

1. Pacing 突发阶段以线速发出数据
2. 服务端收到后 ACK 无约束返回（无 tc police）
3. 客户端 cwnd 迅速膨胀
4. Pacing 进入稳态后逐步释放分组 → 实际的"限速"效果
5. 大量丢包 → 重传 → 吞吐下降

### 根因

Pacing 的工作目标是**流量整形**（平滑突发），不是带宽控制。带宽控制应始终由 tc 完成。
ACK 方向也需要 tc 约束，否则 cwnd 不受控。

## Design

### 修正后的拓扑

```
client_ns                          host                          server_ns
  rtb-l0-peer ←→ rtb-l0 ←→ [gw pacing] ←→ rtb-w0 ←→ rtb-w0-peer
                                              │              │
                                     egress: netem    egress: netem
                                     ingress: police  ingress: police
```

### TC 规则

每端 WAN veth 接口施加两层 tc：

| 方向 | qdisc | 作用 |
|------|-------|------|
| egress | netem | 传播时延 (one_way = rtt/2) |
| ingress | police | 带宽约束 (双向) |

- `rtb-w0` (host 侧): ingress police 约束 server→client (ACK) 方向
- `rtb-w0-peer` (server_ns 侧): ingress police 约束 client→server (数据) 方向

### Police burst 参数

| 带宽范围 | burst |
|----------|-------|
| 9.6kbps, 32kbps | 8 KB |
| 64kbps ~ 100mbps | 64 KB |
| 155mbps, 622mbps | 512 KB |

### 验证标准

Pacing 加入后不应降低吞吐：

```
pacing_throughput(mbps) / baseline_throughput(mbps) ≈ 1.0
```

效率 >= 95% 视为通过。

## Implementation Plan

### 1. 重写 `setup_netem()` → `setup_wan()` in pacing_bench.py

- [ ] 添加 `get_burst_kb(bw_mbps)` 函数，按带宽返回 burst 大小
- [ ] 对 `rtb-w0` 施加 ingress police（server→client 方向）
- [ ] 对 `rtb-w0-peer` (server_ns 内) 施加 ingress police（client→server 方向）
- [ ] 保留 netem delay（one_way = rtt_ms/2）
- [ ] 对 WAN veth 接口禁用 TSO/GSO/GRO
- [ ] 更新 `teardown_netem()` → `teardown_wan()` 清除 police + netem

### 2. 修改验证逻辑

- [ ] 加载同带宽 baseline JSON
- [ ] 输出中增加 `baseline_mbps` 和 `pacing_efficiency_pct` (= payload_mbps / baseline_avg_mbps * 100)
- [ ] 效率 >= 95% 标记 PASS，否则 WARN

### 3. 补充基线

- [ ] 为全部 15 个测试带宽生成 baseline（当前只有 1mbps 和 100mbps）

### Files Changed

| File | Action |
|------|--------|
| `tools/lkl/tests/pacing_bench.py` | Modify ~80 lines |
| `tools/lkl/tests/baselines/*.json` | Add 13 baseline files |
