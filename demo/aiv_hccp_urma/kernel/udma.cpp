#include "kernel_operator.h"
#include "common/udma.h"

namespace {
__aicore__ inline void FlushLine(uint64_t addr)
{
    AscendC::GlobalTensor<uint64_t> line;
    line.SetGlobalBuffer(reinterpret_cast<__gm__ uint64_t*>(addr), 8);
    __asm__ __volatile__("" ::: "memory");
    AscendC::DataCacheCleanAndInvalid<uint64_t, AscendC::CacheLine::SINGLE_CACHE_LINE,
                                      AscendC::DcciDst::CACHELINE_OUT>(line);
    __asm__ __volatile__("" ::: "memory");
}

class Udma {
    __gm__ UdmaContext& q;
    uint32_t head, tail;
    uint32_t lastCqe = 0, maxPoll = 0;
#ifdef AIV_BENCH_UB
    // Diagnostic for the fixed 128-WQE read workload.
    static constexpr uint32_t kStage = 128;
    AscendC::TBuf<> buffer;
    __ubuf__ uint64_t* staging;
#endif

    __aicore__ inline void BuildWqe(uint32_t op, uint32_t i, bool last)
    {
        // C310 single-SGE WQE. One producer increment is one 64-byte WQEBB.
#ifdef AIV_BENCH_UB
        auto* w = staging + (head & (kStage - 1)) * 8;
#else
        uint64_t slot = q.sq + (head & (q.sqDepth - 1)) * 64ULL;
        auto* w = reinterpret_cast<__gm__ uint64_t*>(slot);
#endif
        uint32_t owner = (head & q.sqDepth) ? 0 : 1;
        uint32_t flags = last ? (6u | (1u << 3) | (1u << 5)) : 5u; // odr, fence, CQE
        uint32_t dw0 = (flags << 16) | (1u << 28) | (1u << 29) | (owner << 31);
        w[0] = dw0 | (uint64_t(op) << 40);
        w[1] = q.tpn | (1u << 24) | (uint64_t(q.tid) << 32);
        w[2] = q.eid[0];
        w[3] = q.eid[1];
        w[4] = q.token;
        w[5] = q.remote + uint64_t(i) * q.remoteStride;
        w[6] = q.bytes;
        w[7] = q.local + uint64_t(i) * q.localStride;
#ifndef AIV_BENCH_UB
        FlushLine(slot);
#endif
        ++head;
    }

    __aicore__ inline void ReadNbi(uint32_t i, bool last) { BuildWqe(6, i, last); }
    __aicore__ inline void WriteNbi(uint32_t i, bool last) { BuildWqe(3, i, last); }

    __aicore__ inline void Commit()
    {
#ifdef AIV_BENCH_UB
        const auto start = (head - kStage) & (q.sqDepth - 1);
        AscendC::GlobalTensor<uint32_t> sq;
        sq.SetGlobalBuffer(reinterpret_cast<__gm__ uint32_t*>(q.sq + start * 64ULL));
        AscendC::SetFlag<AscendC::HardEvent::S_MTE3>(0);
        AscendC::WaitFlag<AscendC::HardEvent::S_MTE3>(0);
        AscendC::DataCopy(sq, buffer.Get<uint32_t>(), kStage * 16);
        AscendC::SetFlag<AscendC::HardEvent::MTE3_S>(0);
        AscendC::WaitFlag<AscendC::HardEvent::MTE3_S>(0);
#endif
        // Publish the new producer only after all SQ stores have completed.
        st_dev(head, reinterpret_cast<__gm__ uint32_t*>(q.sqDb), 0);
    }

    __aicore__ inline uint32_t Wait(bool updateDb = true)
    {
        uint64_t slot = q.cq + (tail & (q.cqDepth - 1)) * 64ULL;
        auto* cqe = reinterpret_cast<__gm__ volatile uint32_t*>(slot);
        uint32_t stale = (tail & q.cqDepth) ? 1 : 0;
        for (uint32_t poll = 1; poll <= 1000000; ++poll) {
            FlushLine(slot);
            lastCqe = cqe[0];
            if (((lastCqe >> 2) & 1u) == stale) continue;
            if (poll > maxPoll) maxPoll = poll;
            if (lastCqe >> 16) return 2; // status or substatus
            ++tail;
            if (updateDb) st_dev(tail & 0xffffffu, reinterpret_cast<__gm__ uint32_t*>(q.cqDb), 0);
            return 0;
        }
        maxPoll = 1000000;
        return 1;
    }

    __aicore__ inline uint32_t Transfer()
    {
#ifdef AIV_BENCH_UB
        // Only whole, aligned batches can be copied without splitting at the SQ boundary.
        if (q.write || q.batch != kStage || (head | q.count | q.sqDepth) % kStage) return 3;
        AscendC::TPipe pipe;
        pipe.InitBuffer(buffer, kStage * 64);
        staging = reinterpret_cast<__ubuf__ uint64_t*>(buffer.Get<uint32_t>().GetPhyAddr());
#endif
        uint64_t last = uint64_t(q.first) + q.count - 1;
        if (!q.batch || q.batch >= q.sqDepth || !q.count ||
            last * q.localStride + q.bytes > q.localBytes ||
            last * q.remoteStride + q.bytes > q.remoteBytes) return 3;
#ifdef AIV_BENCH_DEFER
        const uint32_t completions = (q.count + q.batch - 1) / q.batch;
        if (q.count >= q.sqDepth || completions >= q.cqDepth) return 3;
#endif
        // Payload stays in HBM. This AIV never loads/stores it through its D-cache.
        for (uint32_t done = 0; done < q.count;) {
            uint32_t n = q.count - done;
            if (n > q.batch) n = q.batch;
            for (uint32_t k = 0; k < n; ++k) {
                uint32_t i = q.first + done + k;
                if (q.write) WriteNbi(i, k + 1 == n);
                else ReadNbi(i, k + 1 == n);
            }
            Commit();
#ifndef AIV_BENCH_DEFER
            uint32_t rc = Wait();
            if (rc) return rc;
#endif
            done += n;
        }
#ifdef AIV_BENCH_DEFER
        // All batches fit. Retire every signalled CQE before publishing the final CQ consumer.
        for (uint32_t i = 0; i < completions; ++i) {
            uint32_t rc = Wait(i + 1 == completions);
            if (rc) return rc;
        }
#endif
        return 0;
    }

public:
    __aicore__ explicit Udma(__gm__ UdmaContext& ctx) : q(ctx), head(ctx.report.head), tail(ctx.report.tail) {}
    __aicore__ inline void Run()
    {
        uint32_t rc = Transfer();
        q.report.head = head;
        q.report.tail = tail;
        q.report.lastCqe = lastCqe;
        q.report.maxPoll = maxPoll;
        q.report.status = rc;
        FlushLine(reinterpret_cast<uint64_t>(&q.report));
    }
};
} // namespace

extern "C" __global__ __aicore__ void udma_kernel(GM_ADDR contexts)
{
    auto* q = reinterpret_cast<__gm__ UdmaContext*>(contexts);
    Udma engine(q[AscendC::GetBlockIdx()]);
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
