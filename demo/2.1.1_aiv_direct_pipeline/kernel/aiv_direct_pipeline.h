/**
 * DynamicIO 2.1.1「三阶段流水」AIV 直驱 URMA 复现 Demo — 设备侧 Kernel
 *
 * 对应原文：DynamicIO: 面向UB A+K异构协同的高性能离散数据通信库 — 2.1.1 三阶段流水
 *
 *   V(Vector)：AIV 用 SIMT 线程并行算地址，在核内 UB 中拼好一批 WQE
 *   M(MTE3)  ：把这一批 WQE 从 UB 搬到发送队列 SQ
 *   S(Scalar)：整批只敲一次 doorbell
 *
 * 三阶段用三套物理独立的硬件，因此：
 *   同一批内部  V → M → S 强依赖，一步不能跳
 *   不同批次之间 完全没有依赖，可以重叠（V2 / M1 / S0）
 *
 * 本实现让这个重叠真实发生：循环里不做逐批 Drain。逐批 Drain 等于"不开流水"，
 * 正是原文表格里 213.450 µs 那一行（未开启流水）。只在最后统一 Drain 一次，
 * 才是 177.791 µs 那一行（开启三阶段流水、未限制软件在途窗口）。
 *
 * 与 hcomm test/hccl_vm/aiv_kernel 的仿真语义一致：
 *   ReadNbi(batch, ...)  只往 batch 工作区攒 WQE，不提交
 *   BatchCommit(batch)   一次提交整批（含门铃）
 *   Drain(channel)       等待该 channel 上此前所有提交组的完成边界
 */

#ifndef DYNAMICIO_AIV_DIRECT_KERNEL_H
#define DYNAMICIO_AIV_DIRECT_KERNEL_H

#include "kernel_operator.h"

// Hcomm kernel 侧公开接口（devkit 9.2+）。提供：
//   AscendC::Hcomm<COMM_PROTOCOL_UBC_CTP>
//   AscendC::BatchHandle / AscendC::ChannelHandle / AscendC::UrmaWqeEntry
//   MakeBatchHandle / ReadNbi / BatchCommit / Drain
// 若你的 CANN 版本头文件路径不同，只改下面这一行。
#include "adv_api/hcomm/hcomm.h"

namespace DynamicIo {
namespace Direct {

// ---------------------------------------------------------------------------
// 与原文 2.1.1 / 2.1.2 实验配置对齐的常量
// ---------------------------------------------------------------------------
constexpr uint32_t kBlockBytes    = 656U;                     // 每个离散 KV 小块 656 B
constexpr uint32_t kBatchBlocks   = 128U;                     // 单个 batch 缓冲最多容纳的 WQE 数
constexpr uint32_t kWqeBytes      = 64U;                      // 一条 WQE = 64 B (WQEBB)
constexpr uint32_t kStageDepth    = 2U;                       // UB 中 WQE 缓冲块数（ping-pong）
constexpr uint32_t kBatchBufBytes = kBatchBlocks * kWqeBytes;  // 8 KiB / 块

// ---------------------------------------------------------------------------
// WQE 配置：批内中间请求不产生 CQE，整批最后一条才产生
//
// 这是"按组记账"的硬件基础（原文 2.1.2）：512 条 READ 只回 1 个 CQE，
// 记账退化成一次事件，而不是每条请求都做跨 lane 原子计数。
//
// 与 hcomm 的 DATA_CFG / LAST_DATA_CFG 完全对称：
//   odr bit[1:0] 执行序（00 无序 / 01 松弛 / 10 强序），bit[2] 完成序
//   fence=1 表示本条 WQE 等待此前所有 WQE 完成
//
// 中间请求用 fence=0：否则每条都等前面完成，整批会退化成串行。
// 用 inline constexpr（而非 static constexpr）：这两个值要作为模板实参
// (auto const& config) 传给 ReadNbi，inline 保证外部链接性，避免部分编译器报
// "template argument has internal linkage"。
// ---------------------------------------------------------------------------
inline constexpr AscendC::UrmaWqeEntry MID_READ_CFG  = {.odr = 5, .fence = 0, .se = 0, .cqe = 0, .inlineEn = 0};
inline constexpr AscendC::UrmaWqeEntry LAST_READ_CFG = {.odr = 6, .fence = 1, .se = 0, .cqe = 1, .inlineEn = 0};

// ---------------------------------------------------------------------------
// 单核流水实现
//
// 本核负责 [start, end) 范围内的块，核内再按 batchBlocks 切批。
// UB 用两块 WQE 缓冲 ping-pong：第 n 批 V 阶段写 buf[n%2]，
// 上一批的 M/S 用的是另一块，因此 V 与 M/S 在物理上可以并行。
// ---------------------------------------------------------------------------
class AivDirectPipeline {
public:
    __aicore__ inline void Init(TPipe* pipe, uint64_t srcTableGm, uint64_t dstBase,
                                uint64_t start, uint64_t end,
                                uint32_t rowStride, uint32_t batchBlocks,
                                uint64_t channelHandle)
    {
        srcTableGm_  = srcTableGm;
        dstBase_     = dstBase;
        start_       = start;
        end_         = end;
        rowStride_   = (rowStride == 0U) ? kBlockBytes : rowStride;
        batchBlocks_ = (batchBlocks == 0U || batchBlocks > kBatchBlocks) ? kBatchBlocks : batchBlocks;
        channel_     = static_cast<ChannelHandle>(channelHandle);

        pipe->InitBuffer(wqeBuf0_, kBatchBufBytes);
        pipe->InitBuffer(wqeBuf1_, kBatchBufBytes);
    }

