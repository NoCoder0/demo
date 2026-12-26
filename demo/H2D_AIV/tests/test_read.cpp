#include <cstdio>
#include <cstdlib>
#include <thread>
#include "host/plan.h"

// 仅在 CPU 模型编译共享算子代码时忽略 Ascend C 限定符。
#define __aicore__
#define __gm__
#include "kernel/submit.h"
#undef __gm__
#undef __aicore__

namespace {
using namespace h2d;
#define ASSERT(expr) do { if (!(expr)) { std::fprintf(stderr, "%s:%d %s\n", __FILE__, __LINE__, #expr); \
    std::abort(); } } while (0)

template<class F>
void Reject(F run)
{
    try {
        run();
    } catch (const std::runtime_error&) {
        return;
    }
    ASSERT(false);
}

void TestInputs()
{
    const char* args[] = {"demo", "read", "2", "::1", "udma0", "::2", "7", "3", "513", "31", "2"};
    const auto defaults = Parse(8, args);
    ASSERT(defaults.data.blocks == 8192 && defaults.data.batch == 128 && defaults.rounds == 1);
    const auto opt = Parse(11, args);
    ASSERT(opt.data.blocks == 513 && opt.data.batch == 31 && opt.rounds == 2);
    const Buffers sizes(opt, 4096);
    ASSERT(sizes.probeOffset == 257 * 4096 && sizes.sourceSize == 259 * 4096);
    ASSERT(sizes.hbmSize >= opt.data.DestinationBytes() + kLine);
    ASSERT(Buffers(opt, 65536).sourceSize % 65536 == 0);
    Reject([&] { Parse(7, args); });
    args[9] = "129";
    Reject([&] { Parse(10, args); });
    for (auto invalid : {"0", "1", "8193", "-2", "513x"}) {
        args[8] = invalid;
        Reject([&] { Parse(9, args); });
    }
    args[3] = "bad-eid";
    Reject([&] { Parse(8, args); });
    args[3] = "::1";
    args[5] = "bad-eid";
    Reject([&] { Parse(8, args); });
    std::puts("[PASS] arguments, odd sizes and registration alignment");
}

enum class Fault { none, cqe, timeout };

// A CPU consumer decodes the actual SQ words on each doorbell. SQ and CQ
// producers here are independent of the software's per-launch report.
struct Model {
    using WqeLine = std::array<uint64_t, 8>;
    std::vector<WqeLine> sq{kSqSlots};
    std::vector<uint32_t> cq = std::vector<uint32_t>(kCqSlots);
    Request r{};
    uint32_t pi = 0, produced = 0, acknowledged = 0, cleaned = 0, polled = 0;
    Fault fault = Fault::none;

    void Init(Request& q, uint32_t core)
    {
        q.sq = 0x10000000 + core * 0x1000000;
        q.cq = q.sq + 0x400000;
        q.sqDb = q.sq + 0x800000;
        q.cqDb = q.sqDb + 4;
        q.eid[0] = 0x123456789abcdef0ULL;
        q.eid[1] = 0x21436587a9cbed0fULL;
        q.tpn = 0x800011 + core;
        q.tid = 0xdffff;
        q.token = 0xabcd6789;
    }

    uint64_t* get_wqe(uint64_t va)
    {
        ASSERT(va == r.sq + (cleaned % kSqSlots) * kLine);
        return sq[(va - r.sq) / kLine].data();
    }

    void dcci_cacheline(uint64_t va)
    {
        ASSERT(va == r.sq + (cleaned % kSqSlots) * kLine);
        ++cleaned;
    }

    void ring_doorbell(uint64_t db, uint32_t value)
    {
        if (db == r.cqDb) {
            ASSERT(value == (produced & 0xffffffu));
            ASSERT(acknowledged < produced);
            acknowledged = produced;
            return;
        }
        ASSERT(db == r.sqDb && value == cleaned && pi < value);
        const uint32_t offset = pi - r.sqBase;
        ASSERT(value - pi == std::min(r.batch, r.count - offset));
        while (pi < value) {
            const auto& w = sq[pi % kSqSlots];
            const uint64_t block = r.first + (pi - r.sqBase);
            const bool last = pi + 1 == value;
            const uint32_t low = uint32_t(w[0]);
            ASSERT((w[0] >> 32) == 0x600);
            ASSERT((low >> 31) == ((pi & kSqSlots) ? 0u : 1u));
            ASSERT((low & 0x7fffffffu) == (last ? 0x302e0000u : 0x30050000u));
            ASSERT((w[1] >> 32) == r.tid && uint32_t(w[1]) == (0x1000000u | r.tpn));
            ASSERT(w[2] == r.eid[0] && w[3] == r.eid[1] && w[4] == r.token);
            ASSERT(w[5] == r.src + block * r.srcStride && w[6] == r.bytes);
            ASSERT(w[7] == r.dst + block * r.dstStride);
            ASSERT(w[5] + w[6] <= r.src + r.srcBytes && w[7] + w[6] <= r.dst + r.dstBytes);
            std::memcpy(reinterpret_cast<void*>(w[7]), reinterpret_cast<const void*>(w[5]), w[6]);
            ++pi;
        }
        const uint32_t owner = (produced & kCqSlots) ? 0 : 4;
        cq[produced % kCqSlots] = 2u | owner | (fault == Fault::cqe ? 0x02020000u : 0);
        ++produced;
    }

