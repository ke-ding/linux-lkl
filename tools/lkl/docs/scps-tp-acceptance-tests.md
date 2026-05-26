# SCPS-TP 透明网关 (ipacc-ng) 验收测试用例

## 关于本文档

本文档依据 [SCPS-TP 需求分析说明书 v2](./scps-tp-requirements-analysis.md) 的功能需求（FR）与非功能需求（NFR），逐条编写产品验收测试用例。用例以 Gherkin 语法（Given-When-Then）描述，必要时附加说明。

每条用例标注对应的需求编号以便追溯。

---

## FR-1: 物理接口接入

### @FR-1.1 双网卡绑定验证

```
Scenario: 网关启动时成功绑定 LAN 与 WAN 两块物理网卡
  Given 主机有两块可用物理网卡 eth0 和 eth1
    And eth0 连接到 LAN 网络
    And eth1 连接到 WAN 网络
  When 以 --lan-if eth0 --wan-if eth1 参数启动网关
  Then 网关进程正常启动，无接口绑定错误
    And 日志显示 LAN 接口 eth0 和 WAN 接口 eth1 均已成功打开
```

```
Scenario: 指定不存在的接口名时启动失败
  Given 主机不存在接口 eth99
  When 以 --lan-if eth99 --wan-if eth0 参数启动网关
  Then 网关启动失败并返回非零退出码
    And 错误日志明确指示 eth99 不可用
```

### @FR-1.2 netmap generic 模式接入

```
Scenario: netmap generic 模式下通过共享内存实现零拷贝包 I/O
  Given 主机已加载 netmap 内核模块
    And 网卡 eth0 支持 netmap 模式
  When 以 netmap generic 模式启动网关
  Then netmap ring buffer 已映射到用户态
    And 内核日志或统计接口显示使用 netmap 传输模式
```

### @FR-1.3 raw socket 回退

```
Scenario: 主机不具备 netmap 环境时自动回退到 raw socket
  Given 主机未加载 netmap 内核模块
  When 以 netmap 模式启动网关
  Then 网关自动降级到 raw socket 模式
    And 日志显示 netmap 不可用、已回退到 raw socket 传输模式
    And 分组可通过 raw socket 正常收发
```

```
Scenario: raw socket 回退后仍能完成基本数据转发
  Given 网关以 raw socket 模式运行
    And 已建立一条端到端 TCP 连接
  When host1 发送数据至 host2
  Then 数据正确到达 host2
    And 无丢包或乱序
```

### @FR-1.4 NIC 共享 (netmap generic)

```
Scenario: netmap generic 模式下 host 仍可使用同一网卡通信
  Given 网关以 netmap generic 模式绑定 eth0 为 LAN 口
  When 在 host 上通过 eth0 执行 ping 或 SSH 等管理操作
  Then host 管理通信正常，不受网关占用网卡影响
```

---

## FR-2: L2 透明转发

### @FR-2.1 L2 转发

```
Scenario: LAN 口收到的帧转发到 WAN 口
  Given 网关已启动，LAN 与 WAN 逻辑接口已桥接
  When 在 LAN 口注入目的 MAC 为 host2 的以太网帧
  Then 该帧从 WAN 口发出
    And 帧的源/目的 MAC 地址保持不变
```

```
Scenario: WAN 口收到的帧转发到 LAN 口
  Given 网关已启动，LAN 与 WAN 逻辑接口已桥接
  When 在 WAN 口注入目的 MAC 为 host1 的以太网帧
  Then 该帧从 LAN 口发出
```

### @FR-2.2 网关无 IP 地址

```
Scenario: 网关内部桥接接口无 IP 地址
  Given 网关已正常启动
  When 查询网关内部 LAN 和 WAN 逻辑接口的 IP 配置
  Then 两个逻辑接口均未分配任何 IPv4 地址
```

### @FR-2.3 非 TCP 流量直接 L2 转发

```
Scenario: UDP 流量直接 L2 转发不被代理
  Given 网关已正常启动
    And host1 与 host2 之间正在发送 UDP 数据报
  When 在网关出口抓取转发的 UDP 分组
  Then UDP 分组内容与原始发送完全一致
    And 该 UDP 流不在 session 表中
```

```
Scenario: ICMP Echo 流量直接 L2 转发
  Given 网关已正常启动
  When host1 向 host2 发送 ICMP Echo Request
  Then ICMP Echo Request 从对端网关发出
    And host2 回复的 ICMP Echo Reply 可到达 host1
```

### @FR-2.4 ARP 帧穿越

```
Scenario: ARP 请求穿越 WAN 链路到达对端
  Given 网关已正常启动，WAN 链路连通
  When host1 发送 ARP 请求询问 host2 的 MAC 地址
  Then ARP 请求帧经 WAN 链路到达对端网关
    And 对端网关将该 ARP 帧转发到 LAN 侧
    And host2 的 ARP 回复沿反向路径回到 host1
```

