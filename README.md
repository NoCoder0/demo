# AIV Demo

昇腾 AIV（AI Vector Core）通信与计算相关的可复现示例。

## 目录

| 路径 | 内容 |
|---|---|
| `demo/2.1.1_aiv_direct_pipeline/` | DynamicIO 2.1.1「三阶段流水」AIV 直驱 URMA 复现 |

## demo/2.1.1_aiv_direct_pipeline

复现 DynamicIO 文章 2.1.1 节的三阶段流水：AIV 用 SIMT 线程并行构造一批 WQE（V），
MTE3 把整批 WQE 搬进发送队列 SQ（M），Scalar 为整批敲一次 doorbell（S）。
三个阶段跑在三套物理独立的硬件上，不同批次可以重叠（V2 / M1 / S0）。

单机双卡：rank0 发起 URMA READ，rank1 提供「远端 DDR」数据源。
规模对齐原文实验：8192 块 × 656 B。

完整说明、构建方式、以及**需要按实际环境校正的假设清单**见
[`demo/2.1.1_aiv_direct_pipeline/README.md`](demo/2.1.1_aiv_direct_pipeline/README.md)。

### 快速构建

```bash
source /path/to/Ascend/cann/set_env.sh
cd demo/2.1.1_aiv_direct_pipeline
make HCOMM_REPO=/path/to/hcomm   # hcomm 仓库，提供部分公开头文件
make run
```

### 依赖

- CANN toolkit（含 `ascendc` 编译器与 AIV 运行时）
- `hcomm` 仓库（https://gitcode.com/cann/hcomm）—— 提供 `HcommChannelGetStatus` 等公开头文件
- 双卡 Ascend 950 系列环境

## 注意

本仓库中的代码未经编译验证（开发环境无 CANN 工具链）。
每个 demo 的 README 都列出了需要按实际 CANN 版本校正的位置。
