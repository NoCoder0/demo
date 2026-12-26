# 用 HCCP 和 AIV 在两张 Ascend 950DT 之间读写 HBM

一个进程、两个 Host 线程，每个线程绑定一张卡。两端都建立 UB CTP/RM 连接，只有 rank0 启动 AIV。READ 从 rank1 的源区读到 rank0 的目标区，WRITE 从 rank0 的源区写到 rank1 的目标区。每个 AIV 核独占一个 Jetty 和一个 JFC。

本示例直接调用 HCCP、ACL 和 Runtime。对照实现保留在 [2.1.1_aiv_direct_pipeline](../2.1.1_aiv_direct_pipeline/README.md)。独立路径不调用 HCCL、HCOMM、ACLSHMEM，不创建 CPU Jetty，不使用 SSD、TCP 交换或端点文件。

**HBM 只使用 SVM 提供的访问凭据。** 每个线程在当前卡上分配 HBM，向 Runtime 查询各自区间的 `TokenID` 和 `TokenValue`。双方交换的 `Region` 只有 `va`、`size`、`tid`、`token` 四个字段。HCCP 仍负责创建通信队列、查询 CTP 和导入对端 Jetty。Jetty 的 key 和 token 独立于 HBM 的访问凭据。

## 复现实验

实测使用 Linux aarch64、两张 Ascend 950DT、CANN 9.2.1、驱动 26.3.0.b070，以及本机已有的 `quay.io/ascend/vllm-ascend:v0.34.0rc1-a5-openeuler` 镜像。镜像提供编译环境，编译和执行均使用只读挂入的 CANN 9.2.1。vLLM 本身不参与测试。

`container.sh` 启动一次性容器，关闭外部网络，挂载只读驱动和 CANN，复制源码到容器内编译。默认映射本机物理卡 0、1 和对应 HDC 设备 `uburma/udmac1d1e2`、`uburma/udmac1d1e3`，另映射 `davinci_manager`、`hisi_hdc` 和 `ummu/tid`。换卡时同时指定 `NPU_PAIR` 和 `HDC_PAIR`。HDC 设备供初始化使用，需要在启动容器前核实映射。建链用的 EID 在容器内另行枚举。脚本启动前检查物理卡空闲状态，验收脚本在每项开始前再检查一次。检查不能独占设备，共享机器仍需按作业调度安排使用。

测试机的 CANN 安装树有 `libra.so`，缺少 HCCP 头文件。单独提供 `include/network`，或把 `HCCP_INC` 指向含 `hccp_ctx.h` 等文件的目录。也可指定 `HCOMM_SRC`，默认取相邻仓库 `../../../hcomm` 下的 `src/base_comm/resources/hccp/inc/network`。本次使用 `hcomm@c9e5557f10129af73e356e6a1a4517599b688d4c` 的声明。编译期的 `infiniband/verbs.h` 由镜像提供。更换 SDK 时需核对结构体、队列和 WQE 布局。

### 手工指定 EID

`list` 只需两个 ACL 逻辑设备 ID。其余模式都必须在设备 ID 后面传入两个完整的 IPv6 格式 EID，依次对应 rank0 和 rank1。对调设备时也要对调地址。程序不读取 `EID0`、`EID1` 环境变量。

```text
./udma_demo list DEV0 DEV1
./udma_demo link DEV0 DEV1 EID0 EID1 [CORES]
./udma_demo read4k|write4k DEV0 DEV1 EID0 EID1
./udma_demo read|write DEV0 DEV1 EID0 EID1 [CORES [BLOCKS [BATCH]]]
```

先用 `list` 查看两个 rank 对应的物理卡和地址列表，结合本机的物理连接确认一对可互通的 EID。下表是这台机器上验证过的地址，仅供核对。换机器或换卡后重新确认。

| 物理卡对 | rank0 的 EID | rank1 的 EID | 两端 eidIndex |
| --- | --- | --- | --- |
| 0 → 1 | `::47:500:10:0:df66:1800` | `::47:500:10:0:df66:3801` | 2、2 |
| 2 → 4 | `::44:500:10:0:df66:5502` | `::42:500:10:0:df66:9304` | 5、7 |

