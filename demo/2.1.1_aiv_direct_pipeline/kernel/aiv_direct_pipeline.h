/**
 * CANN 9.2.1 / Ascend 950：每个 AIV 核使用独立的 UB_CTP 通道。
 * 标量查表并组装单 SGE READ，交替使用两个 UB 缓冲，按批提交。
 */
#ifndef DYNAMICIO_AIV_DIRECT_KERNEL_H
#define DYNAMICIO_AIV_DIRECT_KERNEL_H

#include "kernel_operator.h"
#include "adv_api/hcomm/hcomm.h"

namespace DynamicIo {
namespace Direct {

constexpr uint32_t kBlockBytes = 656;
constexpr uint32_t kBatchBlocks = 128;
#ifdef AIV_BENCH_DRAIN_EACH
constexpr bool kDrainEach = true;
#else
constexpr bool kDrainEach = false;
#endif
constexpr uint32_t kBatchBufBytes = kBatchBlocks * 64; // 一个单 SGE READ 占 1 WQEBB
inline constexpr AscendC::UrmaWqeEntry MID_READ_CFG  = {.odr = 5, .fence = 0, .se = 0, .cqe = 0, .inlineEn = 0};
inline constexpr AscendC::UrmaWqeEntry LAST_READ_CFG = {.odr = 6, .fence = 1, .se = 0, .cqe = 1, .inlineEn = 0};

class AivDirectPipeline {
    using BatchHandle = AscendC::BatchHandle<AscendC::ChannelHandle>;

public:
    __aicore__ inline int32_t Run(AscendC::TPipe& pipe, GM_ADDR srcAddrTable, GM_ADDR dstBase,
                                  uint64_t start, uint64_t end, uint32_t stride, uint32_t batch,
                                  AscendC::ChannelHandle channel)
    {
        if (!channel || !batch || batch > kBatchBlocks || stride < kBlockBytes) return -1;
        table_.SetGlobalBuffer(reinterpret_cast<__gm__ uint64_t*>(srcAddrTable), end);
        pipe.InitBuffer(wqeBuf0_, kBatchBufBytes);
        pipe.InitBuffer(wqeBuf1_, kBatchBufBytes);
        // 用 dio_src 的真实地址选取该注册区的 token。默认的第 0 区可能是 HcclBuffer。
        GM_ADDR remote = reinterpret_cast<GM_ADDR>(table_.GetValue(start));
        uint32_t pendingSq = 0;
        uint32_t pendingCq = 0;
        while (start < end) {
            uint32_t count = (end - start < batch) ? static_cast<uint32_t>(end - start) : batch;
            auto buf = (batches % 2 == 0) ? wqeBuf0_.Get<uint8_t>() : wqeBuf1_.Get<uint8_t>();
            // MakeBatchHandle 从 ChannelEntity 读取最新的 SQ/CQ 游标。
            BatchHandle handle = hcomm_.MakeBatchHandle(channel, buf, kBatchBufBytes, remote);
            if (!handle.channelHandle) return -2;
            sqDepth = handle.sqContext.contextInfo.ubJfs.sqDepth;
            cqDepth = handle.cqContext.contextInfo.ubJfc.cqDepth;
            if (sqDepth <= kBatchBlocks || !cqDepth) return -3;
            if (FillWqeBatch(handle, start, count, dstBase, stride)) return -4;
            if (hcomm_.BatchCommit(handle)) return -5;
            ++batches;
            start += count;
            pendingSq += count;
            ++pendingCq;
            // 末条带 fence 和 CQE。给下一批留出空间，正常大队列只在末尾等待一次。
            if (kDrainEach || start == end || pendingSq + batch >= sqDepth || pendingCq + 1 >= cqDepth) {
                int32_t ret = hcomm_.Drain(handle); // 批次重载直接复用 WQE 缓冲读取 CQE
                if (ret) return ret;
                pendingSq = 0;
                pendingCq = 0;
            }
        }
        return 0;
    }

    uint32_t batches{0};
    uint32_t sqDepth{0};
    uint32_t cqDepth{0};

private:
    __aicore__ inline int32_t FillWqeBatch(BatchHandle& handle, uint64_t start, uint32_t count,
                                           GM_ADDR dstBase, uint32_t stride)
    {
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t idx = start + i;
            GM_ADDR src = reinterpret_cast<GM_ADDR>(table_.GetValue(idx));
            GM_ADDR dst = dstBase + idx * stride;
            int32_t ret = i + 1 == count
                ? hcomm_.ReadNbi<LAST_READ_CFG>(handle, dst, src, kBlockBytes)
                : hcomm_.ReadNbi<MID_READ_CFG>(handle, dst, src, kBlockBytes);
            if (ret) return ret;
        }
        return 0;
    }

    AscendC::Hcomm<AscendC::COMM_PROTOCOL_UB_CTP> hcomm_;
    AscendC::TBuf<> wqeBuf0_;
    AscendC::TBuf<> wqeBuf1_;
    AscendC::GlobalTensor<uint64_t> table_;
};

} // namespace Direct
} // namespace DynamicIo

extern "C" __global__ __aicore__ void dynamicio_aiv_direct(
    GM_ADDR srcAddrTable, GM_ADDR dstBase, uint64_t blockNum,
    uint32_t rowStride, uint32_t batchBlocks, uint32_t numBlocks,
    GM_ADDR channelHandles, GM_ADDR results)
{
    const uint32_t core = AscendC::GetBlockIdx();
    if (core >= numBlocks) return;
    const uint64_t perCore = (blockNum + numBlocks - 1) / numBlocks;
    const uint64_t start = core * perCore;
    const uint64_t end = start + perCore < blockNum ? start + perCore : blockNum;
    if (start >= end) return;

    AscendC::GlobalTensor<uint64_t> channels;
    channels.SetGlobalBuffer(reinterpret_cast<__gm__ uint64_t*>(channelHandles), numBlocks);
    AscendC::TPipe pipe;
    DynamicIo::Direct::AivDirectPipeline pipeline;
    int32_t ret = pipeline.Run(pipe, srcAddrTable, dstBase, start, end,
                               rowStride, batchBlocks, channels.GetValue(core));

    AscendC::GlobalTensor<uint32_t> report;
    report.SetGlobalBuffer(reinterpret_cast<__gm__ uint32_t*>(results) + core * 16, 16);
    report.SetValue(1, pipeline.batches);
    report.SetValue(2, pipeline.sqDepth);
    report.SetValue(3, pipeline.cqDepth);
    report.SetValue(0, static_cast<uint32_t>(ret));
    AscendC::DataCacheCleanAndInvalid<uint32_t, AscendC::CacheLine::SINGLE_CACHE_LINE,
                                      AscendC::DcciDst::CACHELINE_OUT>(report);
}

#if defined(EXPORT_AIV_META_INFO)
EXPORT_AIV_META_INFO(dynamicio_aiv_direct)
#else
static const struct FunLevelKType dynamicio_aiv_direct_kernel_type_section __attribute__(
    (used, section(".ascend.meta.dynamicio_aiv_direct"))) = {
    {F_TYPE_KTYPE, sizeof(unsigned int), K_TYPE_AIV}
};
#endif

#endif // DYNAMICIO_AIV_DIRECT_KERNEL_H