    __aicore__ inline void Run()
    {
        uint64_t cursor = start_;
        uint32_t slot = 0;

        // ---- 主流水循环：只做 V 与 M/S，不做逐批 Drain ----
        while (cursor < end_) {
            const uint64_t thisEnd = Min(cursor + static_cast<uint64_t>(batchBlocks_), end_);
            const uint32_t thisCount = static_cast<uint32_t>(thisEnd - cursor);

            // ===== 阶段 V：并行算地址，在 UB 中拼好这一批 WQE =====
            // 本批独占一块 UB 工作区（ping-pong：偶数批用 buf0，奇数批用 buf1）
            LocalTensor<uint8_t> wqeBuf = (slot == 0U)
                ? wqeBuf0_.Get<uint8_t>()
                : wqeBuf1_.Get<uint8_t>();

            // ===== 阶段 M 的载体 + 阶段 S：整批一次提交、整批一次门铃 =====
            // MakeBatchHandle 绑定(通道, UB 工作区)；ReadNbi 往工作区填 WQE；
            // BatchCommit 把整批作为一个提交组下发（MTE3 搬 WQE 到 SQ + 一次 doorbell）。
            BatchHandle handle = hcomm_.MakeBatchHandle(channel_, wqeBuf, kBatchBufBytes);
            FillWqeBatch(handle, cursor, thisCount);
            (void)hcomm_.BatchCommit(handle);

            // 缓冲 ping-pong：下一批用另一块，使它的 V 阶段与上一批的 M/S 重叠
            slot = (slot + 1U) % kStageDepth;
            cursor = thisEnd;
        }

        // ---- 收尾：等整条链路上的提交组全部完成，输出才可交给后续算子 ----
        (void)hcomm_.Drain(channel_);
    }

private:
    // ---- 阶段 V 的主干：逐块算地址并下发 READ，等价于在 UB 工作区里逐条填 WQE ----
    //
    // 源地址直接从 HBM 常驻地址表读取（GlobalTensor::GetValue 走标量通道）。
    // 这样不占 UB、不需要每批搬一次表，也避免 UB 被下一批覆盖导致读到脏地址。
    // 真实实现里可以把整批地址先 DataCopy 到 UB，再用 SIMT 并行取——本 demo 用
    // 标量直读换来更小的出错面，三阶段流水的结构完全不受影响。
    __aicore__ inline void FillWqeBatch(BatchHandle& handle, uint64_t cursor, uint32_t count)
    {
        GlobalTensor<uint64_t> tableGt;
        // 第二个参数是元素数（不是字节数），且必须覆盖到 cursor + count
        tableGt.SetGlobalBuffer((__gm__ uint64_t*)srcTableGm_, cursor + count);

        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t blockIdx = cursor + static_cast<uint64_t>(i);
            const uint64_t srcAddr  = tableGt.GetValue(cursor + i);      // 远端 DDR 源地址（查表）
            const uint64_t dstAddr  = dstBase_ + blockIdx * rowStride_;  // 本地 HBM 最终目标位置

            if (i + 1U == count) {
                // 整批最后一条：强序 + 等此前全部完成 + 产生 CQE。
                // 这个 CQE 出现，就代表整批 READ 全部完成。
                (void)hcomm_.ReadNbi<LAST_READ_CFG>(handle, (GM_ADDR)dstAddr, (GM_ADDR)srcAddr, kBlockBytes);
            } else {
                // 中间请求：允许乱序、不产生 CQE，把 CQ 压力降到最低
                (void)hcomm_.ReadNbi<MID_READ_CFG>(handle, (GM_ADDR)dstAddr, (GM_ADDR)srcAddr, kBlockBytes);
            }
        }
    }

