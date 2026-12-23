# 用 HCCP 和 AIV 在两张 Ascend 950DT 之间读写 HBM

一个进程、两个 Host 线程，每个线程绑定一张卡。两端都建立 UB CTP/RM 连接，只有 rank0 启动 AIV。READ 从 rank1 的源区读到 rank0 的目标区，WRITE 从 rank0 的源区写到 rank1 的目标区。每个 AIV 核独占一个 Jetty 和一个 JFC。

本示例直接调用 HCCP、ACL 和 Runtime。对照实现保留在 [2.1.1_aiv_direct_pipeline](../2.1.1_aiv_direct_pipeline/README.md)。独立路径不调用 HCCL、HCOMM、ACLSHMEM，不创建 CPU Jetty，不使用 SSD、TCP 交换或端点文件。

## 复现实验

实测使用 Linux aarch64、两张 Ascend 950DT、CANN 9.2.1、驱动 26.3.0.b070，以及本机已有的 `quay.io/ascend/vllm-ascend:v0.34.0rc1-a5-openeuler` 镜像。镜像提供编译环境，编译和执行均使用只读挂入的 CANN 9.2.1。vLLM 本身不参与测试。

**本机预设只适用于已核对的 0、1 号物理卡和 HDC 设备映射。** `container.sh` 启动一次性容器，关闭外部网络，挂载只读驱动和 CANN，复制源码到容器内编译。映射 `davinci0`、`davinci1`、`davinci_manager`、`hisi_hdc`、`uburma/udmac1d1e2`、`uburma/udmac1d1e3` 和 `ummu/tid`。脚本在启动前检查空闲状态，验收脚本在每项开始前再检查一次。检查不能独占设备，共享机器仍需按作业调度安排使用。

测试机的 CANN 安装树有 `libra.so`，缺少 HCCP 头文件。单独提供 `include/network`，或把 `HCCP_INC` 指向含 `hccp_ctx.h` 等文件的目录。也可指定 `HCOMM_SRC`，默认取相邻仓库 `../../../hcomm` 下的 `src/base_comm/resources/hccp/inc/network`。本次使用 `hcomm@c9e5557f10129af73e356e6a1a4517599b688d4c` 的声明。编译期的 `infiniband/verbs.h` 由镜像提供。更换 SDK 时需核对结构体、队列和 WQE 布局。

在这台机器的 Linux 终端中运行以下命令。通过 `bash` 启动脚本即可。

```bash
cd demo/aiv_hccp_urma
# 源码包内若已有 include/network，可省略这一行
export HCOMM_SRC=/path/to/hcomm
bash container.sh ./udma_demo list 0 1
bash container.sh ./udma_demo read4k 0 1
bash container.sh
```

最后一条执行全部验收，退出后删除本次容器。需要保存终端结果时可将输出重定向到文件。若已在按上述方式映射设备的容器中，可在源码目录运行以下命令。内核文件相对当前目录加载。

```bash
source /usr/local/Ascend/cann-9.2.1/set_env.sh
make -j2
make list DEVICES="0 1"
make link-only DEVICES="0 1"
./udma_demo read4k 0 1
./udma_demo write4k 0 1
./udma_demo read 0 1 2 513 128
./udma_demo write 0 1 2 8192 128
make check DEVICES="0 1"
```

`udma_demo MODE DEV0 DEV1 [CORES [BLOCKS [BATCH]]]` 接受 ACL 逻辑 ID。模式 `list` 只枚举，`link` 可指定 1 或 2 核且不加载内核，`read4k`、`write4k` 固定一核一条。模式 `read`、`write` 支持 1 或 2 核、核数至 8192 块、每批 1 至 128 条。直接运行二进制前自行确认设备空闲。`make check` 把结果写到当前容器的 `results/run.*`，包括逐例日志、依赖列表和源码及二进制摘要。

### 选择 EID

同一台机器上两端的列表顺序也会不同。本机对照程序通过 RankGraph 选中了设备端口名以 `d1e5` 结尾、die 1、`eidIndex=2` 的地址。独立程序按这些属性在各自的枚举结果中选取。该预设只在这对卡上验证过，找不到时会报错。换机器、卡对或拓扑后，应先执行 `list`，核对可互通的设备端 EID，再按 rank 设置环境变量。

