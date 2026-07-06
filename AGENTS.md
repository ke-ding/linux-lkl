# 这是linux kernel library的源代码
# 现在打算基于这个源代码实现scps-tp的透明gaweway功能,即实现内网（低时延）到外网（高时延）的数据透明转发，通常按对布署。外网端对通（有400-1500ms的RTT时延），内端连接本地低时延网络。
# 目标是实现分组的透明转发并通过修改默认的tcp行为（更大的缓存、SACK等）为高时延的外部网络数据传输过程提供“加速”的效果。
# 网关本身是没有IP地址的：host1<->网关1<->网关2<->host2, 只有host1和host2有IP地址。
# 本文件夹系下有很多内核特性的源代码。你只需关心tcp/ip网络相关的部分、其它部分忽略。
# 请在debug时务必遵循一个原则：永远不要怀疑lkl内核original的源代码有bug，bug一定是后没的设备、驱动、补丁带进来的！切记！切记！
# LKL编译规则
- 始终使用 ARCH=lkl 环境变量。
- 使用默认配置文件 `arch/lkl/configs/defconfig`。
- 干净、全新编译流程之前的清理工作：
  1. `make ARCH=lkl mrproper`
  2. `rm -f tools/lkl/lib/lkl.o tools/lkl/Makefile.conf`
- 增量host编译流程：
  1. `make ARCH=lkl defconfig`
  2. `rm -f tools/lkl/lib/lkl.o tools/lkl/Makefile.conf`
  3. `make ARCH=lkl -C tools/lkl`, 并且应该加上参数-jN，N为自动检测cpu核心数量
- arm32增量交叉编译流程
  1. `make ARCH=lkl arm32_defconfig`
  2. `rm -f tools/lkl/lib/lkl.o tools/lkl/Makefile.conf`
  3. `make ARCH=lkl CROSS_COMPILE=/opt/arm32/arm-linux-gnueabihf- KCONFIG=arm32_defconfig -C tools/lkl`, 并且应该加上参数-jN，N为自动检测cpu核心数量
- arm64增量交叉编译流程
  1. `make ARCH=lkl arm64_defconfig`
  2. `rm -f tools/lkl/lib/lkl.o tools/lkl/Makefile.conf`
  3. `make ARCH=lkl CROSS_COMPILE=/opt/arm64/aarch64-linux-gnu- KCONFIG=arm64_defconfig -C tools/lkl`, 并且应该加上参数-jN，N为自动检测cpu核心数量