    uint32_t read_cqe(uint64_t va)
    {
        ASSERT(pi == r.sqBase + r.count); // quiet starts only after all SQ doorbells
        ASSERT(va >= r.cq && va < r.cq + kCqSlots * kLine && !(va & 63));
        uint32_t word = cq[(va - r.cq) / kLine];
        if (fault == Fault::timeout || polled++ % 2 == 0) word ^= 4; // first read has stale owner
        return word;
    }

    void Run(Job& job)
    {
        r = job.request;
        ASSERT(r.sqBase == pi && r.cqBase == acknowledged);
        udma_qp_get(job, *this);
    }
};

void Transfers(uint32_t blocks, uint32_t batch, uint32_t rounds)
{
    Options opt;
    opt.mode = "read";
    opt.data.blocks = blocks;
    opt.data.batch = batch;
    const Buffers sizes(opt, 4096);
    auto src = MakeSource(opt, sizes);
    const auto copy = src;
    Bytes dst(sizes.hbmSize, kDstPad);
    Jobs jobs{};
    Model engines[kCores];
    for (uint32_t c = 0; c < kCores; ++c) engines[c].Init(jobs[c].request, c);

    for (uint32_t round = 0; round <= rounds; ++round) {
        const auto& shape = round == 0 ? kProbe : opt.data;
        auto* base = src.data() + (round == 0 ? sizes.probeOffset : 0);
        std::fill(dst.begin(), dst.end(), kDstPad);
        Assign(jobs, shape, reinterpret_cast<uint64_t>(base), reinterpret_cast<uint64_t>(dst.data()));
        ASSERT(jobs[0].request.first == 0 && jobs[0].request.count == (shape.blocks + 1) / 2);
        ASSERT(jobs[1].request.first == jobs[0].request.count && jobs[1].request.count == shape.blocks / 2);
        std::thread other([&] { engines[1].Run(jobs[1]); });
        engines[0].Run(jobs[0]);
        other.join();
        for (uint32_t c = 0; c < kCores; ++c) {
            const auto& job = jobs[c];
            ASSERT(Complete(job.request, job.report));
            ASSERT(job.report.maxPoll == 2 && job.report.completed == job.report.doorbells);
            ASSERT(engines[c].acknowledged == engines[c].produced);
            ASSERT(engines[c].pi == job.request.sqBase + job.request.count);
        }
        Advance(jobs);
        const auto expected = ExpectedHbm(shape, sizes.hbmSize);
        Verify("HBM", expected, dst.data());
        ASSERT(src == copy);
        dst.back() = 0;
        Reject([&] { Verify("tail", expected, dst.data()); });
    }
    if (blocks == 8192 && rounds == 8) {
        for (const auto& model : engines) {
            ASSERT(model.pi == kSqSlots + 1); // first WR after wrap belongs to the last batch
            if (batch == 1) ASSERT(model.acknowledged == kCqSlots + 1);
        }
    }
    std::printf("[PASS] probe + %u x %u blocks batch=%u\n", rounds, blocks, batch);
}

void TestErrors()
{
    for (auto fault : {Fault::cqe, Fault::timeout}) {
        Bytes src(8192), dst(8192);
        Jobs jobs{};
        Model engine;
        engine.Init(jobs[0].request, 0);
        Assign(jobs, kProbe, reinterpret_cast<uint64_t>(src.data()), reinterpret_cast<uint64_t>(dst.data()));
        auto& job = jobs[0];
        auto& r = job.request;
        ASSERT(!Complete(r, job.report));
        r.srcBytes = 4095;
        engine.Run(job);
        ASSERT(job.report.status == kBadRequest && engine.pi == 0);
        r.srcBytes = 8192;
        r.batch = 0;
        engine.Run(job);
        ASSERT(job.report.status == kBadRequest && engine.pi == 0 && !Complete(r, job.report));
        r.batch = 1;
        engine.fault = fault;
        engine.Run(job);
        ASSERT(!Complete(r, job.report) && engine.acknowledged == 0 && job.report.completed == 0);
        if (fault == Fault::cqe)
            ASSERT(job.report.status == kCqeError && job.report.lastCqe == 0x02020006);
        else
            ASSERT(job.report.status == kTimeout && job.report.maxPoll == kPollLimit);
    }
    std::puts("[PASS] bounds, CQE error, stale owner and timeout");
}
} // namespace

int main()
{
    TestInputs();
    Transfers(2, 128, 1);
    Transfers(3, 1, 2);
    Transfers(255, 127, 1);
    Transfers(257, 32, 1);
    Transfers(513, 128, 2);
    Transfers(8191, 31, 2);
    Transfers(8192, 31, 1);
    Transfers(8192, 128, 8);
    Transfers(8192, 1, 8);
    TestErrors();
}
