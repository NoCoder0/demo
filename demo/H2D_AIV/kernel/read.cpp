#include "kernel_operator.h"
#include "kernel/submit.h"

namespace {

struct udma_device_io_t {
    __aicore__ inline __gm__ uint64_t* get_wqe(uint64_t wqe_addr)
    {
        return reinterpret_cast<__gm__ uint64_t*>(wqe_addr);
    }

    __aicore__ inline void dcci_cacheline(uint64_t addr)
    {
        AscendC::GlobalTensor<uint64_t> line;
        line.SetGlobalBuffer(reinterpret_cast<__gm__ uint64_t*>(addr), h2d::kLine / sizeof(uint64_t));
        __asm__ __volatile__("" ::: "memory");
        AscendC::DataCacheCleanAndInvalid<
            uint64_t, AscendC::CacheLine::SINGLE_CACHE_LINE, AscendC::DcciDst::CACHELINE_OUT>(line);
        __asm__ __volatile__("" ::: "memory");
    }

    __aicore__ inline uint32_t read_cqe(uint64_t cqe_addr)
    {
        dcci_cacheline(cqe_addr);
        return *reinterpret_cast<__gm__ volatile uint32_t*>(cqe_addr);
    }

    __aicore__ inline void ring_doorbell(uint64_t db_addr, uint32_t value)
    {
        st_dev(value, reinterpret_cast<__gm__ uint32_t*>(db_addr), 0);
    }
};

} // namespace

// Host 按 QP 分配连续的数据块，每个 AIV 独占一对 SQ/CQ。
extern "C" __global__ __aicore__ void h2d_read(GM_ADDR jobs)
{
    const uint32_t qp_idx = AscendC::GetBlockIdx();
    if (qp_idx >= h2d::kCores) {
        return;
    }

    __gm__ h2d::Job* job = reinterpret_cast<__gm__ h2d::Job*>(jobs) + qp_idx;
    udma_device_io_t io;
    h2d::udma_qp_get(*job, io);
    io.dcci_cacheline(reinterpret_cast<uint64_t>(&job->report));
}

#if defined(EXPORT_AIV_META_INFO)
EXPORT_AIV_META_INFO(h2d_read)
#else
static const struct FunLevelKType h2d_read_type
    __attribute__((used, section(".ascend.meta.h2d_read"))) = {{F_TYPE_KTYPE, sizeof(unsigned int), K_TYPE_AIV}};
#endif