在 Linux 主机上使用一次性容器，以下示例的物理卡为 0、1。

```bash
cd demo/aiv_hccp_urma
# 源码包内若已有 include/network，可省略这一行
export HCOMM_SRC=/path/to/hcomm
bash container.sh ./udma_demo list 0 1
eid0=::47:500:10:0:df66:1800
eid1=::47:500:10:0:df66:3801
bash container.sh ./udma_demo link 0 1 "$eid0" "$eid1"
bash container.sh ./udma_demo read4k 0 1 "$eid0" "$eid1"
bash container.sh --check "$eid0" "$eid1"
```

`--check` 运行全部设备验收，容器退出后删除。另一对物理卡 2、4 在容器内也映射为逻辑卡 0、1。

```bash
NPU_PAIR=2,4 HDC_PAIR=udmac1d1e4,udmac0d1e2 bash container.sh ./udma_demo list 0 1
NPU_PAIR=2,4 HDC_PAIR=udmac1d1e4,udmac0d1e2 bash container.sh ./udma_demo read 0 1 \
    ::44:500:10:0:df66:5502 ::42:500:10:0:df66:9304 2 8192 128
```

若已经在按上述方式映射物理卡 0、1 的容器内，可在源码目录运行以下命令。内核文件相对当前目录加载。

```bash
source /usr/local/Ascend/cann-9.2.1/set_env.sh
make check-eid   # 只测试参数解析和索引查询，无需 NPU
make -j2
make list DEVICES="0 1"
eid0=::47:500:10:0:df66:1800
eid1=::47:500:10:0:df66:3801
make link-only DEVICES="0 1" EIDS="$eid0 $eid1"
./udma_demo write4k 0 1 "$eid0" "$eid1"
./udma_demo read 0 1 "$eid0" "$eid1" 2 513 128
./udma_demo write 0 1 "$eid0" "$eid1" 2 8192 128
make run DEVICES="0 1" EIDS="$eid0 $eid1"
make check DEVICES="0 1" EIDS="$eid0 $eid1"
```

`link` 可指定 1 或 2 核且不加载内核。`read4k`、`write4k` 固定一核一条。`read`、`write` 支持 1 或 2 核、核数至 8192 块、每批 1 至 128 条。直接运行二进制前自行确认设备空闲。`make check` 把结果写到当前容器的 `results/run.*`，包括逐例日志、依赖列表和源码及二进制摘要。

[Device::LookupEid](host/device.h) 对 `RaGetDevEidInfoList` 的返回值逐条比对完整的 16 字节 EID。每端必须恰好匹配一条记录，直接沿用该记录的 `eidIndex`。两端都匹配后才调用 `RaCtxInit`。程序不读取拓扑文件，也不判定这两个端口是否互通。

**双端导入 Jetty 成功后仍需检验数据面。** 在本机上，早期显式注册内存的版本用 `d0e3`、索引 0 的一对 EID 能完成 CTP 查询、内存和 Jetty 导入，但首次 4 KiB READ 收到 `0x02020006`。按该平台 CQE 定义，status 2、substatus 2 表示本端访问错误。改用对照程序选出的 EID 后，原有 WQE 和 token 处理通过。这个对照只能说明该卡对上选择 EID 会影响结果，未定位旧端口的底层限制。

## 建链和数据路径

