#ifndef H2D_AIV_KERNEL_SUBMIT_H
#define H2D_AIV_KERNEL_SUBMIT_H

#include "common/abi.h"

namespace h2d {

constexpr uint64_t UDMA_OP_READ = 6ULL;
constexpr uint32_t UDMA_FLAG_FENCE = 1U << 3;
constexpr uint32_t UDMA_FLAG_CQE = 1U << 5;
constexpr uint32_t UDMA_CQ_CI_MASK = 0xFFFFFFU;

// 一轮提交的计数保留在核内，所有批次共用一次 quiet。
struct udma_submit_state_t {
    uint32_t submitted;
    uint32_t doorbells;
};

__aicore__ inline bool udma_check_request(const __gm__ Request& req)
{
    if (!req.sq || !req.cq || !req.sqDb || !req.cqDb || !req.src || !req.dst || ((req.sq | req.cq) & (kLine - 1)) ||
        ((req.sqDb | req.cqDb) & 3U)) {
        return false;
    }
    if (!req.count || req.count > kMaxBlocks / kCores || req.first > kMaxBlocks - req.count || !req.batch ||
        req.batch > kMaxBatch || !req.bytes || req.bytes > req.srcStride || req.bytes > req.dstStride ||
        req.tpn > 0xFFFFFFU || req.tid > 0xFFFFFU) {
        return false;
    }

    const uint64_t last_block = req.first + req.count - 1;
    return last_block * req.srcStride + req.bytes <= req.srcBytes &&
           last_block * req.dstStride + req.bytes <= req.dstBytes;
}

template <typename IO>
__aicore__ inline void udma_fill_read_wqe(const __gm__ Request& req, uint32_t offset, bool batch_end, IO& io)
{
    const uint32_t sq_pi = req.sqBase + offset;
    const uint64_t block_idx = req.first + offset;
    const uint64_t wqe_addr = req.sq + static_cast<uint64_t>(sq_pi % kSqSlots) * kLine;
    const uint32_t owner = 1U ^ ((sq_pi / kSqSlots) & 1U);
    const uint32_t flag = batch_end ? (6U | UDMA_FLAG_FENCE | UDMA_FLAG_CQE) : 5U;

    // C310 READ 的前 48 B 为 SQE，最后 16 B 为本地 HBM 的 SGE。
    auto* wqe = io.get_wqe(wqe_addr);
    wqe[0] = (UDMA_OP_READ << 40) | (static_cast<uint64_t>(owner) << 31) | (3U << 28) | (flag << 16);
    wqe[1] = (static_cast<uint64_t>(req.tid) << 32) | (1U << 24) | req.tpn;
    wqe[2] = req.eid[0];
    wqe[3] = req.eid[1];
    wqe[4] = req.token;
    wqe[5] = req.src + block_idx * req.srcStride;
    wqe[6] = req.bytes;
    wqe[7] = req.dst + block_idx * req.dstStride;
    io.dcci_cacheline(wqe_addr);
}

// 每轮开始时队列已清空，所有 READ 都能放入 SQ。每批仅末条请求 CQE。
template <typename IO>
__aicore__ inline void udma_qp_get_nbi(const __gm__ Request& req, udma_submit_state_t& state, IO& io)
{
    while (state.submitted < req.count) {
        const uint32_t remaining = req.count - state.submitted;
        const uint32_t batch_size = remaining < req.batch ? remaining : req.batch;
        for (uint32_t i = 0; i < batch_size; ++i) {
            udma_fill_read_wqe(req, state.submitted + i, i + 1 == batch_size, io);
        }
        state.submitted += batch_size;
        io.ring_doorbell(req.sqDb, req.sqBase + state.submitted);
        ++state.doorbells;
    }
}

template <typename IO>
__aicore__ inline void udma_qp_quiet(
    const __gm__ Request& req, const udma_submit_state_t& state, __gm__ Report& report, IO& io)
{
    uint32_t completed = 0;
    uint32_t last_cqe = 0;
    uint32_t max_poll = 0;
    uint32_t status = kOk;
    while (completed < state.doorbells) {
        const uint32_t cq_ci = req.cqBase + completed;
        const uint64_t cqe_addr = req.cq + static_cast<uint64_t>(cq_ci % kCqSlots) * kLine;
        const uint32_t owner = 1U ^ ((cq_ci / kCqSlots) & 1U);
        uint32_t polls = 0;
        do {
            last_cqe = io.read_cqe(cqe_addr);
            ++polls;
        } while (((last_cqe >> 2) & 1U) != owner && polls < kPollLimit);
        if (polls > max_poll) {
            max_poll = polls;
        }
        if (((last_cqe >> 2) & 1U) != owner) {
            status = kTimeout;
            break;
        }
        if ((last_cqe >> 16) != 0) {
            status = kCqeError;
            break;
        }
        ++completed;
    }

    // 出错时只释放已经确认成功的 CQE。
    if (completed > 0) {
        io.ring_doorbell(req.cqDb, (req.cqBase + completed) & UDMA_CQ_CI_MASK);
    }
    report.submitted = state.submitted;
    report.doorbells = state.doorbells;
    report.completed = completed;
    report.lastCqe = last_cqe;
    report.maxPoll = max_poll;
    report.status = status;
}

template <typename IO>
__aicore__ inline void udma_qp_get(__gm__ Job& job, IO& io)
{
    if (!udma_check_request(job.request)) {
        job.report.status = kBadRequest;
        return;
    }

    udma_submit_state_t state{};
    udma_qp_get_nbi(job.request, state, io);
    udma_qp_quiet(job.request, state, job.report, io);
}

} // namespace h2d

#endif // H2D_AIV_KERNEL_SUBMIT_H