# 默认情况下，主程序是从主机的两块物理网卡通过netmap方式读写数据再和lkl环境交互，但如果主机不具备netmap的运行环境的情况下，可通过开关参数（如通过配置lkl的CONFIG_USE_RAWSOCK）将主机收发分组的方式回退到raw的方式。但不管采用哪种方式，从主机拿到数据后与lkl的交互方式保持一致。
# 在wan出口之前实现一个发送速控制的模块，核心功能是保证发送速率不超过设定的wan口速率，速率超过限定速率时通过RED方式进行分组丢弃。
# 使用git提交时，不要加CoAuthor，但请加入提交概要，概要应逐条用英语说明主要改动
# 所有文档保存在./tools/lkl/docs/
# e2e性能测试，测试结果和信道模拟测试结果基线做对比
## 当我们说模拟信道带宽W，时延D，丢包率L，时延抖动J满足约束：
- 双向带宽都是W，即任何一侧都看到的带宽是W
- 任何一个方向的时延都是D/2，即合起来两边看到的rtt时延为D
- 任何一侧看到的丢包率都是L（此为往返丢包率），单侧丢包率应为1-sqrt(1-L)
- 任何一侧看到的时延抖动都是J（此为往返时延的抖动），单侧的抖动应该是J/sqrt(2)
## 需要测试的带宽：9.6kbps 32kbps 64kbps 128kbps 256kbps 512kbps 1mbps 2mbps 8mbps 26mbps 35mbps 50mbps 100mbps 155mbps 622mbps
## 需要测试的时延(RTT)：10ms 300ms 500ms 1000ms 1400ms
## 需要测试的丢包率：0 0.1% 1% 3% 5% 8%
## 信道模拟基线
- 测试基线文件保存在 tools/lkl/tests/baselines/ 目录下
- 如测试基线文件不存在，先生成测试基线文件（运行 chan_bench.py）
- 测试基线文件的生成是模拟一种信道（特定带宽），使用无时延、无抖动、无丢包的情况，用iperf3做测试，测试300s时长并测试3组取平均数值，作为这个带宽的测试基线，并保存下来
### 基线文件命名：baseline_{bw}bps.json（如 baseline_100mbps.json）
### 信道构造方法：veth 对 + tc ingress police（veth 绕过 tbf/htb/netem rate egress qdisc，ingress police 是唯一有效的带宽约束手段）
- 在服务端 veth 上禁用 TSO/GSO/GRO（ethtool -K ... off），防止大段卸载放大 police 丢包
- 计算 burst = bw_mbps × 125 KB，匹配 TCP 窗口突发量
- 测试前先 ping 确认连通性
- 每轮 iperf3 服务端用 --daemon 模式，客户端用 -J 输出 JSON，取 sum_received.bits_per_second 作为该轮吞吐值
### 基线 JSON 格式如下：
    {
      "target_bw_mbps": <int>,
      "avg_mbps": <float>,
      "stdev_mbps": <float>,
      "efficiency_pct": <float>,
      "num_trials": <int>,
      "duration_s": <int>,
      "individual_results": [<float>, ...]
    }
## 网关加速性能测试
- 对网关加速性能在某个带宽的测试都和此基线对比
- 网关测试使用 perf_test.py，测试架构如下：
  client_ns (perf-v0-peer) <-> (perf-v0) gw1 (perf-wan0)
     <-> (perf-wan1) gw2 (perf-v1) <-> (perf-v1-peer) server_ns
  其中 LAN 侧由 veth 对连接，WAN 侧由独立 veth 对 (perf-wan0/perf-wan1) 模拟
- WAN 信道参数（带宽、时延、丢包、抖动）通过 fixtures/wan_sim.sh 施加 tc-netem 和 tc ingress police 到 WAN veth 对上
  - 用法：wan_sim.sh setup <iface> <bw_mbps> <rtt_ms> [loss_pct] [jitter_ms]
  - 每端各自施加 one_way = rtt_ms / 2 的 netem 时延
- 网关以非测试模式启动（--io-mode rawsock），LAN 和 WAN 各使用一个 rawsock veth 接口
- 测试参数（--bw --rtt --loss --jitter）需与目标信道规格一致
- 网关测试结果与同带宽基线对比，计算加速效率 = 网关吞吐 / 基线吞吐
# 测试模式与发布模式
- 默认编译为测试模式（定义 `LKL_HOST_CONFIG_IPACC_TEST_MODE`），启用 `--test-mode` 和 `--wan-fd` 参数，用于socketpair方式的测试（无需物理网卡）
- 发布模式需设置环境变量 `IPACC_RELEASE`，此时不定义测试宏，禁用测试相关参数
# E2E测试注意事项
- E2E测试（pytest）需要root权限，因为涉及网络命名空间、veth对、tc操作
- 运行命令：`sudo pytest tools/lkl/tests/`
- 单元测试不需要root：`make -C tools/lkl/tests/unit run`
# 代码格式化
- 项目根目录有 `.clang-format` 文件（Linux内核风格：tabs, 8空格缩进, 80列）
- clang-format仅适用于 `tools/lkl/ipacc-ng/` 下的应用代码，不适用于内核源代码或内核补丁
- 内核代码遵循Linux内核编码风格，由 `checkpatch.pl` 检查