### @FR-2.5 保留原始 MAC 地址

```
Scenario: 转发帧保留原始源/目的 MAC 地址
  Given 网关已正常启动
  When 抓取网关 LAN 口发出和 WAN 口发出的数据帧
  Then 转发帧的源 MAC 始终为 host1 的 MAC（非网关 MAC）
    And 转发帧的目的 MAC 始终为 host2 的 MAC（非网关 MAC）
```

---

## FR-3: 三段 TCP 代理模型

### @FR-3.1 三段独立 TCP 连接

```
Scenario: 单网关视角验证 TCP1/TCP2 拆分
  Given 单个网关实例已启动（LAN 口有 host1，WAN 口有对端 peer）
  When host1 向对端 peer 发起 TCP 连接
  Then 网关 LAN 口捕获到 TCP1（host1 ↔ gw）的 SYN
    And 网关 WAN 口发出 TCP2（gw ↔ peer）的 SYN
    And TCP1 与 TCP2 各自独立完成三次握手
    And 两条连接的初始 seq 号互不相关

Scenario: 端到端双网关三段 TCP 拆分
  Given 两个网关实例 gw1 和 gw2 均已启动，WAN 链路连通
  When host1 向 host2 发起 TCP 连接
  Then 在 gw1 LAN 口可见 TCP1 SYN，在 gw1 WAN 口可见 TCP2 SYN
    And 在 gw2 WAN 口可见 TCP2 SYN-ACK，在 gw2 LAN 口可见 TCP3 SYN
    And 三段连接（TCP1 / TCP2 / TCP3）各自独立完成握手
    And host2 收到与 host1 发出的原始 SYN 一致的目的 IP/端口
```

> **说明**: 第一场景适用单网关验收；第二场景为两实例端到端集成场景。

### @FR-3.2 独立 seq/窗口/时间戳

```
Scenario: 三段连接各自维护独立 TCP 参数
  Given 三段 TCP 连接已建立
    And 配置 WAN RTT = 1000ms, WAN 带宽 = 100Mbps
  When 分别在三个连接上抓取 TCP 头部
  Then TCP1、TCP2、TCP3 的初始 seq 号互不相关
    And TCP2 通告窗口 ≥ BDP（约 12.5MB），而 TCP1/TCP3 窗口 ≤ 4MB（典型 LAN BDP）
    And TCP2 启用了 TCP Timestamps option
```

### @FR-3.3 数据中继与地址保留

```
Scenario: socket 间双向中继数据且保留原始地址
  Given 三段 TCP 连接已建立
  When host1 发送 1MB 数据至 host2
  Then host2 完整收到 1MB 数据
    And 在 gw1 LAN 口和 gw2 LAN 口抓包可验证源 IP 始终为 host1 IP
    And 目的 IP 始终为 host2 IP
    And 源端口和目的端口在整个路径上保持一致
```

```
Scenario: 双向数据流各自独立中继
  Given 三段 TCP 连接已建立
  When host1 同时发送和接收数据
  Then 上行数据完整到达 host2
    And 下行数据完整到达 host1
    And 双向数据流互不阻塞
```

### @FR-3.4 每流独立 session

```
Scenario: 多条并发流各自独立处理
  Given 网关已正常启动
  When host1 同时向 host2 发起 5 条 TCP 连接
  Then 网关创建 5 个独立 session
    And 每个 session 拥有独立的 client_fd 和 peer_fd
    And 各 session 的数据中继互不干扰
```

---

## FR-4: WAN 侧 TCP 优化

### @FR-4.1 BBR 拥塞控制

```
Scenario: WAN socket 默认启用 BBR 拥塞控制算法
  Given 网关以默认参数启动
  When 一条 WAN 侧 TCP 连接（TCP2）建立完成
  Then 该连接的拥塞控制算法为 BBR
    And getsockopt(TCP_CONGESTION) 返回 "bbr"
```

```
Scenario: 编译时 BBR 模块不可用则回退至 cubic
  Given 内核未编译 BBR 模块
  When 网关启动并建立 WAN 连接
  Then 日志输出 BBR 不可用警告
    And WAN 连接回退使用 cubic
```

### @FR-4.2 自动缓冲区调节

```
Scenario: socket 缓冲区根据带宽-延迟积自动设置
  Given 配置 WAN 带宽为 100 Mbps
    And 配置 WAN RTT 为 1000 ms
  When 建立 WAN 侧 TCP 连接
  Then WAN socket 发送缓冲区 ≥ BDP = 100 Mbps × 1s = 12.5 MB
    And WAN socket 接收缓冲区 ≥ BDP = 12.5 MB
```

