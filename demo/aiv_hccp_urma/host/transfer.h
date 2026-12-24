#pragma once
#include "common/udma.h"
#include "endpoint.h"
#ifdef AIV_READ_BENCH
#include "../../read_bench/read_bench.h"
#endif

namespace {

using Bytes = std::vector<uint8_t>;

void FillBlocks(Bytes& data, const Options& opt, unsigned stride)
{
    // Same high/low block index pattern as 2.1.1_aiv_direct_pipeline.
    for (uint32_t i = 0; i < opt.blocks; ++i)
        for (uint32_t j = 0; j < opt.Bytes(); ++j)
            data[i * stride + j] = static_cast<uint8_t>((i >> (8 * (j % 4))) + j + 1u);
}

void Upload(const Region& r, const Bytes& data)
{
    CHECK(aclrtMemcpy(reinterpret_cast<void*>(r.va), r.size, data.data(), data.size(), ACL_MEMCPY_HOST_TO_DEVICE));
}

void Verify(const char* what, const Region& r, const Bytes& expected, unsigned stride)
{
    Bytes got(r.size);
    CHECK(aclrtMemcpy(got.data(), got.size(), reinterpret_cast<void*>(r.va), r.size, ACL_MEMCPY_DEVICE_TO_HOST));
    auto mismatch = std::mismatch(got.begin(), got.end(), expected.begin());
    if (mismatch.first != got.end()) {
        size_t i = mismatch.first - got.begin();
        std::fprintf(stderr, "%s block=%zu offset=%zu expected=%02x actual=%02x\n",
                     what, i / stride, i % stride, expected[i], got[i]);
        throw std::runtime_error("HBM mismatch");
    }
}

UdmaContext MakeContext(const Options& opt, unsigned core, const Queue& queue, const EndpointDesc* desc)
{
    const Region& local = opt.Write() ? desc[0].src : desc[0].dst;
    const Region& remote = opt.Write() ? desc[1].dst : desc[1].src;
    UdmaContext q{};
    q.sq = queue.qp.ub.sqBuffVa;
    q.sqDb = queue.qp.ub.dbAddr;
    q.cq = queue.cq.out.bufAddr;
    q.cqDb = queue.cq.out.swdbAddr;
    q.sqDepth = queue.sqDepth;
    q.cqDepth = queue.cqDepth;
    q.tpn = queue.tpn;
    q.local = local.va;
    q.localBytes = local.size;
    q.localStride = opt.Write() ? opt.SrcStride() : opt.DstStride();
    q.remote = remote.va;
    q.remoteBytes = remote.size;
    q.remoteStride = opt.Write() ? opt.DstStride() : opt.SrcStride();
    q.tid = remote.tid;
    q.token = remote.token;
    const auto& raw = desc[1].addr.eid.raw;
    std::reverse_copy(raw, raw + 16, reinterpret_cast<uint8_t*>(q.eid));
    unsigned perCore = (opt.blocks + opt.cores - 1) / opt.cores;
    q.first = perCore * core;
    q.count = std::min(opt.blocks - q.first, perCore);
    q.batch = opt.batch;
    q.bytes = opt.Bytes();
    q.write = opt.Write();
    q.report.status = 0xffffffff;
    return q;
}

struct Launch {
    aclrtStream stream = nullptr;
    aclrtBinHandle bin = nullptr;
    void* contexts = nullptr;

