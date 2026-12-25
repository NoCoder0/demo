#include "host_target.h"

namespace {

void ReadIntoHbm(int physical, Options& opt, EndpointDesc* desc)
{
    CHECK(aclInit(nullptr));
    CHECK(aclrtGetLogicDevIdByPhyDevId(physical, &opt.device[0]));
    Device device{0, opt};
    device.Open();
    Require(device.raConfig.phyId == static_cast<unsigned>(physical), "unexpected NPU");
    auto& local = desc[0];
    local.addr = device.LookupEid(device.EnumerateEids());
    Endpoint endpoint;
    CtxInitCfg cfg{NETWORK_OFFLINE};
    CtxInitAttr attr{};
    attr.phyId = physical;
    attr.ub.eidIndex = local.addr.eidIndex;
    attr.ub.eid = local.addr.eid;
    CHECK(RaCtxInit(&cfg, &attr, &endpoint.ctx));
    endpoint.dst.Allocate(local.dst, opt.blocks * opt.DstStride());
    auto& queue = endpoint.queues[0];
    auto& initiator = local.jetty[0];
    queue.Create(endpoint.ctx, initiator);
    initiator.tpHandle = FindCtp(endpoint.ctx, local.addr.eid, desc[1].addr.eid);
    queue.Import(endpoint.ctx, initiator, desc[1].jetty[0]);
    std::printf("[npu] Host Jetty imported tpn=%u SQ=%u CQ=%u\n", queue.tpn, queue.sqDepth, queue.cqDepth);

    Bytes expected(local.dst.size, 0xa5);
    Upload(local.dst, expected);
    Launch launch;
    launch.Run(opt, endpoint, desc);
    FillBlocks(expected, opt, opt.DstStride());
    Verify("dst", local.dst, expected, opt.DstStride());
    std::puts("[npu] Host READ verified, HBM padding and guard intact");
    launch.Close();
    CHECK(RaCtxQpUnimport(endpoint.ctx, queue.imported));
    CHECK(RaCtxQpDestroy(queue.qpHandle));
    CHECK(RaCtxCqDestroy(endpoint.ctx, queue.cqHandle));
    endpoint.dst.Release();
    CHECK(RaCtxDeinit(endpoint.ctx));
    device.Close();
    CHECK(aclFinalize());
}

} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    try {
        Require(argc == 8, "usage: bench host|read PHYSICAL_NPU NPU_EID HOST_DEVICE HOST_EID TOUCH_CPU NODE");
        const std::string mode = argv[1];
        Require(mode == "host" || mode == "read", "expected host or read");
        const int physical = Number(argv[2], 0, 65535);
        const int touchCpu = Number(argv[6], 0, CPU_SETSIZE - 1);
        const int node = Number(argv[7], 0, 65535);
        Options opt{};
#ifdef AIV_READ_BENCH
        opt.mode = "read";
        opt.blocks = 8192;
        opt.batch = 128;
#else
        opt.mode = "read4k";
#endif
        Require(inet_pton(AF_INET6, argv[3], opt.eid[0].raw) == 1, "invalid NPU EID");
        Require(inet_pton(AF_INET6, argv[5], opt.eid[1].raw) == 1, "invalid Host EID");
        std::printf("[config] mode=%s physical=%d npu_eid=%s launch_cpu=%d touch_cpu=%d node=%d\n",
                    argv[1], physical, argv[3], sched_getcpu(), touchCpu, node);
        EndpointDesc desc[2]{};
        desc[1].addr.eid = opt.eid[1];
        HostTarget host;
        host.Open(argv[4], desc[1]);
        host.Register(desc[1].src, opt, touchCpu, node);
        host.Prepare(desc[1], opt.eid[0]);
        if (mode == "read") ReadIntoHbm(physical, opt, desc);
        host.Verify();
        host.Close();
        std::printf("[PASS] %s\n", argv[1]);
        return 0;
    } catch (const std::exception& error) {
        // Each trial owns the process. Avoid partial teardown after any driver error.
        std::fprintf(stderr, "[FAIL] %s\n", error.what());
        std::fflush(nullptr);
        std::_Exit(1);
    }
}