```
Scenario: 缓冲区设置不超过系统上限
  Given 配置 WAN 带宽为 1000 Mbps
    And 配置 WAN RTT 为 1500 ms
    And 系统 socket 缓冲区上限为 SESS_BUF_MAX
  When 建立 WAN 侧 TCP 连接
  Then WAN socket 缓冲区被限制在 SESS_BUF_MAX 内
    And 日志记录缓冲区已达上限的提示
```

```
Scenario: 系统 rmem_max 低于 BDP 时受限并告警
  Given 配置 WAN 带宽为 100 Mbps
    And 配置 WAN RTT 为 1000 ms（BDP = 12.5MB）
    And 系统 net.core.rmem_max = 4MB（低于 BDP）
  When 建立 WAN 侧 TCP 连接
  Then WAN socket 接收缓冲区被限制在 4MB
    And 日志告警 "rmem_max 低于 BDP，可能限制吞吐"
```

### @FR-4.3 SACK 启用

```
Scenario: WAN socket 启用 SACK
  Given 网关已启动
  When 建立 WAN 侧 TCP 连接
  Then 该连接的 SACK option 已启用
    And 中途丢包时接收方可发送 SACK 块而非仅累积 ACK
```

### @FR-4.4 Window Scaling 启用

```
Scenario: WAN socket 启用 TCP Window Scaling
  Given 网关已启动
  When 建立 WAN 侧 TCP 连接
  Then TCP SYN 中包含 Window Scale option
    And 协商后的窗口缩放因子可使通告窗口覆盖 BDP
```

### @FR-4.5 TCP Timestamps 启用

```
Scenario: WAN socket 启用 TCP Timestamps
  Given 网关已启动
  When 建立 WAN 侧 TCP 连接
  Then TCP 头部包含 Timestamps option
    And RTT 测量基于时间戳而非重传计时器
```

### @FR-4.6 减少小包发送

```
Scenario: 交互式流量延迟可控
  Given 网关已启动
    And WAN 侧启用了减少小包发送的优化
  When host1 逐字节发送交互数据
  Then 小包不会在 WAN 侧立即逐个发出
    And 合并发送后的整体吞吐未受显著影响
```

> **说明**: 此用例验证非 Nagle 的小包抑制策略（如 TCP_CORK/sendpage 聚合等内核机制）在 WAN 侧的生效。与 FR-4.9（Nagle 禁用）不矛盾——FR-4.9 禁用 Nagle 是为避免其引入的 ACK 等待延迟（影响交互式流量），而本需求通过不引入额外延迟的聚合机制减少小包。具体抑制策略需与实现方案对齐。

### @FR-4.7 空闲保持拥塞窗口

```
Scenario: 空闲连接恢复后不重新慢启动
  Given 一条 WAN TCP 连接已建立且达到稳态速率
  When 上层应用暂停发送数据 5 秒
    And 随后恢复数据发送
  Then cwnd 未重置为初始值
    And 发送速率在 1-2 RTT 内恢复到接近空闲前水平
```

### @FR-4.8 长时间丢包恢复

```
Scenario: 高丢包率下连接保持并最终恢复
  Given WAN RTT 为 1000 ms
    And 随机丢包率为 1%
  When 发送 100 MB 数据
  Then 连接在整个传输过程中未超时断开
    And 全部数据最终完整到达
    And 整体吞吐不低于 BDP 的 60%

> **说明**: 60% 阈值基于 BBR 在 1% 随机丢包、RTT 1000ms 条件下的理论吞吐衰减模型（BBR 稳态吞吐 ≈ 1/√p × MSS/RTT，p=1% 时约为 BDP 的 65%，取 60% 为保守下限）。此值需在实际测试中根据环境校准。
```

```
Scenario: 连续丢包后 SACK 辅助快速恢复
  Given WAN RTT 为 1000 ms
    And 人为触发连续 3 个分组丢失
  When 发送持续数据流
  Then 连接未进入 RTO 超时
    And 丢失分组通过 SACK 信息快速重传
```

### @FR-4.9 Nagle 禁用

```
Scenario: WAN socket 禁用 Nagle 算法
  Given 网关已启动
  When 建立 WAN 侧 TCP 连接
  Then 该连接的 TCP_NODELAY 设置为 1
    And 小数据段到达后立即发送而不等待 ACK
```

### @FR-4.10 PMTU 自动探测

```
Scenario: WAN 路径 MTU 自动探测生效
  Given WAN 链路中间某跳 MTU 为 1400
    And 发送端初始 MSS 为 1460
  When 建立 WAN 侧 TCP 连接并发送数据
  Then TCP PMTU 探测发现路径 MTU = 1400
    And 后续发送的 TCP 分段 MSS 调整为 ≤ 1360（1400 - IP/TCP 头部）
    And DF 位设置正确，避免中间分片
```

### @FR-4.11 发送速率控制