    __aicore__ static inline uint64_t Min(uint64_t a, uint64_t b) { return (a < b) ? a : b; }

    AscendC::Hcomm<AscendC::COMM_PROTOCOL_UBC_CTP> hcomm_;
    TBuf<> wqeBuf0_;
    TBuf<> wqeBuf1_;
    using BatchHandle   = AscendC::BatchHandle<AscendC::ChannelHandle>;
    using ChannelHandle = AscendC::ChannelHandle;

    uint64_t srcTableGm_ {0};
    uint64_t dstBase_ {0};
    uint64_t start_ {0};
    uint64_t end_ {0};
    uint32_t rowStride_ {kBlockBytes};
    uint32_t batchBlocks_ {kBatchBlocks};
    ChannelHandle channel_ {0};
};

} // namespace Direct
} // namespace DynamicIo

// ---------------------------------------------------------------------------
// Kernel 入口
//
// 参数全部为 GM 地址或标量，按值由 aclrtLaunchKernelWithHostArgs 下发。
// channelHandles 是 GM 中的 uint64_t 数组，每核一个元素：核 i 用 channelHandles[i]。
// 多个核各用独立 channel，避免同一条 Jetty 上的跨核竞争。
// ---------------------------------------------------------------------------
extern "C" __global__ __aicore__ void dynamicio_aiv_direct(
    GM_ADDR srcAddrTable,
    GM_ADDR dstBase,
    uint64_t blockNum,
    uint32_t rowStride,
    uint32_t batchBlocks,
    uint32_t numBlocks,
    GM_ADDR channelHandles)
{
    const uint32_t blockIdx  = static_cast<uint32_t>(GetBlockIdx());
    const uint32_t totalCores = (numBlocks == 0U) ? 1U : numBlocks;
    if (blockIdx >= totalCores) {
        return;
    }

    // 本核负责的块区间：[start, end)
    const uint64_t perCore = (blockNum + totalCores - 1U) / totalCores;
    const uint64_t start   = static_cast<uint64_t>(blockIdx) * perCore;
    const uint64_t end     = (start + perCore < blockNum) ? (start + perCore) : blockNum;
    if (start >= end) {
        return;
    }

    // 取本核的 channel 句柄
    GlobalTensor<uint64_t> chGt;
    chGt.SetGlobalBuffer((__gm__ uint64_t*)channelHandles, totalCores);
    const uint64_t channelHandle = chGt.GetValue(blockIdx);

    TPipe pipe;
    DynamicIo::Direct::AivDirectPipeline pipeline;
    pipeline.Init(&pipe,
                  reinterpret_cast<uint64_t>(srcAddrTable),
                  reinterpret_cast<uint64_t>(dstBase),
                  start, end, rowStride, batchBlocks, channelHandle);
    pipeline.Run();
}

// AIV kernel 元信息：声明本 .o 中的 dynamicio_aiv_direct 是 AIV 核函数。
//
// 优先用官方宏 EXPORT_AIV_META_INFO（hcomm 文档 op_dispatch.md 给出的写法）。
// 若该宏在当前 CANN 版本不可用，退回等价的 section 写法。
// 注意：这不影响 kernel 能否跑通，只影响 runtime 识别核函数类型；
//       若两者都编不过，直接删掉本段，靠 aclrtLaunchKernelWithHostArgs 的
//       ACL_RT_LAUNCH_KERNEL_ATTR_ENGINE_TYPE=AIV 属性同样能指定 AIV 引擎。
#if defined(EXPORT_AIV_META_INFO)
EXPORT_AIV_META_INFO(dynamicio_aiv_direct)
#else
static const struct FunLevelKType dynamicio_aiv_direct_kernel_type_section __attribute__(
    (used, section(".ascend.meta.dynamicio_aiv_direct"))) = {
    {F_TYPE_KTYPE, sizeof(unsigned int), K_TYPE_AIV}
};
#endif

#endif // DYNAMICIO_AIV_DIRECT_KERNEL_H
