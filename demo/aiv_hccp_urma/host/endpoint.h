#pragma once
#include <condition_variable>
#include <mutex>
#include <random>

#include "device.h"
#include "hccp_async.h"
#include "hccp_async_ctx.h"

namespace {

// Only descriptors cross the rendezvous. Each worker retains its own RA handles.
struct Region {
    uint64_t va, size;
    MemKey key;
    uint32_t tid, token; // Remote access to device HBM uses the process token.
};

struct JettyDesc {
    QpKey key;
    uint32_t token, psn;
    uint64_t tpHandle;
};

struct EndpointDesc {
    HccpDevEidInfo addr;
    Region src, dst;
    JettyDesc jetty[2];
};

[[noreturn]] void UnsafeToRelease(const char* why)
{
    // A timed-out async request or DMA may still reference either endpoint.
    // Neither worker may unwind through manual frees. Let the driver reclaim the process.
    std::fprintf(stderr, "[FAIL] %s; outstanding work, skipping manual frees\n", why);
    std::fflush(nullptr);
    std::_Exit(2);
}

class Rendezvous {
    std::mutex mu;
    std::condition_variable cv;
    unsigned generation = 0;
    bool waiting = false, aborted = false;

public:
    void Abort()
    {
        std::lock_guard<std::mutex> lock(mu);
        aborted = true;
        cv.notify_all();
    }

    void Wait()
    {
        std::unique_lock<std::mutex> lock(mu);
        Require(!aborted, "peer aborted");
        if (waiting) {
            waiting = false;
            ++generation;
            cv.notify_one();
        } else {
            const unsigned before = generation;
            waiting = true;
            if (!cv.wait_for(lock, 75s, [&] { return aborted || before != generation; }))
                UnsafeToRelease("rank rendezvous timed out");
            Require(!aborted, "peer aborted");
        }
    }
};

struct Exchange {
    EndpointDesc desc[2]{};
    Rendezvous phase, stopped, detached;
};

struct Segment {
    void *base = nullptr, *local = nullptr, *tokenHandle = nullptr, *imported = nullptr;

    void Register(void* ctx, Region& region, uint64_t bytes)
    {
        // Keep all registered pages within this allocation, including its last page.
        constexpr uint64_t mask = 4095;
        region.size = (bytes + 64 + mask) & ~mask; // reserve an end guard even for 4 KiB transfers
        CHECK(aclrtMalloc(&base, region.size + mask, ACL_MEM_MALLOC_HUGE_ONLY));
        region.va = (reinterpret_cast<uint64_t>(base) + mask) & ~mask;

        HccpTokenId id{};
        CHECK(RaCtxTokenIdAlloc(ctx, &id, &tokenHandle));
        MrRegInfoT mr{};
        mr.in.mem = {region.va, region.size};
        auto& ub = mr.in.ub;
        ub.flags.bs.tokenPolicy = MEM_SEG_TOKEN_PLAIN_TEXT;
        ub.flags.bs.tokenIdValid = 1;
        ub.flags.bs.nonPin = 1;
        ub.flags.bs.access = MEM_SEG_ACCESS_READ | MEM_SEG_ACCESS_WRITE;
        ub.tokenIdHandle = tokenHandle;
        ub.tokenValue = std::random_device{}();
        CHECK(RaCtxLmemRegister(ctx, &mr, &local));
        region.key = mr.out.key;
        Require(region.key.size <= sizeof(region.key.value), "bad memory key length");

        rtMemUbTokenInfo process{region.va, region.size, 0, 0};
        CHECK(rtUbDevQueryInfo(QUERY_PROCESS_TOKEN, &process));
        // Raw RTS encoding, unlike hcomm's RtsUbDevQueryInfo wrapper.
        region.tid = process.tokenId >> 8;
        region.token = process.tokenValue;
        Require(region.tid <= 0xfffff, "HBM token ID exceeds WQE field");
    }

    void Import(void* ctx, const Region& peer)
    {
        if (!peer.key.size) return;
        MrImportInfoT mr{};
        mr.in.key = peer.key;
        mr.in.ub.flags.bs.access = MEM_SEG_ACCESS_READ | MEM_SEG_ACCESS_WRITE;
        mr.in.ub.tokenValue = peer.token;
        CHECK(RaCtxRmemImport(ctx, &mr, &imported));
    }

