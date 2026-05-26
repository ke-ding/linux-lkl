# 这是linux kernel library的源代码
# 现在打算基于这个源代码实现scps-tp的透明gaweway功能,即实现内网（低时延）到外网（高时延）的数据透明转发，通常按对布署。外网端对通（有400-1500ms的RTT时延），内端连接本地低时延网络。
# 目标是实现分组的透明转发并通过修改默认的tcp行为（更大的缓存、SACK等）为高时延的外部网络数据传输过程提供“加速”的效果。
# 网关本身是没有IP地址的：host1<->网关1<->网关2<->host2, 只有host1和host2有IP地址。
# 本文件夹系下有很多内核特性的源代码。你只需关心tcp/ip网络相关的部分、其它部分忽略。
# 请在debug时务必遵循一个原则：永远不要怀疑lkl内核original的源代码有bug，bug一定是后没的设备、驱动、补丁带进来的！切记！切记！
# LKL编译规则
- 始终使用 ARCH=lkl 环境变量。
- 使用默认配置文件 `arch/lkl/configs/defconfig`。
- 干净、全新编译流程：
  2. `make ARCH=lkl mrproper`
  2. `make ARCH=lkl defconfig`
  3. `make ARCH=lkl -C tools/lkl`, 并且应该加上参数-jN，N为自动检测cpu核心数量
- 增量编译流程：
  1. `rm tools/lkl/lib/lkl.o`
  2. `make ARCH=lkl -C tools/lkl`, 并且应该加上参数-jN，N为自动检测cpu核心数量
# 默认情况下，主程序是从主机的两块物理网卡通过netmap方式读写数据再和lkl环境交互，但如果主机不具备netmap的运行环境的情况下，可通过开关参数（如通过配置lkl的CONFIG_USE_RAWSOCK）将主机收发分组的方式回退到raw的方式。但不管采用哪种方式，从主机拿到数据后与lkl的交互方式保持一致。
# 在wan出口之前实现一个发送速控制的模块，核心功能是保证发送速率不超过设定的wan口速率，速率超过限定速率时通过RED方式进行分组丢弃。
# 使用git提交时，不要加CoAuthor，但请加入提交概要，概要应逐条用英语说明主要改动
# 所有文档保存在./tools/lkl/docs/
