#include "kernel_operator.h"
#include "common/udma.h"

namespace {
// Only the per-batch controls in read_bench override the normal drain policy.
#ifdef AIV_BENCH_DRAIN_EACH
constexpr bool kDrainEach = true;
#else
constexpr bool kDrainEach = false;
#endif

__aicore__ inline void FlushLine(uint64_t address)
{
    AscendC::GlobalTensor<uint64_t> line;
    line.SetGlobalBuffer(reinterpret_cast<__gm__ uint64_t*>(address), 8);
    __asm__ __volatile__("" ::: "memory");
    AscendC::DataCacheCleanAndInvalid<uint64_t, AscendC::CacheLine::SINGLE_CACHE_LINE,
                                      AscendC::DcciDst::CACHELINE_OUT>(line);
    __asm__ __volatile__("" ::: "memory");
}

class Udma {
    __gm__ UdmaContext& context;
    uint32_t head, tail;
    uint32_t lastCqe = 0, maxPoll = 0;
#ifdef AIV_BENCH_UB
    // Diagnostic for the fixed 128-WQE read workload.
    static constexpr uint32_t kStage = 128;
    AscendC::TBuf<> buffer;
    __ubuf__ uint64_t* staging;
#endif

    __aicore__ inline void BuildWqe(uint32_t opcode, uint32_t blockIndex, bool lastInBatch)
    {
        // C310 single-SGE WQE. One producer increment is one 64-byte WQEBB.
#ifdef AIV_BENCH_UB
        auto* wqe = staging + (head & (kStage - 1)) * 8;
#else
        uint64_t sqSlotAddr = context.sq + (head & (context.sqDepth - 1)) * 64ULL;
        auto* wqe = reinterpret_cast<__gm__ uint64_t*>(sqSlotAddr);
#endif
        uint32_t owner = (head & context.sqDepth) ? 0 : 1;
        uint32_t flags = lastInBatch ? (6u | (1u << 3) | (1u << 5)) : 5u; // odr, fence, CQE
        uint32_t dw0 = (flags << 16) | (1u << 28) | (1u << 29) | (owner << 31);
        wqe[0] = dw0 | (uint64_t(opcode) << 40);
        wqe[1] = context.tpn | (1u << 24) | (uint64_t(context.tid) << 32);
        wqe[2] = context.eid[0];
        wqe[3] = context.eid[1];
        wqe[4] = context.token;
        wqe[5] = context.remote + uint64_t(blockIndex) * context.remoteStride;
        wqe[6] = context.bytes;
        wqe[7] = context.local + uint64_t(blockIndex) * context.localStride;
#ifndef AIV_BENCH_UB
        FlushLine(sqSlotAddr);
#endif
        ++head;
    }

    __aicore__ inline void ReadNbi(uint32_t blockIndex, bool lastInBatch)
    {
        BuildWqe(6, blockIndex, lastInBatch);
    }

    __aicore__ inline void WriteNbi(uint32_t blockIndex, bool lastInBatch)
    {
        BuildWqe(3, blockIndex, lastInBatch);
    }

    __aicore__ inline void Commit()
    {
#ifdef AIV_BENCH_UB
        const auto start = (head - kStage) & (context.sqDepth - 1);
        AscendC::GlobalTensor<uint32_t> sq;
        sq.SetGlobalBuffer(reinterpret_cast<__gm__ uint32_t*>(context.sq + start * 64ULL));
        AscendC::SetFlag<AscendC::HardEvent::S_MTE3>(0);
        AscendC::WaitFlag<AscendC::HardEvent::S_MTE3>(0);
        AscendC::DataCopy(sq, buffer.Get<uint32_t>(), kStage * 16);
        AscendC::SetFlag<AscendC::HardEvent::MTE3_S>(0);
        AscendC::WaitFlag<AscendC::HardEvent::MTE3_S>(0);
#endif
        // Publish the new producer only after all SQ stores have completed.
        st_dev(head, reinterpret_cast<__gm__ uint32_t*>(context.sqDb), 0);
    }