1. `host/device.h` 在各自线程执行 `aclrtSetDevice`，用 `aclrtGetPhyDevIdByLogicDevId` 转为物理 ID。调用 `rtOpenNetService` 并传入 `--hdcType=18`，再执行异步 HDC 已开启的 `RaInit`。省略前一步时实测 `RaInit` 返回 128000，日志中设备进程 PID 查询失败。容器缺少 HDC 所需的 UB 设备或 UMMU 设备时，失败更早，`aclrtSetDevice` 返回 507033。
2. [HbmBuffer::Allocate](host/endpoint.h) 在 `RaCtxInit` 后用 `aclrtMalloc` 分配源区和目标区，按 4 KiB 对齐并预留尾部哨兵。对每个区间的 VA 和长度调用 `rtUbDevQueryInfo(QUERY_PROCESS_TOKEN)`，将返回的原始 `tokenId` 右移 8 位一次，检查能放入 WQE 的 20 位 TID 字段，保留同次查询的 `tokenValue`。查询失败即终止建链，不回退到 HCCP 显式注册。该路径要求 SVM 已为相应区间提供可用的 UB 访问凭据，不能直接套用于普通 Host 内存。
3. 两端按核创建 `JFC_MODE_USER_CTL_NORMAL` 和 `JETTY_MODE_USER_CTL_NORMAL`，使用 `CONN_RM`、共享 JFR。检查 SQ、CQ、SQ DB、CQ 软件 DB 的地址与对齐及返回的 64 B WQEBB/CQE 大小。`Queue::Create` 固定申请 8192 个 SQ WR 和 32768 个 CQE。按当前 ABI 每个 WR 预留 4 个 WQEBB，SQ 容量为 32768 个 WQEBB。RQ 深度为 64。
4. 同进程的 `EndpointDesc` 保存 EID、源和目标 `Region`、Jetty key 和长度、Jetty token、PSN、TP handle。双方分别以本端、对端的顺序做 `RaGetTpInfoListAsync`，轮询 `RaGetAsyncReqResult`，超时为 10 秒。交换结果后各自调用 `RaCtxQpImport`，只导入对端 Jetty，使用显式导入、明文 token 策略、CTP、tag 0。发送 PSN 来自本端，接收 PSN 来自对端。保存各自返回的 TPN。
5. `host/transfer.h` 向 rank0 下发 `common/udma.h` 定义的每核 192 B 上下文，远端 EID 的 16 字节整体逆序。`kernel/udma.cpp` 按 64 B 单 SGE 写 SQ，READ 操作码为 6，WRITE 为 3。每批中间项 ODR 5，末项 ODR 6 并设置 fence 和 CQE 位。逐条清理 SQ 缓存行，每批用 `st_dev` 发布 SQ head。每核提交完自己的所有批次后，再逐个轮询 CQE，核对 owner、status 和 substatus，最后只更新一次 CQ DB。每个 CQE 最多轮询 100 万次。例如单核 8192 块、每批 128 条时，提交 64 批，收齐 64 个 CQE。AIV 不通过数据缓存访问载荷。
6. 两端同步后分别从各自设备回读完整源区、目标区，逐字节检查块号高低位、内容、间隙和尾部哨兵。Host 还核对每核发出条数、完成数和最后一个 CQE 的 owner。正常退出时双方先解除对端 Jetty 导入，汇合后销毁 Jetty 和 JFC，用 `aclrtFree` 释放原始 HBM 分配，再关闭 RA 和网络服务并解除本进程的设备引用。普通失败会唤醒对端。异步查询或 DMA 完成情况无法确认时进程以 2 退出，避免提前手工释放在途资源。

[MakeContext](host/transfer.h) 在 READ 时取 rank1 的 `src`，在 WRITE 时取 rank1 的 `dst`。[BuildWqe](kernel/udma.cpp) 把该区间的 TID、TokenValue 和远端地址分别写入 `wqe[1]`、`wqe[4]`、`wqe[5]`。每条 WQE 只携带一对远端内存凭据。

## 验收记录

当前版本的 `validate.sh` 检查 SQ、CQ 深度均为 32768。每核单次最多提交 8192 块，单次从空队列开始的用例不会回绕。批量 32 和 31 的用例分别检查整批和尾批。

### 历史实测（`5202146`，SQ 512、CQ 64）

2026-12-25 在上述一次性容器内用物理卡 0、1 和手工指定的 `udmac0d1e5` EID 运行 `validate.sh`，当时每批等待一次，通过全部 12 项验收。离散布局沿用原 Demo，块长 656 B，源间距 2048 B，目标间距 1024 B。源间隙填 0x5A，目标间隙填 0xA5。所有读写均从目标卡做 D2H 回读，另校验源卡和两端未参与传输的区域。