    void Run(const Options& opt, const Endpoint& ep, const EndpointDesc* desc)
    {
        UdmaContext q[2]{};
        for (unsigned i = 0; i < opt.cores; ++i) q[i] = MakeContext(opt, i, ep.queues[i], desc);
        size_t bytes = opt.cores * sizeof(UdmaContext);
        CHECK(aclrtMalloc(&contexts, bytes, ACL_MEM_MALLOC_HUGE_ONLY));
        Require(!(reinterpret_cast<uint64_t>(contexts) & 63u), "unaligned context");
        CHECK(aclrtMemcpy(contexts, bytes, q, bytes, ACL_MEMCPY_HOST_TO_DEVICE));
        CHECK(aclrtCreateStream(&stream));
        aclrtBinaryLoadOption option{};
        option.type = ACL_RT_BINARY_LOAD_OPT_LAZY_LOAD;
        option.value.isLazyLoad = 0;
        aclrtBinaryLoadOptions load{};
        load.numOpt = 1;
        load.options = &option;
        CHECK(aclrtBinaryLoadFromFile("./udma.o", &load, &bin));
        aclrtFuncHandle function = nullptr;
        CHECK(aclrtBinaryGetFunction(bin, "udma_kernel", &function));
        aclrtLaunchKernelAttr attrs[3]{};
        attrs[0].id = ACL_RT_LAUNCH_KERNEL_ATTR_SCHEM_MODE;
        attrs[0].value.schemMode = 1;
        attrs[1].id = ACL_RT_LAUNCH_KERNEL_ATTR_TIMEOUT_US;
        attrs[1].value.timeoutUs.timeoutLow = 60000000;
        attrs[2].id = ACL_RT_LAUNCH_KERNEL_ATTR_ENGINE_TYPE;
        attrs[2].value.engineType = ACL_RT_ENGINE_TYPE_AIV;
        aclrtLaunchKernelCfg cfg{};
        cfg.numAttrs = 3;
        cfg.attrs = attrs;
        std::printf("[r0] AIV %s cores=%u blocks=%u bytes=%u batch=%u\n",
                    opt.mode.c_str(), opt.cores, opt.blocks, opt.Bytes(), opt.batch);
        auto launch = [&] {
            return aclrtLaunchKernelWithHostArgs(function, opt.cores, stream, &cfg, &contexts, sizeof(contexts),
                                                 nullptr, 0);
        };
#ifdef AIV_READ_BENCH
        if (opt.mode != "read" || opt.blocks != read_bench::kBlocks || opt.batch != read_bench::kBatch)
            read_bench::Stop("expected read, 8192 blocks, batch=128");
        std::printf("[BENCH] EID0=%s EID1=%s\n", EidString(desc[0].addr.eid).c_str(),
                    EidString(desc[1].addr.eid).c_str());
        read_bench::Run("hccp", stream, opt.cores, reinterpret_cast<void*>(q[0].local), 0xa5, launch,
                        [&](unsigned round) { CheckReport(q, opt, round, false); });
#else
        CHECK(launch());
        int rc = aclrtSynchronizeStreamWithTimeout(stream, 65000);
        if (rc) {
            std::fprintf(stderr, "stream sync rc=%d\n", rc);
            UnsafeToRelease("AIV sync failed");
        }
        CheckReport(q, opt, 1, true);
#endif
    }

    void CheckReport(const UdmaContext* q, const Options& opt, unsigned round, bool print)
    {
        const size_t bytes = opt.cores * sizeof(UdmaContext);
        UdmaContext result[2]{};
        if (aclrtMemcpy(result, bytes, contexts, bytes, ACL_MEMCPY_DEVICE_TO_HOST))
            UnsafeToRelease("could not read completion reports");
        bool complete = true;
        for (unsigned i = 0; i < opt.cores; ++i) {
            const auto& r = result[i].report;
            if (print || r.status)
                std::printf("[core%u] status=%u head=%u tail=%u sqWrap=%u cqWrap=%u cqe=%08x maxPoll=%u\n",
                            i, r.status, r.head, r.tail, r.head / q[i].sqDepth, r.tail / q[i].cqDepth,
                            r.lastCqe, r.maxPoll);
            if (r.status == 2)
                std::fprintf(stderr, "[core%u] CQE status=%02x substatus=%02x\n",
                             i, r.lastCqe >> 24, (r.lastCqe >> 16) & 0xffu);
            const uint32_t expectedTail = round * ((q[i].count + opt.batch - 1) / opt.batch);
            const uint32_t owner = 1u ^ (((expectedTail - 1) / q[i].cqDepth) & 1u);
            complete &= !r.status && r.head == round * q[i].count && r.tail == expectedTail &&
                        (r.lastCqe >> 16) == 0 && ((r.lastCqe >> 2) & 1u) == owner;
        }
        if (!complete) UnsafeToRelease("unexpected CQE, timeout or incomplete transfer");
    }

    void Close()
    {
        if (bin) CHECK(aclrtBinaryUnLoad(bin));
        if (stream) CHECK(aclrtDestroyStream(stream));
        if (contexts) CHECK(aclrtFree(contexts));
    }
};

void Transfer(Device& dev, Exchange& exchange, const Endpoint& ep, Launch& launch)
{
    const Options& opt = dev.opt;
    const auto& here = exchange.desc[dev.rank];
    bool target = dev.rank == (opt.Write() ? 1 : 0);
    Bytes src(here.src.size, 0x5a), dst(here.dst.size, 0xa5);
    if (!target) FillBlocks(src, opt, opt.SrcStride());
    Upload(here.src, src);
    Upload(here.dst, dst);
    exchange.phase.Wait(); // Both cards have finished their H2D initialization.
    if (dev.rank == 0) launch.Run(opt, ep, exchange.desc);
    exchange.phase.Wait(); // All requested CQEs must arrive before either card reads back.
    if (target) FillBlocks(dst, opt, opt.DstStride());
    Verify("src", here.src, src, opt.SrcStride());
    Verify("dst", here.dst, dst, opt.DstStride());
    std::printf("[r%d] %s verified, src/dst guards intact, payload=%u B\n",
                dev.rank, target ? "target HBM" : "source HBM", opt.blocks * opt.Bytes());
    exchange.phase.Wait();
}
} // namespace
