# ARM32 iperf3 10Mbps/620ms RTT 测试失败根因分析

## 测试拓扑
```
iperf3 srv <-> L (ipacc-ng) <-> R (ipacc-ng) <-> iperf3 cli
```
- L 靠近 iperf3 server，R 靠近 iperf3 client
- L 的 LAN 侧连接 server，WAN 侧连接 R
- R 的 LAN 侧连接 client，WAN 侧连接 L

## 会话状态机
```
SESS_FREE(0) → SESS_ACCEPTING(1) → SESS_CONNECTING(2) → SESS_ESTABLISHED(3)
                                                              ↓ EOF(单侧)
                                                         SESS_HALF_CLOSE(4)
                                                              ↓ EOF(另一侧)
                                                          SESS_CLOSED(5)
```
half-close 超时 = 8×RTT = 8×620ms = 4960ms ≈ 5s

## 各组测试结果总结

| 组 | L EOF fd | L 空闲间隔 | 会话存活 | 结果 |
|----|---------|-----------|---------|------|
| 1  | fd=4    | 41.2s     | ~140s   | 失败 |
| 2  | fd=4    | 39.0s     | ~122s   | 失败 |
| 3  | fd=4    | 100.3s    | ~316s   | 失败 |
| 4  | fd=4    | 38.3s     | ~48s    | 失败 |
| 5  | fd=4    | 30.6s     | ~90s    | 失败 |
| 6  | fd=4    | 42.8s     | ~56s    | 失败 |
| 7  | fd=4    | 268.5s    | ~517s   | 失败 |
| 8  | fd=7→fd=4 | ERR/HUP  | ~404s/639s | **成功** |
| 9  | fd=4    | 78.5s     | ~308s   | 失败 |

## 失败组共同模式

所有 8 个失败组呈现完全一致的故障序列：

### 阶段 1：数据连接先于控制连接进入空闲
```
L: epoll event: fd=6 (data WAN) → 最后的数据事件
     ↓ 30–268s 完全空闲（两侧无任何事件）
L: epoll event: fd=4 (control WAN) → EPOLLIN
L: proxy_relay: EOF from fd=4, shutting down to_fd=5
```

关键观察：数据连接(fd=6)停止产生事件后，经过 30–268 秒的完全空闲期，控制连接(fd=4)才收到 EOF。这段时间内 L 和 R 都处于 100ms 轮询等待状态，无任何 epoll 事件。

### 阶段 2：控制连接 FIN 从 client 方向传播
```
iperf3 cli → FIN → R fd=4(LAN) EOF → R shutdown fd=5(WAN)
                                          ↓
                                  L fd=4(WAN) EOF → L shutdown fd=5(LAN)
```

R 的 fd=4 是 LAN 侧（来自 client），收到 EOF 说明是 **iperf3 client 主动关闭**。
L 的 fd=4 是 WAN 侧（来自 R），收到 EOF 说明 R 已将关闭传播过来。

### 阶段 3：server 侧无响应，half-close 超时
```
L: EOF from fd=4 → state HALF_CLOSE → epoll EPOLLIN on fd=5 (等待 server FIN)
     ↓ 5s (8×RTT = 4960ms)
L: session timeout: state=4 (HALF_CLOSE)
```
L 的 fd=5（LAN 侧，连接 iperf3 server）在 5 秒内未收到 server 的 FIN。
session 被强制关闭，但 data 连接(fd=6↔fd=7)仍处于 ESTABLISHED 状态，成为孤儿连接。

## 根因：iperf3 控制通道在高 RTT 下的协议死锁

### 核心问题

iperf3 的控制通道协议在 620ms RTT 链路 + proxy 架构下出现了**协议层死锁**：

1. **数据传完后**：iperf3 client 通过控制连接发送 TEST_END 消息
2. **控制消息到达 proxy**：但此时 proxy 的数据连接缓冲区可能还有未排空的数据
3. **控制消息被阻塞**：proxy 的 relay 函数在排空数据连接缓冲时，控制连接的消息也被加入 session buffer，但由于 epoll 的 backpressure 机制（EPOLLIN 已被关闭），控制消息可能滞留在缓冲区中无法被对端读取
4. **iperf3 server 阻塞等待**：server 在数据连接上等待数据完成，或等待控制连接上收到完整的 TEST_END 消息
5. **iperf3 client 超时放弃**：client 等待 server 的 exchange_results 响应超时，主动关闭控制连接（FIN）
6. **proxy 进入 HALF_CLOSE 等待**：proxy 等待 server 的 FIN 响应
7. **5 秒后超时**：server 未响应（仍阻塞等待中），proxy 强制关闭 session

### 为什么第 8 组成功？

第 8 组的不同之处在于：

```
L: ERR/HUP fd=7 (data, state=4)  ← server 侧数据连接异常断开
L: ERR/HUP fd=5 (control, state=4) ← server 同时关闭控制连接
R: ERR/HUP fd=5 (control, state=4) ← 异常传播到 R
```

iperf3 server 端的数据连接先遇到了 ERR/HUP（连接异常断开），这导致 server 进程退出或重置，从而触发了整个连接链的清理。iperf3 client 检测到异常后**重新连接**（ports 58277/58278），第二次尝试成功完成测试。

第一次失败触发了 iperf3 的 reconnect 逻辑，而第二次尝试刚好在时序上避开了死锁窗口。

### 为什么空闲间隔变化巨大（30–268s）？

空闲间隔取决于数据连接缓冲区中滞留的数据量：
- 数据量少 → 缓冲区很快排空 → client 的控制消息能更快到达 server → server 更快响应或 client 更快超时
- 数据量多 → 缓冲区排空耗时长 → 控制消息被延迟 → client 等待时间更长

这与每组测试中实际传输的数据量有关，解释了 30–268s 的变化范围。

## 建议修复方案

1. **延长 half-close 超时**：当前 8×RTT = 5s 不够。建议改为固定 60s 或 max(8×RTT, 30s)

2. **控制连接优先处理**：在 proxy 的 relay 逻辑中，对 session buffer 引入优先级，确保控制连接的数据优先于数据连接被转发

3. **数据连接排空时检查控制连接**：当数据连接 buffer 排空后，立即检查是否有控制连接数据待发送，而不是继续轮询

4. **EOPLLOUT 管理优化**：当前 backpressure 通过禁用 EPOLLIN 实现，但这会阻止控制连接数据的接收。应考虑在 backpressure 期间仍保留控制连接的 EPOLLIN
