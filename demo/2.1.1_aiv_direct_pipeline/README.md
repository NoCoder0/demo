# 双卡 AIV 直驱 URMA 分批 READ

本示例对应 DynamicIO 2.1.1 中的批量提交路径。单进程管理两张 Ascend 950DT，两端建立 UB_CTP 通道，只有 rank0 下发 AIV Kernel。rank1 的数据源使用 `aclrtMalloc` 分配的设备内存。

## 构建和运行

实测环境为 Linux aarch64、CANN 9.2.1、Ascend 950DT。需要 CANN 内的 `ccec`、`ld.lld`、Ascend C HCOMM 批处理接口，以及系统的 g++ 和 make。批处理接口在该版 SDK 中标为保留接口，其他版本需要重新核对。

```bash
source /usr/local/Ascend/cann/set_env.sh
cd demo/2.1.1_aiv_direct_pipeline
npu-smi info
make -j2
make link-only DEVICES="0 1"
make run DEVICES="0 1" CORES=1 BLOCKS=1
make run DEVICES="0 1" CORES=2 BLOCKS=513
make run DEVICES="0 1"
```

先选择两张空闲且支持相互通信的卡。`DEVICES` 是两个不同的逻辑 ID，按 rank0、rank1 排列。程序不会自动检测其他作业。`CORES` 支持 1 或 2，`BLOCKS` 在核数到 8192 之间。默认 `DEVICES="0 1" CORES=2 BLOCKS=8192`。`make link-only` 只构建和运行 Host，检查双端通道与远端内存。`make clean` 清理构建产物。

也可以直接运行构建产物，例如 `./dynamicio_demo ./dynamicio_aiv_direct.o 0 1 2 8192`，或 `./dynamicio_demo --link-only 0 1 2`。

## 双端建链

[Host 入口](host/main.cpp) 使用 `HcclCommInitAll` 创建两个本地通信域句柄。每端各自注册 `dio_src`、`dio_dst`、`dio_table`、`dio_ch`。其中 rank1 的 `dio_src` 提供源数据，rank0 的 `dio_dst` 接收结果。保留两端相同的注册布局，供资源交换。

1. `FindCtpLinks` 遍历网络层，按 link 和两端 Endpoint 的协议筛选设备侧 UB_CTP。`SelectPair` 找到反向匹配的两个端点。本次环境每层都同时返回了 UB_CTP 和 UB_MEM。
2. 每卡一个 Host 线程，各自绑定设备并调用一次 `HcclChannelAcquire`。首次申请需要双方同时推进握手。每个 rank 只传自己注册的句柄，每个核分配一条逻辑通道。
3. `RemoteSource` 在各个通道上按标签查找远端 `dio_src`，校验类型、范围和地址一致性。rank0 使用对端基址构造源地址表，把自己的最终设备通道句柄复制给 Kernel。
4. 保留两端缓冲区至 Kernel 同步并校验完成。先清理通信域，再释放用户内存。

## Kernel 与数据校验

[Kernel 实现](kernel/aiv_direct_pipeline.h) 以 `dav-c310-vec` 为目标。每个核处理一段连续的块号，源块间隔 2048 B，目标块间隔 1024 B，每块只读 656 B。

- `MakeBatchHandle` 显式传入源区中的地址，以选择对应的远端注册内存。使用默认地址可能选中 `HcclBuffer`。
- `FillWqeBatch` 标量查表，逐条调用 `ReadNbi`。单 SGE READ 占 64 B，每批最多 128 条，交替使用两个 8 KiB 的 UB 缓冲区。末条设置 fence 和 CQE。
- `BatchCommit` 提交一批请求。`Drain(handle)` 复用已提交批次的 UB 缓冲读取 CQE。在队列空间不足以容纳后续批次时提前等待，否则每核仅在结束时等待一次。
- Host 检查每核的返回值与已提交批数，对照原始输入逐块检查有效载荷，并确认每行剩余的 368 B 保持为零。测试模式包含高位块号，可以区分块 0 和块 256。

### 实测结果

| 测试 | 核数 | 每核提交批数 | 有效数据量 |
|---|---:|---|---:|
| 单条 READ | 1 | 1 | 656 B |
| 两核不等长及尾批 | 2 | 3、2 | 336,528 B |
| 默认规模 | 2 | 32、32 | 5,373,952 B |

默认配置成功输出的最后几行如下。

```text
[PASS] UB_CTP links verified, 2 channels per rank, remote dio_src found
[INFO] launch AIV kernel ./dynamicio_aiv_direct.o
[INFO] core0 status=0 batches=32 sqDepth=32768 cqDepth=32768
[INFO] core1 status=0 batches=32 sqDepth=32768 cqDepth=32768
[PASS] 8192 blocks verified, padding intact, effective payload 5373952 B
```

`status` 的负值表示 Kernel 本地检查失败。`-1` 为输入参数，`-2` 为批次句柄，`-3` 为队列容量，`-4` 为 READ 构造，`-5` 为批次提交。`Drain` 的错误码原样返回。设备异常也可能直接导致 Host 同步失败。

本次验证覆盖双端建链、批量 READ 和输出正确性。当前没有显式 SIMT 并行组装逻辑，没有实现文章 2.1.2 的在途窗口策略，也没有测量三阶段重叠、时延或带宽。
