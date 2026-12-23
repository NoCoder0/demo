# DynamicIO 2.1.1「三阶段流水」AIV 直驱 URMA 复现 Demo

复现原文 **2.1.1 三阶段流水**：AIV 用 SIMT 线程并行构造一批 WQE（V），MTE3 把整批 WQE
搬进发送队列 SQ（M），Scalar 为整批敲一次 doorbell（S）。不同批次在三套物理独立的硬件上
重叠执行（V2 / M1 / S0），端到端节拍由最慢一级决定，而不是三级之和。

单机双卡，rank0 发起 READ，rank1 提供「远端 DDR」数据源。

---

## 目录

```
2.1.1_aiv_direct_pipeline/
├── kernel/
│   ├── aiv_direct_pipeline.h     ← 核心：三阶段流水实现
│   └── aiv_direct_pipeline.cpp   ← 编译单元
├── host/
│   └── main.cpp                  ← 建链 + 下发 + 校验
├── Makefile
└── README.md                     ← 本文件
```

## 快速开始

```bash
source /path/to/Ascend/cann/set_env.sh
cd demo/2.1.1_aiv_direct_pipeline

# hcomm 仓库（提供 HcommChannelGetStatus 等公开头文件）
make HCOMM_REPO=/path/to/dynamicio-demo/hcomm

make run
```

预期输出：

```
[INFO] comm domain created (2 ranks)
[INFO] rank1 source: 8192 blocks x 656 B, stride 2048 (16777216 B total)
[INFO] rank0->rank1 : N link(s) on layer 0
[INFO] 2 channel(s) READY
[INFO] launch AIV kernel: ./dynamicio_aiv_direct.o
[PASS] 8192 blocks verified, effective payload 5371648 B (5.123 MB)
```

---

## 三阶段在代码里对应哪里

| 阶段 | 原文描述 | 代码位置 | 硬件 |
|---|---|---|---|
| **V** Vector | SIMT 线程并行算地址，在 UB 拼一批 WQE | `LoadAddrTable` + `FillWqeBatch` | 向量 ALU |
| **M** MTE3 | 整批 WQE 从 UB 搬到 SQ | `hcomm_.BatchCommit(handle)` | DMA 引擎 |
| **S** Scalar | 整批敲一次 doorbell | 同上（Commit 内部完成） | 标量/总线 |

`BatchCommit` 同时涵盖 M 和 S：devkit 把它封装成一个提交组，内部是
「MTE3 搬 WQE 到 SQ」+「一次门铃」。真正让它成为流水的，是 **UB 双缓冲 ping-pong**：

```
slot=0:  [V: 填 buf0] → [M/S: 提交 buf0]
slot=1:                  [V: 填 buf1] → [M/S: 提交 buf1]
slot=0:                                   [V: 填 buf0] ...
```

第 n 批做 V 的时候，第 n-1 批的 M/S 还在硬件里跑。`wqeBuf0_` / `wqeBuf1_` 两个独立
`TBuf` 就是这个 ping-pong。用两块独立 TBuf 而不是一块大 TBuf 切分，是为了避开
`TBuf::GetWithOffset` 在"恰好用满"时触发的越界判定。

### 为什么循环里不做逐批 Drain

这是本 demo 最关键的一处设计。逐批 `Drain` 会等上一批彻底完成才构造下一批 ——
等于把流水关了，正是原文表格里 **213.450 µs** 那一行（未开启流水）。

只在最后统一 `Drain` 一次，才是 **177.791 µs** 那一行（开启三阶段流水、未限制窗口）。

> 想复现「不开流水」的对照，把 `AivDirectPipeline::Run()` 里 `used_[slot]` 分支中的
> `Drain` 挪到 `BatchCommit` 之后即可。

### 为什么批内只有最后一条产生 CQE

```cpp
MID_READ_CFG  = {.odr=5, .fence=0, .se=0, .cqe=0, .inlineEn=0};  // 中间请求
LAST_READ_CFG = {.odr=6, .fence=1, .se=0, .cqe=1, .inlineEn=0};  // 整批最后一条
```

这与 hcomm 仓库 `aiv_urma_comm_base.h` 里的 `DATA_CFG` / `LAST_DATA_CFG` 完全对称。
这是 2.1.2「按组记账」的硬件基础：128 条 READ 只回 1 个 CQE，记账退化成一次事件，
而不是每块都做跨 lane 原子计数。

中间请求 `fence=0` 是必须的：若每条都 `fence=1`（等此前全部完成），整批会退化成串行。

---

## ⚠️ 验证清单（我无法在本机验证的部分）

本机没有 CANN 工具链，也没有 C++ 编译器，以下假设**未经编译验证**。
按风险从高到低排列，环境上跑不通时优先查这几条：

### 1. kernel 头文件路径（最高风险）

```cpp
#include "adv_api/hcomm/hcomm.h"
```

hcomm 仓库的 `test/hccl_vm` 仿真桩显示真机头是
`asc/include/adv_api/hcomm/hcomm_common.h` 与
`asc/impl/adv_api/detail/hcomm/common/hcomm_inner_def.h`（拆成两个）。
不同 CANN 版本可能：
- 路径不同（比如 `asc/adv_api/hcomm/hcomm.h`）
- 拆成两个头，需要分别 include