```
Scenario: 发送速率不超过配置的 WAN 带宽
  Given 配置 WAN 速率为 50 Mbps
    And 网关已启动
  When 两条连接同时以最大速率向 WAN 口发送数据
    And 在 WAN 出口持续测量吞吐
  Then WAN 出口总发送速率 ≤ 50 Mbps（允许 ±5% 瞬时偏差）
```

```
Scenario: 速率控制模块初始化后正常运作
  Given 网关已正常启动
  When 查询速率控制模块状态
  Then token bucket 已初始化
    And 当前令牌数 ≥ 0
    And 速率控制模块已关联到 WAN 出口
```

### @FR-4.12 RED 丢包机制

```
Scenario: 速率超限时通过 RED 方式丢包
  Given 配置 WAN 速率为 10 Mbps
    And RED min_th=50%, max_th=90%, max_p=10%
  When 发送速率持续超过 10 Mbps
  Then WAN 出口出现随机丢包（非尾部批量丢包）
    And 丢包概率随队列深度增加而上升
    And 各 TCP 流的丢包分布大致均匀

> **说明**: 均匀性验证方法——统计每条 TCP 流的丢包数，单流丢包占比不超过该流流量占比 ±20%。需 RED 每流丢包计数器支持。
```

### @FR-4.13 RED 参数可配置

```
Scenario: RED 最小阈值参数生效
  Given 配置 RED min_th=30%, max_th=90%, max_p=10%
    And RED 丢包计数器可查询
  When 队列占用 < 30% × 带宽
  Then RED 丢包计数器为 0（不触发任何 RED 丢包）
```

```
Scenario: RED 最大丢包概率参数生效
  Given 配置 RED min_th=50%, max_th=90%, max_p=5%
  When 队列占用 ≥ 90% × 带宽
  Then 丢包概率不超过 max_p（5%）
```

### @FR-4.14 全流量速率控制

```
Scenario: 非 TCP 流量同样受速率控制
  Given 配置 WAN 速率为 100 Mbps
    And 存在大量 UDP 背景流量
  When TCP 数据流与 UDP 流同时发送
  Then 总出口流量（TCP + UDP）≤ 100 Mbps
```

### @FR-4.15 TCP 流量优先发送

```
Scenario: 启用 TCP 优先发送后 TCP 获得更多带宽
  Given 配置 WAN 速率为 100 Mbps
    And 启用 TCP 优先发送开关（--tcp-priority on）
  When TCP 流与 UDP 流同时竞争 WAN 出口带宽（两者均满载）
  Then TCP 流实际吞吐 > UDP 流实际吞吐
    And 总出口速率 ≤ 100 Mbps
```

```
Scenario: 关闭 TCP 优先发送时所有流量公平竞争
  Given 配置 WAN 速率为 100 Mbps
    And 未启用 TCP 优先发送开关
  When TCP 流与 UDP 流同时竞争 WAN 出口带宽
  Then TCP 与 UDP 分组无优先级差异
```

### @FR-4.16 最小非 TCP 带宽占比

```
Scenario: 配置最小非 TCP 带宽占比后 UDP 获得保证带宽
  Given 配置 WAN 速率为 100 Mbps
    And 启用 TCP 优先发送
    And 最小非 TCP 带宽占比为 20%
  When TCP 持续满载，同时 UDP 流需要 25 Mbps
  Then UDP 至少获得 20 Mbps（20% × 100 Mbps）
```

```
Scenario: 非 TCP 流量需求低于保证带宽时不浪费
  Given 配置 WAN 速率为 100 Mbps
    And 启用 TCP 优先发送
    And 最小非 TCP 带宽占比为 20%
  When UDP 仅使用 5 Mbps
  Then TCP 可使用剩余 95 Mbps
    And UDP 的 5 Mbps 不被限制
```

---

## FR-5: SCPS-TP TCP Option 20

### @FR-5.1 WAN socket SCPS-TP 能力协商

```
Scenario: WAN 侧 TCP 连接启用 SCPS-TP Option 20
  Given 网关以 SCPS-TP 使能编译
    And SCPS-TP 功能已配置开启
  When 建立 WAN 侧 TCP 连接（TCP2）
  Then TCP SYN 中包含 TCP Option 20（SCPS-TP Capabilities）
    And 对端回复的 SYN-ACK 中包含 Option 20
    And SCPS-TP 能力协商成功
```

```
Scenario: 对端不支持 SCPS-TP 时降级为标准 TCP
  Given 网关端启用了 SCPS-TP
    And 对端未启用 SCPS-TP
  When 建立 WAN 侧 TCP 连接
  Then SYN 中包含 Option 20 但对端 SYN-ACK 不包含
    And 连接回退为标准 TCP（仍使用 BBR 等优化）
    And 日志记录 SCPS-TP 协商失败
```

### @FR-5.2 LAN socket 不启用 SCPS-TP

```
Scenario: LAN 侧连接不含 SCPS-TP option
  Given 网关已正常启动
  When host1 与 gw1 建立 TCP1 连接
  Then TCP1 的 SYN 中不包含 TCP Option 20
    And host2 与 gw2 之间的 TCP3 SYN 也不包含 Option 20
```