```bash
EID0='<rank0 的 IPv6 格式 EID>' EID1='<rank1 的 IPv6 格式 EID>' \
    bash container.sh ./udma_demo read4k 0 1
```

**双端导入成功仍需检验数据面。** 在本机上，`d0e3`、索引 0 的一对 EID 能完成 CTP 查询、内存和 Jetty 导入，但首次 4 KiB READ 收到 `0x02020006`。按该平台 CQE 定义，status 2、substatus 2 表示本端访问错误。改用对照程序选出的 EID 后，原有 WQE 和 token 处理通过。这个对照只能说明该卡对上选择 EID 会影响结果，未定位旧端口的底层限制。

## 建链和数据路径

1. `host/device.h` 在各自线程执行 `aclrtSetDevice`，用 `aclrtGetPhyDevIdByLogicDevId` 转为物理 ID。调用 `rtOpenNetService` 并传入 `--hdcType=18`，再执行异步 HDC 已开启的 `RaInit`。省略前一步时实测 `RaInit` 返回 128000，日志中设备进程 PID 查询失败。容器缺少 HDC 所需的 UB 设备或 UMMU 设备时，失败更早，`aclrtSetDevice` 返回 507033。
2. `host/endpoint.h` 用 EID 及对应索引执行 `RaCtxInit`。每端分配源区和目标区，在各自分配内按 4 KiB 对齐、向上取整并预留尾部哨兵。每区用 `RaCtxTokenIdAlloc` 和 `RaCtxLmemRegister` 注册读写权限。保留注册 key，非空时用 `RaCtxRmemImport` 导入。Jetty 的 token、内存注册 token 和 HBM 进程 token 分别处理。直接从 `rtUbDevQueryInfo(QUERY_PROCESS_TOKEN)` 获得的原始 tokenId 仅右移 8 位一次，用作 WQE 的 20 位 TID，tokenValue 使用对应的进程值。
3. 两端按核创建 `JFC_MODE_USER_CTL_NORMAL` 和 `JETTY_MODE_USER_CTL_NORMAL`，使用 `CONN_RM`、共享 JFR。检查 SQ、CQ、SQ DB、CQ 软件 DB 的地址与对齐及返回的 64 B WQEBB/CQE 大小。该接口未单独返回新的容量字段。用 128 个 WR × 4 推算 SQ 为 512 个 WQEBB，CQ 请求 64 个 CQE，以跨圈读写验证这组参数。
4. 同进程的 `EndpointDesc` 保存 EID、内存范围、key 和访问凭据、Jetty key 和长度、Jetty token、PSN、TP handle。双方分别以本端、对端的顺序做 `RaGetTpInfoListAsync`，轮询 `RaGetAsyncReqResult`，超时为 10 秒。交换结果后各自 `RaCtxQpImport`。使用显式导入、目标 Jetty、明文 token 策略、CTP、tag 0。发送 PSN 来自本端，接收 PSN 来自对端。保存各自返回的 TPN。
5. `host/transfer.h` 向 rank0 下发 `common/udma.h` 定义的每核 192 B 上下文，远端 EID 的 16 字节整体逆序。`kernel/udma.cpp` 按 64 B 单 SGE 写 SQ，READ 操作码为 6，WRITE 为 3。每批中间项 ODR 5，末项 ODR 6 并设置 fence 和 CQE 位。逐条清理 SQ 缓存行，再用 `st_dev` 发布 SQ head。轮询时使 CQE 缓存行失效，核对 owner、status 和 substatus，再更新 CQ DB。SQ、CQ 各按自己的深度翻转 owner。每批等待一次，最多轮询 100 万次。AIV 不通过数据缓存访问载荷。
6. 两端同步后分别从各自设备回读完整源区、目标区，逐字节检查块号高低位、内容、间隙和尾部哨兵。Host 还核对每核发出条数、完成数和最后一个 CQE 的 owner。正常退出时双方先解除对端导入，汇合后销毁 Jetty 和 JFC，再注销内存、释放 token、释放 HBM、关闭 RA 和网络服务并解除本进程的设备引用。普通失败会唤醒对端。异步查询或 DMA 完成情况无法确认时进程以 2 退出，避免提前手工释放在途资源。

