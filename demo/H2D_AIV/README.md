# 双 AIV 核 H2D 直读基线

一张 NPU 上的两个 AIV 核主动提交 URMA READ，从 CPU Host 的只读 segment 读取数据到本卡 HBM。每核独占一个 NPU Jetty、一对 SQ/CQ 和一个 Host 目标 Jetty。Host 负责准备数据、建链、下发和校验，实际载荷由 URMA 硬件搬运。

本目录可独立构建。第一阶段采用标量逐条构造 WQE、写 SQ 并清理缓存行，每批只敲一次 SQ doorbell。暂未实现 SIMT、UB 组批和 V/M/S 三阶段流水。

[950DT 双核上卡记录](results/950dt-20261226-154741/README.md)覆盖 4 KiB 探测、默认规模、尾批和队列回绕。两核合计 8192 × 656 B、每批 128 条时，200 个计时样本平均 1882.291 µs，P95 为 1885.914 µs，有效带宽 2.855 GB/s。

[空闲卡 0 复测](results/950dt-20261226-160134/README.md)使用相同的两份二进制和采样口径，200 个样本平均 1886.161 µs，P95 为 1890.787 µs，有效带宽 2.849 GB/s。

## 构建

目标环境为 Linux aarch64、Ascend 950DT、CANN 9.2.1。需要支持 C++17 的 g++、CANN 的 ccec 和 ld.lld、匹配的 HCCP 与 liburma 开发头文件、infiniband/verbs.h 及 libra、libascendcl、libruntime、liburma 动态库。请保证运行时使用与头文件匹配的库。

```bash
cd demo/H2D_AIV
source /usr/local/Ascend/cann/set_env.sh
# 如果 SDK 未自带这些头文件，将下面的变量改为对应的头文件目录
export HCCP_INC=/path/to/directory/containing/hccp_ctx.h
export URMA_INC=/usr/include/ub/umdk/urma
make -j2
```

默认从 `$ASCEND_HOME_PATH/include/network` 查找 HCCP 头文件。`make host` 单独构建控制程序，`make check-host` 只编译 Host 目标文件，无需链接设备库。完整构建得到 `build/h2d_aiv` 和 `build/h2d_read.o`，程序从自身所在目录加载内核。

仅运行 CPU 测试需要 Linux、g++ 和 make。

```bash
make test
make test-sanitize
```

测试用两个线程执行与设备共用的 [WQE 编码和队列循环](kernel/submit.h)，用内存模型消费 SQ、模拟 DMA 并产生 CQE。覆盖尾批、探测后复用队列、两种回绕、错误 CQE、超时和哨兵破坏。更换设备、端口或 SDK 后需重新上卡确认 ABI、缓存可见性和数据可达性。

## 运行

先确认物理 NPU 可用、Host UDMA 设备与 NPU 匹配、进程可访问所需设备及锁页资源。容器内还需映射 NPU、HDC 和所选 Host UDMA 设备、UMMU TID 等，确保首次写入线程可以绑定到指定 CPU。

```text
h2d_aiv list PHYSICAL_NPU HOST_DEVICE
h2d_aiv host|link|smoke PHYSICAL_NPU NPU_EID HOST_DEVICE HOST_EID TOUCH_CPU NODE
h2d_aiv read PHYSICAL_NPU NPU_EID HOST_DEVICE HOST_EID TOUCH_CPU NODE [BLOCKS [BATCH [ROUNDS]]]
```

- `PHYSICAL_NPU` 是物理卡号。程序转换到 ACL 逻辑 ID 并反查确认。两个 EID 以 IPv6 格式手工提供，各自须在对应设备上唯一匹配。
- `TOUCH_CPU` 是首次写入源页的逻辑 CPU 号，`NODE` 是期望的源内存 NUMA 节点。程序在首次写入、注册后和结束时检查 `/proc/self/numa_maps`。Host UDMA 所在节点与源页位置分别记录。
- `BLOCKS` 为两核合计 2～8192，默认 8192。每核的 `BATCH` 为 1～128，默认 128。批量测试的 `ROUNDS` 为 1～1000，默认 1。
- `host` 只准备 Host 资源并查询 Host 侧 CTP。`link` 还创建 NPU 资源并导入两只 Host Jetty。这两项均不下发 READ。
- `smoke` 让两核各读一条独立的 4 KiB 数据。`read` 在同一连接上先自动执行一次双核探测，两核 CQE 和 HBM 都验证成功后才开始批量读取。

