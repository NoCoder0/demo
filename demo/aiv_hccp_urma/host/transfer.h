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
    for (uint32_t blockIndex = 0; blockIndex < opt.blocks; ++blockIndex)
        for (uint32_t byteOffset = 0; byteOffset < opt.Bytes(); ++byteOffset)
            data[blockIndex * stride + byteOffset] =
                static_cast<uint8_t>((blockIndex >> (8 * (byteOffset % 4))) + byteOffset + 1u);
}

void Upload(const Region& region, const Bytes& data)
{
    CHECK(aclrtMemcpy(reinterpret_cast<void*>(region.va), region.size,
                      data.data(), data.size(), ACL_MEMCPY_HOST_TO_DEVICE));
}

void Verify(const char* regionName, const Region& region, const Bytes& expected, unsigned stride)
{
    Bytes actual(region.size);
    CHECK(aclrtMemcpy(actual.data(), actual.size(), reinterpret_cast<void*>(region.va),
                      region.size, ACL_MEMCPY_DEVICE_TO_HOST));
    auto mismatch = std::mismatch(actual.begin(), actual.end(), expected.begin());
    if (mismatch.first != actual.end()) {
        size_t mismatchOffset = mismatch.first - actual.begin();
        std::fprintf(stderr, "%s block=%zu offset=%zu expected=%02x actual=%02x\n",
                     regionName, mismatchOffset / stride, mismatchOffset % stride,
                     expected[mismatchOffset], actual[mismatchOffset]);
        throw std::runtime_error("HBM mismatch");
    }
}

UdmaContext MakeContext(const Options& opt, unsigned coreIndex, const Queue& queue, const EndpointDesc* desc)
{
    const Region& local = opt.Write() ? desc[0].src : desc[0].dst;
    const Region& remote = opt.Write() ? desc[1].dst : desc[1].src;
    UdmaContext context{};
    context.sq = queue.qp.ub.sqBuffVa;
    context.sqDb = queue.qp.ub.dbAddr;
    context.cq = queue.cq.out.bufAddr;
    context.cqDb = queue.cq.out.swdbAddr;
    context.sqDepth = queue.sqDepth;
    context.cqDepth = queue.cqDepth;
    context.tpn = queue.tpn;
    context.local = local.va;
    context.localBytes = local.size;
    context.localStride = opt.Write() ? opt.SrcStride() : opt.DstStride();
    context.remote = remote.va;
    context.remoteBytes = remote.size;
    context.remoteStride = opt.Write() ? opt.DstStride() : opt.SrcStride();
    context.tid = remote.tid;
    context.token = remote.token;
    const auto& remoteEid = desc[1].addr.eid.raw;
    std::reverse_copy(remoteEid, remoteEid + 16, reinterpret_cast<uint8_t*>(context.eid));
    unsigned blocksPerCore = (opt.blocks + opt.cores - 1) / opt.cores;
    context.first = blocksPerCore * coreIndex;
    context.count = std::min(opt.blocks - context.first, blocksPerCore);
    context.batch = opt.batch;
    context.bytes = opt.Bytes();
    context.write = opt.Write();
    context.report.status = 0xffffffff;
    return context;
}

struct Launch {
    aclrtStream stream = nullptr;
    aclrtBinHandle bin = nullptr;
    void* deviceContexts = nullptr;