## 验收记录

下表为上述容器内从干净构建开始的 12 项实测。离散布局沿用原 Demo，块长 656 B，源间距 2048 B，目标间距 1024 B。源间隙填 0x5A，目标间隙填 0xA5。所有读写均从目标卡做 D2H 回读，另校验源卡和两端未参与传输的区域。

| 阶段 | 用例 | 实测结果 |
| --- | --- | --- |
| P0 | 两端列 EID | 通过，每端 20 项 |
| P1 | 单 Jetty 双向 link-only | 通过，两端内存 key 均为 48 B，Jetty key 为 32 B |
| P2 / P3 | 单核 4 KiB READ、WRITE | 各通过 1 条，分别回读 rank0、rank1 |
| P4 | 单核 READ，513 块，批量 128 | 通过，5 个 CQE，尾批 1 条 |
| P4 | 单核 READ，8192 块，批量 128 | 通过，64 个 CQE，SQ 16 圈，CQ 1 圈 |
| P4 | 单核 READ，8192 块，批量 32 | 通过，256 个 CQE，SQ 16 圈，CQ 4 圈 |
| P4 | 单核 WRITE，8192 块，批量 31 | 通过，265 个 CQE，批内跨 SQ 边界，CQ 4 圈 |
| P5 | 双核 READ、WRITE，各 513 块，批量 128 | 均通过，分配 257 / 256 块，完成 3 / 2 批，336528 B |
| P5 | 双核 READ、WRITE，各 8192 块，批量 128 | 均通过，各核完成 32 批，合计 5373952 B |

同容器内另行编译对照 Demo，双核 READ 的 513 和 8192 块均通过，分别为 3 / 2 批和 32 / 32 批，与独立实现一致。对照程序的 SQ、CQ 深度均为 32768。本示例刻意缩小队列验证回绕，批间等待完成，未测试吞吐、延迟或多批并行。未测其他卡对、其他 CANN 版本或多机。

另做两项排错验证。给 rank0 指定不存在的 EID 时，rank1 能收到中止通知，进程以 1 返回。通过 `container.sh` 另起容器复测期间曾出现一次 `aclInit` 返回 500000，当时前一个测试容器尚未关闭。关闭前一个容器后，在两个新容器中分别通过 4 KiB READ 和显式指定 EID 的双核 8192 块 READ。没有确认这次初始化失败的唯一原因。

### 动态依赖

`validate.sh` 同时使用 `readelf -d`、`ldd` 和一次双核 WRITE 的 `LD_DEBUG=libs` 加载记录。本次直接依赖中的 CANN 库为 `libra.so`、`libascendcl.so`、`libruntime.so`。三种检查均未发现 `libhccl`、`libhcomm` 或 SHMEM 运行库。`libra_hdc.so`、`libra_peer.so` 和 `libascend_hal.so` 出现在间接依赖中。后者依赖 `liburma.so.0` 与 `liburma_common.so.0`，运行时也加载了 UDMA 插件。应用本身没有调用 CPU 侧 liburma API。

### 参考实现

[MFlashKV 建链](https://github.com/MiniMax-AI/MFlashKV/blob/main/src/ascend/link.cc) 与 [MFlashKV 队列提交](https://github.com/MiniMax-AI/MFlashKV/blob/main/src/ascend/queue_udma.cpp) 提供了 HCCP 与 AIV 的接口参考。双 NPU 路径还核对了本地 hcomm 的 `hccp_hdc_manager.cc`、`orion_adapter_tsd.cc`、`dev_ub_connection.cc`、`aiv_urma_transport.cc`、`hcomm_adapter_rts.cc`，以及 shmem 的 `shmem_device_udma.hpp` 和 CANN 9.2.1 的 `hcomm_aiv_urma.h`。