### @FR-5.3 编译时 SCPS-TP 可配置

```
Scenario: 编译时关闭 SCPS-TP 选项后 Option 20 不出现
  Given 内核编译时禁用 SCPS-TP（CONFIG_TCP_SCPS_TP=n）
  When 网关启动并建立 WAN 连接
  Then 所有连接均不包含 TCP Option 20
```

```
Scenario: 编译开启但运行时关闭 SCPS-TP
  Given 内核编译时启用 SCPS-TP（CONFIG_TCP_SCPS_TP=y）
    And 启动参数 --scps-tp off
  When 建立 WAN 侧 TCP 连接
  Then 连接中不包含 TCP Option 20
    And 日志显示 SCPS-TP 已在运行时禁用
```

---

## FR-6: 连接管理

### @FR-6.1 事件驱动模型

```
Scenario: 所有连接通过事件驱动管理
  Given 网关已启动
    And 100 条并发连接活跃
  When 检查网关进程的线程数和系统调用
  Then 网关进程线程数未随连接数线性增长（事件驱动特征）
    And 单个线程可处理所有连接的 I/O 事件
```

### @FR-6.2 最大并发 session 限制

```
Scenario: 超过最大 session 数时拒绝新连接
  Given 配置最大 session 为 10
    And 已有 10 条活跃连接
  When host1 发起第 11 条 TCP 连接
  Then 第 11 条连接被拒绝（SYN 不转发或 RST）
    And 日志记录 session 数已达上限
    And 已有 10 条连接不受影响
```

### @FR-6.3 连接建立超时

```
Scenario: WAN 侧连接建立超时后清理资源
  Given 配置连接超时为 30 秒
  When 网关向对端发起 TCP2 SYN
    And 对端持续不应答
  Then 30 秒后网关放弃该连接
    And 释放对应的 session 和文件描述符
    And 日志记录 WAN 侧连接超时事件
```

```
Scenario: LAN 侧连接建立超时后清理资源
  Given 配置连接超时为 30 秒
  When host1 向网关发起 TCP SYN
    And 网关已向对端发起 TCP2，但对端不应答导致 TCP2 未建立
  Then 30 秒后网关放弃整条连接
    And 释放 TCP1 侧和 TCP2 侧的 fd
    And 日志记录连接建立超时事件
```

### @FR-6.4 TCP keepalive 检测死连接

```
Scenario: TCP keepalive 检测到对端不可达后清理连接
  Given 配置 keepalive 时间 = 60s, 探测次数 = 3, 探测间隔 = 10s
    And 一条活跃连接正在中继数据
  When 对端网关突然断电
  Then 约 60 + 3×10 = 90 秒后网关检测到连接死亡
    And 清理该 session 并释放资源
    And 日志记录连接死亡事件
```

### @FR-6.5 Session 生命周期管理

```
Scenario: Session 完整生命周期 — 建立至清理
  Given 网关已启动
  When host1 发起连接并在传输数据后正常关闭
  Then session 经历 CREATE → ESTABLISHED → RELAY → HALF_CLOSE → CLOSED 状态
    And 每个状态转换记录到调试日志
    And CLOSED 后 session 内存和 fd 均已释放
```

```
Scenario: 半关闭状态下单向数据继续中继
  Given 一条已建立的 TCP 连接
  When host1 发送 FIN（半关闭）
  Then 网关将 FIN 中继到 host2
    And host2 仍可继续向 host1 发送数据
    And 待 host2 也发送 FIN 后 session 完全关闭
```

```
Scenario: 收到 RST 后立即清理 session
  Given 一条已建立的 TCP 连接
  When host1 发送 RST
  Then 网关立即清理该 session
    And 释放 client_fd 和 peer_fd
    And 不等待对端确认
    And 日志记录 RST 触发清理事件
```

### @FR-6.6 双向独立数据缓冲

```
Scenario: 上行缓冲满不影响下行数据中继
  Given 一条已建立的 TCP 连接
  When WAN 侧上行方向缓冲区满
  Then 下行方向的数据继续正常中继
    And 上行方向暂停读取 LAN socket 直到缓冲区可写
```

---

## FR-7: 配置管理

### @FR-7.1 启动参数与配置文件

```
Scenario: 通过命令行参数配置所有选项
  Given 网关程序可执行
  When 以完整命令行参数启动网关
  Then 所有参数被正确解析
    And 网关按指定配置运行
```

```
Scenario: 通过配置文件配置选项
  Given 存在格式正确的配置文件 ipacc-ng.conf
  When 以 --config ipacc-ng.conf 启动网关
  Then 配置文件中的选项被加载
    And 命令行参数覆盖配置文件中的同项设置
```

### @FR-7.2 必须参数校验