    void Release(void* ctx)
    {
        if (local) CHECK(RaCtxLmemUnregister(ctx, local));
        if (tokenHandle) CHECK(RaCtxTokenIdFree(ctx, tokenHandle));
        if (base) CHECK(aclrtFree(base));
    }
};

struct Queue {
    void *cqHandle = nullptr, *qpHandle = nullptr, *imported = nullptr;
    CqInfoT cq{};
    QpCreateInfo qp{};
    unsigned sqDepth = 0, cqDepth = 0, tpn = 0;

    void Create(void* ctx, JettyDesc& desc)
    {
#ifdef AIV_BENCH_DEFER
        cq.in.depth = 32768; // Match the HCOMM benchmark ring capacities.
#else
        cq.in.depth = 64;
#endif
        cq.in.ub.mode = JFC_MODE_USER_CTL_NORMAL;
        CHECK(RaCtxCqCreate(ctx, &cq, &cqHandle));
        QpCreateAttr attr{};
        attr.scqHandle = attr.rcqHandle = attr.srqHandle = cqHandle;
#ifdef AIV_BENCH_DEFER
        attr.sqDepth = 8192;
#else
        attr.sqDepth = 128;
#endif
        attr.rqDepth = 64;
        attr.transportMode = CONN_RM;
        attr.ub.mode = JETTY_MODE_USER_CTL_NORMAL;
        attr.ub.flag.bs.shareJfr = 1;
        attr.ub.jfsFlag.bs.errorSuspend = 1;
        attr.ub.rnrRetry = 7;
        attr.ub.errTimeout = 16;
        desc.token = attr.ub.tokenValue = std::random_device{}();
        CHECK(RaCtxQpCreate(ctx, &attr, &qp, &qpHandle));
        Require(cqHandle && qpHandle, "missing Jetty or JFC handle");
        desc.key = qp.key;
        Require(desc.key.size && desc.key.size <= sizeof(desc.key.value), "bad Jetty key length");
        Require(qp.ub.wqebbSize == 64 && cq.out.cqeSize == 64, "expected 64B WQEBB and CQE");
        Require(qp.ub.sqBuffVa && cq.out.bufAddr && qp.ub.dbAddr && cq.out.swdbAddr, "missing queue or DB");
        Require(!((qp.ub.sqBuffVa | cq.out.bufAddr) & 63) && !((qp.ub.dbAddr | cq.out.swdbAddr) & 3),
                "bad queue or DB alignment");
        // This URMA ABI reserves four WQEBBs per SQ work request.
        sqDepth = attr.sqDepth * 4;
        cqDepth = cq.in.depth;
        Require(sqDepth > 128 && !(sqDepth & (sqDepth - 1)) && cqDepth && !(cqDepth & (cqDepth - 1)),
                "invalid ring geometry");
        desc.psn = 1 + std::random_device{}() % 0xffffff;
    }

    void Import(void* ctx, const JettyDesc& self, const JettyDesc& peer)
    {
        QpImportInfoT info{};
        info.in.key = peer.key;
        auto& ub = info.in.ub;
        ub.mode = JETTY_IMPORT_MODE_EXP;
        ub.tokenValue = peer.token;
        ub.policy = JETTY_GRP_POLICY_RR;
        ub.type = TARGET_TYPE_JETTY;
        ub.flag.bs.tokenPolicy = TOKEN_POLICY_PLAIN_TEXT;
        ub.tpType = 1; // CTP
        auto& route = ub.expImportCfg;
        route.tpHandle = self.tpHandle;
        route.peerTpHandle = peer.tpHandle;
        route.txPsn = self.psn;
        route.rxPsn = peer.psn;
        route.tag = 0;
        CHECK(RaCtxQpImport(ctx, &info, &imported));
        Require(imported, "missing imported Jetty handle");
        tpn = info.out.ub.tpn;
        Require(tpn <= 0xffffff, "TPN exceeds WQE field");
    }
};

uint64_t FindCtp(void* ctx, HccpEid local, HccpEid peer)
{
    GetTpCfg cfg{};
    cfg.flag.bs.ctp = 1;
    cfg.transMode = CONN_RM;
    cfg.localEid = local;
    cfg.peerEid = peer;
    HccpTpInfo tp{};
    unsigned count = 1;
    void* request = nullptr;
    CHECK(RaGetTpInfoListAsync(ctx, &cfg, &tp, &count, &request));
    AsyncReqResult result{};
    auto deadline = std::chrono::steady_clock::now() + 10s;
    int rc;
    while ((rc = RaGetAsyncReqResult(request, &result)) == OTHERS_EAGAIN) {
        if (std::chrono::steady_clock::now() >= deadline) UnsafeToRelease("CTP query timeout");
        std::this_thread::sleep_for(1ms);
    }
    Check(rc, "RaGetAsyncReqResult");
    Check(result.reqResult, "CTP query");
    Require(count == 1 && tp.tpHandle, "no CTP for selected EID pair");
    return tp.tpHandle;
}

struct Endpoint {
    void* ctx = nullptr;
    Segment src{}, dst{};
    Queue queues[2]{};