**排查**：`find $ASCEND_HOME_PATH -name "hcomm*.h"`，按实际路径改这一行。

### 2. ascendc 编译参数

Makefile 里 `AICORE_ARCH ?= dav-c220-vec` 是按 Ascend 950 系列猜的。
**排查**：`ls $ASCEND_HOME_PATH/compiler/bin/` 看实际二进制名（可能是 `ascendc`、`ccec`、`bisheng`），
并按 CANN 文档确认 arch 字符串。

### 3. ChannelHandle 能否直接传给 AIV kernel（关键语义假设）

本 demo 把 host `HcclChannelAcquire` 得到的 `ChannelHandle` 写成 GM 数组传进 kernel。
依据是 `test/hccl_vm` 里 `AivUrmaChannelInfo.channelHandle[rank]` 正是这么流转的。

但是 `channel_process.cc` 里存在 `ChannelD2HMap` / `mappedHandle` 的映射，说明**host 句柄与
device 句柄可能不是同一个值**。若 kernel 里 `ReadNbi` 返回失败或 channel 查找失败：
- 先查 hcomm 是否提供 device 侧句柄查询接口
- 或改走 `HcclEngineCtx` 中转（hcomm 的 AIV 算法正是用 EngineCtx 存 kernel 侧上下文）

### 4. 单进程双卡 + HcclCommInitAll 的兼容性

`HcclCommInitAll` 是单进程多卡接口。若你的环境要求 MPI 一进程一卡（如仓库 examples
01/02/03 的做法），需要按 MPI 版本改造，但那会改变 AIV 直驱的前提（发起端必须是 NPU）。

### 5. 地址表的「远端地址」语义

demo 从 `HcclChannelGetRemoteMems` 拿 rank1 的 `dio_src` 地址直接当 URMA 远端地址用。
若 AIV 直驱要求远端地址必须是 UBA 转换后的 EID 形式，这里需要补一次转换。

### 6. TBuf 容量

`kStageDepth=2` × `kBatchBlocks=128` × `kWqeBytes=64` = 16 KiB。
UB 通常 192 KB 以上，够用。若你的 AIV UB 更小，调小 `kBatchBlocks`。

### 7. AIV kernel 元信息宏

`EXPORT_AIV_META_INFO` 来自 hcomm 文档 `op_dispatch.md`。本 demo 用 `#if defined(...)`
判断是否可用，不可用时退回手写的 `.ascend.meta` section。两者都编不过时，
**直接删掉该段即可** —— runtime 是看了 `aclrtLaunchKernelWithHostArgs` 的
`ACL_RT_LAUNCH_KERNEL_ATTR_ENGINE_TYPE = ACL_RT_ENGINE_TYPE_AIV` 才走 AIV 引擎的。

### 8. 两端 memTag 必须一一对应

AIV 直驱要求「本端与远端参与交换的内存数量必须一致」，且交换按 **memTag** 配对。
本 demo 两端各注册 4 段，tag 完全相同：

| tag | 内容 |
|---|---|
| `dio_src` | 离散源块 |
| `dio_dst` | 输出缓冲 |
| `dio_table` | 源地址表 |
| `dio_ch` | channel 句柄数组 |

rank1 的那三份是占位（它不发起 READ），只是为了凑齐数量、满足交换约束。

---

## 参数速查

| 常量 | 值 | 含义 |
|---|---|---|
| `kBlockNum` | 8192 | 总块数（原文实验规模） |
| `kBlockBytes` | 656 | 每块字节数 |
| `kSrcRowStride` | 2048 | 源端块间距（制造离散源地址） |
| `kDstRowStride` | 1024 | 目标端块间距（制造离散目标地址） |
| `kBatchBlocks` | 128 | 单个 batch 缓冲最多容纳的 WQE 数 |
| `kWqeBytes` | 64 | 一条 WQE 的字节数（WQEBB） |
| `kStageDepth` | 2 | UB 缓冲块数（ping-pong 深度） |
| `kAivBlocks` | 2 | 使用的 AIV 核数 |

其中 `kBatchBlocks` 把 8192 块切成每核 4096 块 / 128 块一批 = 32 批，两核共 64 批。
默认 128 块/批，可通过 host 的 `cfg::kBatchBlocks` 调整（上限 128，受 UB 缓冲容量约束）。

## 与原文数据的对应

| 原文配置 | 平均时延 | 有效带宽 | 本 demo 复现方式 |
|---|---|---|---|
| 未开启流水、未限窗口 | 213.450 µs | 25.262 GB/s | 在 `BatchCommit` 后加 `Drain` |
| 开启三阶段流水、未限窗口 | 177.791 µs | 30.216 GB/s | **默认行为** |
| 开启流水、W=2048 | 138.938 µs | 38.732 GB/s | 需另加在途窗口（本 demo 未实现） |

本 demo 只做 2.1.1 的流水部分，不实现 2.1.2 的在途窗口控制。