```
Scenario: 缺少必须参数时启动失败
  Given 未指定 --wan-rtt 参数
  When 启动网关
  Then 启动失败并返回非零退出码
    And 错误信息明确列出缺失的必须参数
```

```
Scenario: 指定全部必须参数后正常启动
  Given 指定了 --lan-if, --wan-if, --wan-rtt, --wan-bw
  When 启动网关
  Then 网关正常启动
```

### @FR-7.3 可选参数生效

```
Scenario: 自定义监听端口生效
  Given 配置 --listen-port 8080
  When 网关启动并接受连接
  Then LAN 口仅代理目的端口 8080 的 TCP 流量
```

```
Scenario: 自定义拥塞控制算法生效
  Given 配置 --cc-algo cubic
  When 建立 WAN 侧 TCP 连接
  Then WAN socket 的拥塞控制算法为 cubic
```

```
Scenario: 自定义 keepalive 参数生效
  Given 配置 --keepalive-time 120 --keepalive-probes 5 --keepalive-intvl 15
  When 建立 WAN 侧 TCP 连接
  Then WAN socket 的 TCP_KEEPIDLE = 120s
    And TCP_KEEPCNT = 5
    And TCP_KEEPINTVL = 15s
```

```
Scenario: 自定义 WAN MTU 生效
  Given 配置 --wan-mtu 1400
  When 建立 WAN 侧 TCP 连接并发送数据
  Then WAN socket 的 MSS ≤ 1360（1400 - IP/TCP 头）
```

```
Scenario: 自定义 RED 参数生效
  Given 配置 --red-min-th 30 --red-max-th 80 --red-max-p 5
  When 查询速率控制模块 RED 参数
  Then RED min_th = 30%
    And RED max_th = 80%
    And RED max_p = 5%
```

### @FR-7.4 运行时统计查询

```
Scenario: 运行时查询统计信息
  Given 网关已启动并处理了若干连接
  When 通过统计查询接口获取统计
  Then 返回数据包含活跃 session 数
    And 返回数据包含历史总 session 数
    And 返回数据包含双向累计字节数
    And 返回数据包含连接失败数
```

---

## FR-8: 日志与监控

### @FR-8.1 分级日志

```
Scenario: 不同日志级别过滤输出
  Given 配置日志级别为 info
  When 网关运行期间产生 debug、info、warning、error 级别日志
  Then 仅输出 info、warning、error 级别日志
    And debug 级别日志被抑制
```

```
Scenario: 错误条件产生 error 级别日志
  Given 网关正常启动
  When 发生连接失败
  Then 日志中包含对应 error 级别记录
    And 日志包含失败原因描述
```

### @FR-8.2 日志输出目标

```
Scenario: 日志输出到文件
  Given 配置 --log-file /var/log/ipacc-ng.log
  When 网关启动并运行
  Then 日志内容写入 /var/log/ipacc-ng.log
    And 不在标准错误输出
```

```
Scenario: 默认日志输出到标准错误
  Given 未指定 --log-file
  When 网关启动
  Then 日志内容输出到标准错误
```

### @FR-8.3 统计指标

> **说明**: @FR-7.4 验证统计查询接口存在且可调用。本用例验证统计指标数值的正确性。

```
Scenario: 统计指标数值正确
  Given 网关已启动
  When 建立 3 条连接，每条发送 1MB 数据后正常关闭
    And 查询统计信息
  Then 活跃 session 数 = 0（全部已关闭）
    And 历史总 session 数 = 3
    And LAN→WAN 累计字节数 ≥ 3MB
    And WAN→LAN 累计字节数包含 ACK 流量
    And 连接失败数 = 0
```

---

## FR-9: 信号处理

### @FR-9.1 优雅关闭

```
Scenario: 收到 SIGTERM 后优雅关闭
  Given 网关已正常运行
    And 有 3 条活跃 session
  When 向网关进程发送 SIGTERM
  Then 网关不再接受新连接
    And 等待现有 session 正常关闭（或超时强制关闭）
    And 释放所有内存和文件描述符
    And 进程退出码为 0
```

```
Scenario: 收到 SIGINT 后行为与 SIGTERM 一致
  Given 网关已正常运行
    And 有 3 条活跃 session
  When 向网关进程发送 SIGINT（Ctrl+C）
  Then 网关不再接受新连接
    And 等待现有 session 正常关闭
    And 释放所有资源后退出码为 0
```

```
Scenario: 优雅关闭超时后强制退出
  Given 网关有活跃 session 持续传输中
    And 优雅关闭超时为 30s
  When 发送 SIGTERM 后 30 秒内 session 未自然关闭
  Then 网关强制关闭所有 session
    And 释放资源后退出
```

### @FR-9.2 运行时统计信号

```
Scenario: 通过信号触发统计信息输出
  Given 网关已正常运行并处理了若干连接
  When 向网关进程发送 SIGUSR1（或等效统计信号）
  Then 当前统计信息输出到日志
    And 网关进程继续正常运行不退出
```