    void Connect(Device& dev, Exchange& exchange)
    {
        auto& here = exchange.desc[dev.rank];
        const auto& peer = exchange.desc[1 - dev.rank];
        const auto& opt = dev.opt;
        CtxInitCfg cfg{NETWORK_OFFLINE};
        CtxInitAttr attr{};
        attr.phyId = dev.ra.phyId;
        attr.ub.eidIndex = here.addr.eidIndex;
        attr.ub.eid = here.addr.eid;
        CHECK(RaCtxInit(&cfg, &attr, &ctx));
        src.Register(ctx, here.src, opt.blocks * opt.SrcStride());
        dst.Register(ctx, here.dst, opt.blocks * opt.DstStride());
        std::printf("[r%d] registered src/dst key bytes=%u/%u HBM process token ready\n",
                    dev.rank, here.src.key.size, here.dst.key.size);
        for (unsigned i = 0; i < opt.cores; ++i) {
            auto& q = queues[i];
            q.Create(ctx, here.jetty[i]);
            if (i) {
                const Queue& first = queues[0];
                Require(q.qp.ub.id != first.qp.ub.id && q.qp.ub.sqBuffVa != first.qp.ub.sqBuffVa &&
                        q.cq.out.bufAddr != first.cq.out.bufAddr, "cores must own distinct queue pairs");
            }
            std::printf("[r%d] jetty%u id=%u key=%u B SQ=%u x 64 CQ=%u x 64 DBs valid\n",
                        dev.rank, i, q.qp.ub.id, q.qp.key.size, q.sqDepth, q.cqDepth);
        }
        exchange.phase.Wait(); // Both EIDs and local resources are available.
        for (unsigned i = 0; i < opt.cores; ++i)
            here.jetty[i].tpHandle = FindCtp(ctx, here.addr.eid, peer.addr.eid);
        exchange.phase.Wait(); // Both sets of TP handles and PSNs are available.
        src.Import(ctx, peer.src);
        dst.Import(ctx, peer.dst);
        for (unsigned i = 0; i < opt.cores; ++i) {
            queues[i].Import(ctx, here.jetty[i], peer.jetty[i]);
            std::printf("[r%d] jetty%u CTP/RM imported tpn=%u\n", dev.rank, i, queues[i].tpn);
        }
        exchange.phase.Wait();
    }

    void Close(Exchange& exchange)
    {
        exchange.stopped.Wait(); // Also reached after a peer abort, never during an active kernel.
        for (auto& q : queues)
            if (q.imported) CHECK(RaCtxQpUnimport(ctx, q.imported));
        for (auto* seg : {&src, &dst})
            if (seg->imported) CHECK(RaCtxRmemUnimport(ctx, seg->imported));
        exchange.detached.Wait();
        for (auto& q : queues) {
            if (q.qpHandle) CHECK(RaCtxQpDestroy(q.qpHandle));
            if (q.cqHandle) CHECK(RaCtxCqDestroy(ctx, q.cqHandle));
        }
        src.Release(ctx);
        dst.Release(ctx);
        if (ctx) CHECK(RaCtxDeinit(ctx));
    }
};
} // namespace