    __aicore__ inline uint32_t Wait(bool updateDb = true)
    {
        uint64_t cqSlotAddr = context.cq + (tail & (context.cqDepth - 1)) * 64ULL;
        auto* cqe = reinterpret_cast<__gm__ volatile uint32_t*>(cqSlotAddr);
        uint32_t staleOwner = (tail & context.cqDepth) ? 1 : 0;
        for (uint32_t poll = 1; poll <= 1000000; ++poll) {
            FlushLine(cqSlotAddr);
            lastCqe = cqe[0];
            if (((lastCqe >> 2) & 1u) == staleOwner) continue;
            if (poll > maxPoll) maxPoll = poll;
            if (lastCqe >> 16) return 2; // status or substatus
            ++tail;
            if (updateDb) st_dev(tail & 0xffffffu, reinterpret_cast<__gm__ uint32_t*>(context.cqDb), 0);
            return 0;
        }
        maxPoll = 1000000;
        return 1;
    }

    __aicore__ inline uint32_t Transfer()
    {
#ifdef AIV_BENCH_UB
        // Only whole, aligned batches can be copied without splitting at the SQ boundary.
        if (context.write || context.batch != kStage || (head | context.count | context.sqDepth) % kStage) return 3;
        AscendC::TPipe pipe;
        pipe.InitBuffer(buffer, kStage * 64);
        staging = reinterpret_cast<__ubuf__ uint64_t*>(buffer.Get<uint32_t>().GetPhyAddr());
#endif
        uint64_t lastBlockIndex = uint64_t(context.first) + context.count - 1;
        if (!context.batch || context.batch >= context.sqDepth || !context.count ||
            lastBlockIndex * context.localStride + context.bytes > context.localBytes ||
            lastBlockIndex * context.remoteStride + context.bytes > context.remoteBytes) return 3;
        const uint32_t completions = (context.count + context.batch - 1) / context.batch;
        if (context.count >= context.sqDepth || completions >= context.cqDepth) return 3;
        // Payload stays in HBM. This AIV never loads/stores it through its D-cache.
        for (uint32_t submittedBlocks = 0; submittedBlocks < context.count;) {
            uint32_t batchSize = context.count - submittedBlocks;
            if (batchSize > context.batch) batchSize = context.batch;
            for (uint32_t batchOffset = 0; batchOffset < batchSize; ++batchOffset) {
                uint32_t blockIndex = context.first + submittedBlocks + batchOffset;
                if (context.write) WriteNbi(blockIndex, batchOffset + 1 == batchSize);
                else ReadNbi(blockIndex, batchOffset + 1 == batchSize);
            }
            Commit();
            if constexpr (kDrainEach) {
                uint32_t rc = Wait();
                if (rc) return rc;
            }
            submittedBlocks += batchSize;
        }
        if constexpr (!kDrainEach) {
            // Retire every signalled CQE before publishing the final CQ consumer.
            for (uint32_t completionIndex = 0; completionIndex < completions; ++completionIndex) {
                uint32_t rc = Wait(completionIndex + 1 == completions);
                if (rc) return rc;
            }
        }
        return 0;
    }

public:
    __aicore__ explicit Udma(__gm__ UdmaContext& ctx)
        : context(ctx), head(ctx.report.head), tail(ctx.report.tail) {}

    __aicore__ inline void Run()
    {
        uint32_t rc = Transfer();
        context.report.head = head;
        context.report.tail = tail;
        context.report.lastCqe = lastCqe;
        context.report.maxPoll = maxPoll;
        context.report.status = rc;
        FlushLine(reinterpret_cast<uint64_t>(&context.report));
    }
};
} // namespace

extern "C" __global__ __aicore__ void udma_kernel(GM_ADDR contexts)
{
    auto* coreContexts = reinterpret_cast<__gm__ UdmaContext*>(contexts);
    Udma engine(coreContexts[AscendC::GetBlockIdx()]);
    engine.Run();
}

#if defined(EXPORT_AIV_META_INFO)
EXPORT_AIV_META_INFO(udma_kernel)
#else
static const struct FunLevelKType udma_kernel_type_section
    __attribute__((used, section(".ascend.meta.udma_kernel"))) = {
        {F_TYPE_KTYPE, sizeof(unsigned int), K_TYPE_AIV}
    };
#endif