---

## NFR-1: 性能

### @NFR-1.1 吞吐量接近线速

```
Scenario: 非代理（直接 L2 转发）路径吞吐量接近线速
  Given 测试环境 netmap 模式
    And 物理网卡线速为 1 Gbps
  When 持续发送非 TCP 流量（直接 L2 转发路径）
  Then 转发吞吐量 ≥ 90% 线速（900 Mbps）

> **说明**: 90% 基于 netmap 零拷贝路径的理论开销上限（共享内存映射 + ring buffer 轮询 + L2 查表，合计 ≤ 10% 线速）。实际需排除 host 管理流量干扰。
```

```
Scenario: TCP 代理路径在 BDP 范围内达到预期吞吐
  Given WAN 带宽配置为 100 Mbps
    And WAN RTT 配置为 1000 ms
  When 单条 TCP 流持续满负荷发送
  Then 稳态吞吐 ≥ 80% WAN 带宽（80 Mbps）
```

### @NFR-1.2 每 session 内存可控

```
Scenario: 大量 session 下内存占用线性可控
  Given 配置最大 session 为 1000
  When 逐渐增加并发连接数至 1000
  Then 每新增 session 的内存增量大致恒定
    And 每 session 平均内存占用 ≤ 64KB（不含 socket 内核缓冲区）
    And 总内存占用在进程限制内（不出现 OOM）

> **说明**: 每 session 64KB 为估算上限（含 session 结构体 + 应用层缓冲元数据），最终指标需与设计文档对齐。
```

### @NFR-1.3 事件延迟不影响吞吐

```
Scenario: 高并发下事件处理延迟不导致吞吐下降
  Given 已有 500 条活跃 session
    And 其中大部分为低流量连接
  When 新增 1 条满负荷 TCP 流
  Then 该满负荷流的吞吐与仅有 1 条连接时的吞吐差异 ≤ 5%

> **说明**: 5% 为工程经验值，反映事件驱动框架在高并发下的调度开销上限。若实测超出，需分析 epoll 事件批处理或 session 遍历开销。
```

---

## NFR-2: 可靠性

### @NFR-2.1 WAN 中断检测与恢复

```
Scenario: WAN 链路中断后检测并清理死连接
  Given 2 条活跃 session 正在中继数据
  When WAN 物理链路断开（拔线）
  Then 在 keepalive 超时或重传超时后网关检测到中断
    And 清理所有不可达的 session
    And 日志记录 WAN 不可达事件
```

### @NFR-2.2 内存分配失败优雅降级

```
Scenario: 内存耗尽时拒绝新连接但不崩溃
  Given 系统可用内存极低
  When 新连接到达需要分配 session 内存
  Then 该连接被拒绝
    And 日志记录内存分配失败
    And 已有连接继续正常运行不崩溃
```

### @NFR-2.3 连接数超限拒绝

> **说明**: 此验收场景与 @FR-6.2 覆盖同一行为（session 数超限拒绝），但侧重验证进程不崩溃的可靠性维度。具体 scenario 见 @FR-6.2，此处追加可靠性断言。

```
Scenario: 达到最大 session 数后拒绝新连接且进程稳定
  Given 配置最大 session = 100
    And 当前已有 100 条活跃 session
  When 第 101 个连接到达
  Then 该连接被拒绝（见 @FR-6.2）
    And 网关进程持续稳定运行不崩溃
    And 连续 10 次超限连接请求后进程状态正常
```

---

## NFR-3: 安全性

### @NFR-3.1 仅处理目标 TCP 流量

```
Scenario: 非目标端口 TCP 流量不被代理
  Given 网关配置 --listen-port 8080
    And 存在发往端口 22（SSH）的 TCP 流量
  When TCP 流量到达网关
  Then 目的端口 22 的流量被直接 L2 转发
    And 目的端口 8080 的流量被代理
```

### @NFR-3.2 非目标流量正常 L2 转发

```
Scenario: 非 TCP 流量不进入代理处理路径
  Given 网关已正常启动
    And 存在 UDP、ICMP 等非 TCP 流量
  When 这些流量经过网关
  Then 非 TCP 流量均走直接 L2 转发路径
    And 不被 TCP 代理逻辑处理或记录为 session
```

---

## NFR-4: 可测试性

### @NFR-4.1 无物理网卡测试模式

```
Scenario: 测试模式下无需物理网卡即可运行
  Given 主机无 netmap 兼容网卡
    And 使用 raw socket 模式
  When 启动网关并建立端到端连接
  Then 网关正常启动
    And 端到端数据转发功能正常
    And 可用于自动化测试
```

### @NFR-4.2 多实例并行测试

