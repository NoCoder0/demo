#pragma once
#include <stdint.h>

namespace h2d {
constexpr uint32_t kCores = 2;
constexpr uint32_t kMaxBlocks = 8192;
constexpr uint32_t kMaxBatch = 128;
constexpr uint32_t kLine = 64;
// C310 USER_CTL_NORMAL reserves four WQEBBs per requested SQ WR.
// A single-SGE READ below advances the SQ producer by one WQEBB.
constexpr uint32_t kSqWr = 8192;
constexpr uint32_t kSqSlots = 4 * kSqWr;
constexpr uint32_t kCqSlots = 32768;
constexpr uint32_t kPollLimit = 1000000;
static_assert(kMaxBlocks / kCores < kSqSlots && kMaxBlocks / kCores < kCqSlots);
static_assert(!(kSqSlots & (kSqSlots - 1)) && !(kCqSlots & (kCqSlots - 1)));

struct alignas(64) Request {
    uint64_t sq, cq, sqDb, cqDb;
    uint64_t src, dst, srcBytes, dstBytes;
    uint64_t eid[2];  // Host EID in WQE byte order
    uint32_t tpn, tid, token;
    uint32_t first, count, bytes, srcStride, dstStride, batch;
    uint32_t sqBase, cqBase;  // absolute cursors from the preceding, fully retired launch
};

enum Status : uint32_t {
    kOk = 0, kBadRequest = 1, kTimeout = 2, kCqeError = 3, kNotRun = 0xffffffffu
};

// The last cache line is written only by the owning AIV.
struct alignas(64) Report {
    uint32_t status, submitted, doorbells, completed, lastCqe, maxPoll;
};

struct Job {
    Request request;
    Report report;
};
static_assert(sizeof(Request) == 128 && sizeof(Report) == 64 && sizeof(Job) == 192);
} // namespace h2d
