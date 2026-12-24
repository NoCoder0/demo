# AIV Demo

[HCCP 与 HCOMM 双卡 READ 性能对比](demo/read_bench/README.md) 在同一对设备上测试单核和双核各读 8192 个 656 B 块的耗时和有效带宽，另用三组对照实验分析 WQE 组装和等待方式的影响。

[独立 HCCP 双卡 READ / WRITE](demo/aiv_hccp_urma/README.md) 在 vLLM 容器中用 `libra` 建立双端 CTP/RM 连接。rank0 的 AIV 直接构造 WQE、提交 Doorbell、检查 CQE，支持 4 KiB 单条和双核 8192 块的读写校验。运行前请核对设备映射和 EID。

[DynamicIO 2.1.1 双卡 AIV 直驱 URMA 示例](demo/2.1.1_aiv_direct_pipeline/README.md) 演示如何用 HCOMM 建立两条 UB_CTP 通道，在 rank0 的 AIV 核上分批读取 rank1 的离散设备内存。

已在 Linux aarch64、双 Ascend 950DT、CANN 9.2.1 环境验证建链和数据正确性。默认使用两个 AIV 核，每批 128 个 READ，共 8192 块 × 656 B。当前通过标量循环组装 WQE，尚未验证文章中的 SIMT 并行构造和三阶段硬件重叠。

## 快速开始

在共享机器上先确认两张卡空闲，将命令中的设备编号替换为实际可用的逻辑 ID。

```bash
source /usr/local/Ascend/cann/set_env.sh
npu-smi info
cd demo/2.1.1_aiv_direct_pipeline
make -j2
make link-only DEVICES="0 1"
make run DEVICES="0 1"
```

示例直接使用 CANN 安装目录中的头文件、编译器和动态库。参数、源码入口和实测输出见 [Demo 说明](demo/2.1.1_aiv_direct_pipeline/README.md)。