    void Run(const Options& opt, const Endpoint& endpoint, const EndpointDesc* desc)
    {
        UdmaContext hostContexts[2]{};
        for (unsigned coreIndex = 0; coreIndex < opt.cores; ++coreIndex) {
            hostContexts[coreIndex] = MakeContext(opt, coreIndex, endpoint.queues[coreIndex], desc);
        }
        size_t contextBytes = opt.cores * sizeof(UdmaContext);
        CHECK(aclrtMalloc(&deviceContexts, contextBytes, ACL_MEM_MALLOC_HUGE_ONLY));
        Require(!(reinterpret_cast<uint64_t>(deviceContexts) & 63u), "unaligned context");
        CHECK(aclrtMemcpy(deviceContexts, contextBytes, hostContexts, contextBytes, ACL_MEMCPY_HOST_TO_DEVICE));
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
            return aclrtLaunchKernelWithHostArgs(function, opt.cores, stream, &cfg, &deviceContexts,
                                                 sizeof(deviceContexts), nullptr, 0);
        };
#ifdef AIV_READ_BENCH
        if (opt.mode != "read" || opt.blocks != read_bench::kBlocks || opt.batch != read_bench::kBatch)
            read_bench::Stop("expected read, 8192 blocks, batch=128");
        std::printf("[BENCH] EID0=%s EID1=%s\n", EidString(desc[0].addr.eid).c_str(),
                    EidString(desc[1].addr.eid).c_str());
        read_bench::Run("hccp", stream, opt.cores, reinterpret_cast<void*>(hostContexts[0].local), 0xa5, launch,
                        [&](unsigned round) { CheckReport(hostContexts, opt, round, false); });
#else
        CHECK(launch());
        int rc = aclrtSynchronizeStreamWithTimeout(stream, 65000);
        if (rc) {
            std::fprintf(stderr, "stream sync rc=%d\n", rc);
            UnsafeToRelease("AIV sync failed");
        }
        CheckReport(hostContexts, opt, 1, true);
#endif
    }

    void CheckReport(const UdmaContext* hostContexts, const Options& opt, unsigned round, bool print)
    {
        const size_t contextBytes = opt.cores * sizeof(UdmaContext);
        UdmaContext returnedContexts[2]{};
        if (aclrtMemcpy(returnedContexts, contextBytes, deviceContexts, contextBytes, ACL_MEMCPY_DEVICE_TO_HOST))
            UnsafeToRelease("could not read completion reports");
        bool complete = true;
        for (unsigned coreIndex = 0; coreIndex < opt.cores; ++coreIndex) {
            const auto& context = hostContexts[coreIndex];
            const auto& report = returnedContexts[coreIndex].report;
            if (print || report.status)
                std::printf("[core%u] status=%u head=%u tail=%u sqWrap=%u cqWrap=%u cqe=%08x maxPoll=%u\n",
                            coreIndex, report.status, report.head, report.tail, report.head / context.sqDepth,
                            report.tail / context.cqDepth, report.lastCqe, report.maxPoll);
            if (report.status == 2)
                std::fprintf(stderr, "[core%u] CQE status=%02x substatus=%02x\n",
                             coreIndex, report.lastCqe >> 24, (report.lastCqe >> 16) & 0xffu);
            const uint32_t expectedTail = round * ((context.count + opt.batch - 1) / opt.batch);
            const uint32_t owner = 1u ^ (((expectedTail - 1) / context.cqDepth) & 1u);
            complete &= !report.status && report.head == round * context.count && report.tail == expectedTail &&
                        (report.lastCqe >> 16) == 0 && ((report.lastCqe >> 2) & 1u) == owner;
        }
        if (!complete) UnsafeToRelease("unexpected CQE, timeout or incomplete transfer");
    }

    void Close()
    {
        if (bin) CHECK(aclrtBinaryUnLoad(bin));
        if (stream) CHECK(aclrtDestroyStream(stream));
        if (deviceContexts) CHECK(aclrtFree(deviceContexts));
    }
};

void Transfer(Device& device, Exchange& exchange, const Endpoint& endpoint, Launch& launch)
{
    const Options& opt = device.opt;
    const auto& localDesc = exchange.desc[device.rank];
    bool isTarget = device.rank == (opt.Write() ? 1 : 0);
    Bytes src(localDesc.src.size, 0x5a), dst(localDesc.dst.size, 0xa5);
    if (!isTarget) FillBlocks(src, opt, opt.SrcStride());
    Upload(localDesc.src, src);
    Upload(localDesc.dst, dst);
    exchange.phase.Wait(); // Both cards have finished their H2D initialization.
    if (device.rank == 0) launch.Run(opt, endpoint, exchange.desc);
    exchange.phase.Wait(); // All requested CQEs must arrive before either card reads back.
    if (isTarget) FillBlocks(dst, opt, opt.DstStride());
    Verify("src", localDesc.src, src, opt.SrcStride());
    Verify("dst", localDesc.dst, dst, opt.DstStride());
    std::printf("[r%d] %s verified, src/dst guards intact, payload=%u B\n",
                device.rank, isTarget ? "target HBM" : "source HBM", opt.blocks * opt.Bytes());
    exchange.phase.Wait();
}
} // namespace