| 阶段 | 用例 | 实测结果 |
| --- | --- | --- |
| P0 | 两端列 EID | 通过，每端 20 项 |
| P1 | 单 Jetty 双向 link-only | 通过，两端均查询到源区和目标区的 SVM 凭据，只交换 32 B 的 Jetty key，无内存 key |
| P2 / P3 | 单核 4 KiB READ、WRITE | 各通过 1 条，分别回读 rank0、rank1 |
| P4 | 单核 READ，513 块，批量 128 | 通过，5 个 CQE，尾批 1 条 |
| P4 | 单核 READ，8192 块，批量 128 | 通过，64 个 CQE，SQ 16 圈，CQ 1 圈 |
| P4 | 单核 READ，8192 块，批量 32 | 通过，256 个 CQE，SQ 16 圈，CQ 4 圈 |
| P4 | 单核 WRITE，8192 块，批量 31 | 通过，265 个 CQE，批内跨 SQ 边界，CQ 4 圈 |
| P5 | 双核 READ、WRITE，各 513 块，批量 128 | 均通过，分配 257 / 256 块，完成 3 / 2 批，336528 B |
| P5 | 双核 READ、WRITE，各 8192 块，批量 128 | 均通过，各核完成 32 批，合计 5373952 B |

上述 12 项用于正确性验收，未验证其他板型、其他 CANN 版本或多机。此前另行编译的 HCOMM 对照 Demo 在双核 READ 的 513 和 8192 块上也均通过，分别为 3 / 2 批和 32 / 32 批。对照程序的 SQ、CQ 深度均为 32768。

早期版本另做过两项排错验证。给 rank0 指定不存在的 EID 时，rank1 能收到中止通知，进程以 1 返回。通过 `container.sh` 另起容器复测期间曾出现一次 `aclInit` 返回 500000，当时前一个测试容器尚未关闭。关闭前一个容器后，在两个新容器中分别通过 4 KiB READ 和显式指定 EID 的双核 8192 块 READ。没有确认这次初始化失败的唯一原因。

### 动态依赖

`validate.sh` 先用 `readelf --dyn-syms --wide` 将程序的导入符号写入 `imports.txt`。本次确认 `udma_demo` 引用 `rtUbDevQueryInfo` 和 `RaCtxQpImport`，没有引用 `RaCtxTokenId*`、`RaCtxLmem*` 或 `RaCtxRmem*`。这项检查只覆盖应用直接调用的接口，SVM 和驱动内部仍会管理 URMA 资源。

`validate.sh` 同时使用 `readelf -d`、`ldd` 和一次双核 WRITE 的 `LD_DEBUG=libs` 加载记录。本次直接依赖中的 CANN 库为 `libra.so`、`libascendcl.so`、`libruntime.so`。三种检查均未发现 `libhccl`、`libhcomm` 或 SHMEM 运行库。`libra_hdc.so`、`libra_peer.so` 和 `libascend_hal.so` 出现在间接依赖中。后者依赖 `liburma.so.0` 与 `liburma_common.so.0`，运行时也加载了 UDMA 插件。应用本身没有调用 CPU 侧 liburma API。

### 参考实现

[MFlashKV 建链](https://github.com/MiniMax-AI/MFlashKV/blob/main/src/ascend/link.cc) 与 [MFlashKV 队列提交](https://github.com/MiniMax-AI/MFlashKV/blob/main/src/ascend/queue_udma.cpp) 提供了 HCCP 与 AIV 的接口参考。双 NPU 路径还核对了本地 hcomm 的 `hccp_hdc_manager.cc`、`orion_adapter_tsd.cc`、`dev_ub_connection.cc`、`aiv_urma_transport.cc`、`hcomm_adapter_rts.cc`，以及 shmem 的 `shmem_device_udma.hpp` 和 CANN 9.2.1 的 `hcomm_aiv_urma.h`。