以下为一组机器相关的参数示例。请先用 `list` 核对本机枚举结果，再按实际拓扑填写参数。跨亲和组的 EID 即使能导入 Jetty，也可能在首条 READ 报错。

```bash
./build/h2d_aiv list 2 udmac1d1e4
pair=(2 ::200:10:0:df66:4106 udmac1d1e4 ::7f:400:10:0:df6a:cb06 288 3)
./build/h2d_aiv smoke "${pair[@]}"
./build/h2d_aiv read "${pair[@]}"
./build/h2d_aiv read "${pair[@]}" 513 128 2
```

完整上卡验收在遇到首个错误时停止。

```bash
bash tests/validate.sh "${pair[@]}"
```

## 数据与完成检查

Host 将批量区按系统页向上取整，再在同一只读 segment 中放置两块 4 KiB 探测数据。批量读取使用独立的逻辑边界。Host 源步长 2048 B，HBM 目标步长 1024 B，每块只读 656 B。每轮开始前将 HBM 填为 `0xA5`，结束后逐字节校验业务数据、368 B 行间隙及尾部保护区。退出前检查 Host 数据及 `0x5A` 填充区。

| 用例 | 核 0 / 核 1 的 READ 数 | 每核 SQ doorbell 数，也即预期成功 CQE 数 |
|---|---|---|
| 4 KiB 探测 | 1 / 1 | 1 / 1 |
| 513 块，批量 128 | 257 / 256 | 3 / 2 |
| 8192 块，批量 31 | 4096 / 4096 | 133 / 133 |
| 8192 块，批量 128 | 4096 / 4096 | 32 / 32 |

`submitted`、`doorbells`、`cqes` 为当前轮计数。`pi`、`ci` 为包含探测在内的累计游标。每轮开始时前一轮已全部回收。按 C310 的每个 SQ WR 预留 4 个 WQEBB 的约定，SQ 和 CQ 均有 32768 个 64 B 槽，每核每轮最多提交 4096 条。探测后执行 8 轮 8192 块可跨过 SQ 边界，批量设为 1 时还会跨过 CQ 边界。

每个批次只在最后一条 READ 设置 fence 和 CQE。AIV 按 owner 轮询，检查 status 与 substatus，正常时收齐全部完成项再更新 CQ doorbell。日志中 `result` 为软件状态，0 成功，1 参数无效，2 轮询超时，3 CQE 错误。出现 `0x02020006` 时记录的 status 和 substatus 均为 2，需核对实际 EID 路由和访问凭据。无法确认 DMA 完成或资源安全释放时，进程以 2 退出，跳过手动释放。

ACL Event 只包围一次双核 kernel，包括提交和等待完成。计时排除建链、初始化、上下文下发及回读校验。探测与批量结果单独统计，默认批量的有效字节数为 5,373,952 B。带宽按有效字节数除以平均耗时计算，采用十进制 GB/s。

## 源码

- [host/source.h](host/source.h) 管理 Host 页、只读 segment、JFC、JFR、Jetty 和 CTP。两个目标 Jetty 共享只读源区。
- [host/device.h](host/device.h) 管理 HCCP、HBM SVM 查询、两套队列和显式 CTP/RM 导入。各端查询最多两个 CTP，按核取用，若只返回一个候选则两核用同一候选。实际可达性由探测确认。
- [host/plan.h](host/plan.h) 负责参数、分块、校验和游标。奇数块时核 0 多一块，核 1 从核 0 结束的下一块开始。
- [host/main.cpp](host/main.cpp) 通过 ACL 下发两个 AIV block，检查完成报告并回读 HBM。Host 到设备的 ACL 拷贝只传任务描述。
- [common/abi.h](common/abi.h) 定义每核独立的 128 B 请求和 64 B 报告。
- [kernel/read.cpp](kernel/read.cpp) 中的 `h2d_read` 按 AIV 的 block 索引选择独占的 QP，并调用 [kernel/submit.h](kernel/submit.h) 中的 `udma_qp_get`。其中 `udma_qp_get_nbi` 逐条写 SQ、按批敲 doorbell，`udma_qp_quiet` 在全部提交后统一回收 CQE。这些函数由本示例独立实现，无需链接 SHMEM。