```
Scenario: 同一主机多实例互不干扰
  Given 启动实例 A，使用端口对 9001-9002
    And 启动实例 B，使用端口对 9003-9004
  When A 和 B 同时进行数据转发
  Then 两个实例独立运行，互不干扰
    And A 的 session 不出现在 B 的统计中，反之亦然
```

---

## 需求追溯矩阵

下表汇总各测试用例与需求的对应关系：

| 需求 | 验收用例 |
|------|---------|
| FR-1.1 | 双网卡绑定验证 (2 scenarios) |
| FR-1.2 | netmap generic 模式接入 (1 scenario) |
| FR-1.3 | raw socket 回退 (2 scenarios) |
| FR-1.4 | NIC 共享 (1 scenario) |
| FR-2.1 | L2 转发 (2 scenarios) |
| FR-2.2 | 网关无 IP 地址 (1 scenario) |
| FR-2.3 | 非 TCP 流量直接 L2 转发 (2 scenarios) |
| FR-2.4 | ARP 帧穿越 (1 scenario) |
| FR-2.5 | 保留原始 MAC 地址 (1 scenario) |
| FR-3.1 | 三段独立 TCP 连接 (2 scenarios 含单网关+端到端) |
| FR-3.2 | 独立 seq/窗口/时间戳 (1 scenario) |
| FR-3.3 | 数据中继与地址保留 (2 scenarios) |
| FR-3.4 | 每流独立 session (1 scenario) |
| FR-4.1 | BBR 拥塞控制 (2 scenarios) |
| FR-4.2 | 自动缓冲区调节 (3 scenarios 含 SESS_BUF_MAX + rmem_max) |
| FR-4.3 | SACK 启用 (1 scenario) |
| FR-4.4 | Window Scaling 启用 (1 scenario) |
| FR-4.5 | TCP Timestamps 启用 (1 scenario) |
| FR-4.6 | 减少小包发送 (1 scenario) |
| FR-4.7 | 空闲保持拥塞窗口 (1 scenario) |
| FR-4.8 | 长时间丢包恢复 (2 scenarios) |
| FR-4.9 | Nagle 禁用 (1 scenario) |
| FR-4.10 | PMTU 自动探测 (1 scenario) |
| FR-4.11 | 发送速率控制 (2 scenarios) |
| FR-4.12 | RED 丢包机制 (1 scenario) |
| FR-4.13 | RED 参数可配置 (2 scenarios) |
| FR-4.14 | 全流量速率控制 (1 scenario) |
| FR-4.15 | TCP 流量优先发送 (2 scenarios) |
| FR-4.16 | 最小非 TCP 带宽占比 (2 scenarios) |
| FR-5.1 | WAN socket SCPS-TP 能力协商 (2 scenarios) |
| FR-5.2 | LAN socket 不启用 SCPS-TP (1 scenario) |
| FR-5.3 | 编译时 SCPS-TP 可配置 (2 scenarios 含运行时关闭) |
| FR-6.1 | 事件驱动模型 (1 scenario) |
| FR-6.2 | 最大并发 session 限制 (1 scenario) |
| FR-6.3 | 连接建立超时 (2 scenarios LAN+WAN) |
| FR-6.4 | TCP keepalive 检测死连接 (1 scenario) |
| FR-6.5 | Session 生命周期管理 (3 scenarios 含 FIN+RST) |
| FR-6.6 | 双向独立数据缓冲 (1 scenario) |
| FR-7.1 | 启动参数与配置文件 (2 scenarios) |
| FR-7.2 | 必须参数校验 (2 scenarios) |
| FR-7.3 | 可选参数生效 (5 scenarios: listen-port, cc-algo, keepalive, WAN MTU, RED) |
| FR-7.4 | 运行时统计查询 (1 scenario) |
| FR-8.1 | 分级日志 (2 scenarios) |
| FR-8.2 | 日志输出目标 (2 scenarios) |
| FR-8.3 | 统计指标 (1 scenario) |
| FR-9.1 | 优雅关闭 (3 scenarios: SIGTERM+SIGINT+超时强制) |
| FR-9.2 | 运行时统计信号 (1 scenario) |
| NFR-1.1 | 吞吐量接近线速 (2 scenarios) |
| NFR-1.2 | 每 session 内存可控 (1 scenario) |
| NFR-1.3 | 事件延迟不影响吞吐 (1 scenario) |
| NFR-2.1 | WAN 中断检测与恢复 (1 scenario) |
| NFR-2.2 | 内存分配失败优雅降级 (1 scenario) |
| NFR-2.3 | 连接数超限拒绝不崩溃 (引用 FR-6.2 + 稳定性追加) |
| NFR-3.1 | 仅处理目标 TCP 流量 (1 scenario) |
| NFR-3.2 | 非目标流量正常 L2 转发 (1 scenario) |
| NFR-4.1 | 无物理网卡测试模式 (1 scenario) |
| NFR-4.2 | 多实例并行测试 (1 scenario) |
