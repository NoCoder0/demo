#pragma once
#include <chrono>
#include <thread>
#include <acl/acl.h>
#include <runtime/dev.h>
#include <rt_external_device.h>
#include <hccp.h>
#include <hccp_ctx.h>
#include <hccp_async.h>
#include <hccp_async_ctx.h>
#include "source.h"

namespace h2d {
class Device {
    struct Channel {
        void* jfc = nullptr;
        void* jetty = nullptr;
        void* imported = nullptr;
        CqInfoT cq{};
        QpCreateInfo qp{};
    };

    int32_t logical_ = -1;
    bool acl_ = false, bound_ = false, net_ = false, ra_ = false;
    RaInitConfig raConfig_{};
    HccpDevEidInfo address_{};
    void* ctx_ = nullptr;
    void* allocation_ = nullptr;
    uint64_t dst_ = 0;
    Channel channels_[kCores]{};

    void SelectEid(const Options& opt)
    {
        RaInfo info{NETWORK_OFFLINE, raConfig_.phyId};
        unsigned count = 0;
        H2D_CHECK(RaGetDevEidInfoNum(info, &count));
        Require(count && count <= 4096, "bad NPU EID count");
        std::vector<HccpDevEidInfo> entries(count);
        H2D_CHECK(RaGetDevEidInfoList(info, entries.data(), &count));
        Require(count && count <= entries.size(), "invalid NPU EID list");
        unsigned matches = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto& item = entries[i];
            if (opt.mode != "list" && std::memcmp(item.eid.raw, opt.npuEid.data(), 16)) continue;
            std::printf("[npu] device=%.*s index=%u eid=%s\n", int(sizeof(item.name)), item.name,
                        item.eidIndex, Address(item.eid.raw).c_str());
            address_ = item;
            ++matches;
        }
        Require(opt.mode == "list" || matches == 1, "missing or ambiguous NPU EID");
    }

    void AllocateHbm(size_t bytes)
    {
        H2D_CHECK(aclrtMalloc(&allocation_, bytes + 4095, ACL_MEM_MALLOC_HUGE_ONLY));
        dst_ = AlignUp(reinterpret_cast<uint64_t>(allocation_), 4096);
        rtMemUbTokenInfo svm{dst_, bytes, 0, 0};
        H2D_CHECK(rtUbDevQueryInfo(QUERY_PROCESS_TOKEN, &svm));
        // SVM manages the local destination. Only the Host segment goes into a READ WQE.
        Require((svm.tokenId >> 8) <= 0xfffffu, "unexpected HBM SVM token ID");
    }

    void Create(Channel& ch)
    {
        ch.cq.in.depth = kCqSlots;
        ch.cq.in.ub.mode = JFC_MODE_USER_CTL_NORMAL;
        H2D_CHECK(RaCtxCqCreate(ctx_, &ch.cq, &ch.jfc));
        Require(ch.jfc, "missing JFC");

        QpCreateAttr spec{};
        spec.scqHandle = spec.rcqHandle = spec.srqHandle = ch.jfc;
        spec.sqDepth = kSqWr;
        spec.rqDepth = 64;
        spec.transportMode = CONN_RM;
        spec.ub.mode = JETTY_MODE_USER_CTL_NORMAL;
        spec.ub.flag.bs.shareJfr = 1;
        spec.ub.jfsFlag.bs.errorSuspend = 1;
        spec.ub.rnrRetry = 7;
        spec.ub.errTimeout = 16;
        spec.ub.tokenValue = Token();
        H2D_CHECK(RaCtxQpCreate(ctx_, &spec, &ch.qp, &ch.jetty));
        const auto& sq = ch.qp.ub;
        const auto& cq = ch.cq.out;
        Require(ch.jetty && sq.wqebbSize == kLine && cq.cqeSize == kLine,
                "expected a Jetty with 64-byte WQEBBs and CQEs");
        Require(sq.sqBuffVa && sq.dbAddr && cq.bufAddr && cq.swdbAddr &&
                ((sq.sqBuffVa | cq.bufAddr) & 63u) == 0 && ((sq.dbAddr | cq.swdbAddr) & 3u) == 0,
                "missing or misaligned queue or doorbell");
    }

    unsigned QueryPaths(const Eid& peer, HccpTpInfo* paths)
    {
        using namespace std::chrono_literals;
        GetTpCfg query{};
        query.localEid = address_.eid;
        std::memcpy(query.peerEid.raw, peer.data(), peer.size());
        query.transMode = CONN_RM;
        query.flag.bs.ctp = 1;
        unsigned count = kCores;
        void* request = nullptr;
        H2D_CHECK(RaGetTpInfoListAsync(ctx_, &query, paths, &count, &request));
        if (!request) Stop("missing CTP query handle");
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        AsyncReqResult result{};
        for (;;) {
            int rc = RaGetAsyncReqResult(request, &result);
            if (rc == 0) break;
            if (rc != OTHERS_EAGAIN) Stop("RaGetAsyncReqResult", rc);
            if (std::chrono::steady_clock::now() >= deadline) Stop("NPU CTP timeout");
            std::this_thread::sleep_for(1ms);
        }
        Check(result.reqResult, "NPU CTP query");
        Require(count && count <= kCores, "no NPU CTP for EID pair");
        return count;
    }

    void Import(uint32_t core, const Source& host, uint64_t path, Request& r)
    {
        auto& ch = channels_[core];
        const auto& peer = host.Peer(core);
        // The HCCP UB key includes native ABI padding after the transport mode.
        struct Key {
            urma_jetty_id_t id;
            urma_transport_mode_t mode;
        };
        Key key{};
        key.id = peer.jetty->jetty_id;
        key.mode = URMA_TM_RM;
        QpImportInfoT link{};
        static_assert(sizeof(Key) <= sizeof(link.in.key.value));
        Require(ch.qp.key.size == sizeof(Key) && path, "Jetty key ABI or CTP handle mismatch");
        link.in.key.size = sizeof(Key);
        std::memcpy(link.in.key.value, &key, sizeof(Key));
        auto& target = link.in.ub;
        target.mode = JETTY_IMPORT_MODE_EXP;
        target.type = TARGET_TYPE_JETTY;
        target.policy = JETTY_GRP_POLICY_RR;
        target.tokenValue = peer.token;
        target.flag.bs.tokenPolicy = TOKEN_POLICY_PLAIN_TEXT;
        target.tpType = URMA_CTP;
        target.expImportCfg.tpHandle = path;
        target.expImportCfg.peerTpHandle = peer.tp;
        target.expImportCfg.txPsn = 1 + Token() % 0xffffffu;
        target.expImportCfg.rxPsn = 1; // passive Host RM target
        H2D_CHECK(RaCtxQpImport(ctx_, &link, &ch.imported));
        Require(ch.imported && link.out.ub.tpn <= 0xffffffu, "bad imported Jetty or TPN");

        r.sq = ch.qp.ub.sqBuffVa;
        r.sqDb = ch.qp.ub.dbAddr;
        r.cq = ch.cq.out.bufAddr;
        r.cqDb = ch.cq.out.swdbAddr;
        r.tpn = link.out.ub.tpn;
        host.SetRemote(r);
        std::printf("[core%u] jetty=%u host_jetty=%u tpn=%u sq=%u cq=%u\n", core,
                    ch.qp.ub.id, key.id.id, r.tpn, kSqSlots, kCqSlots);
    }

public:
    Device() = default;
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    void Open(const Options& opt)
    {
        using namespace std::chrono_literals;
        H2D_CHECK(aclInit(nullptr));
        acl_ = true;
        H2D_CHECK(aclrtGetLogicDevIdByPhyDevId(opt.physical, &logical_));
        H2D_CHECK(aclrtSetDevice(logical_));
        bound_ = true;
        int32_t physical = -1;
        H2D_CHECK(aclrtGetPhyDevIdByLogicDevId(logical_, &physical));
        Require(physical == opt.physical, "unexpected NPU mapping");
        std::printf("[npu] physical=%d logical=%d\n", physical, logical_);
        constexpr char option[] = "--hdcType=18";
        rtProcExtParam arg{option, sizeof(option) - 1};
        rtNetServiceOpenArgs args{&arg, 1};
        H2D_CHECK(rtOpenNetService(&args));
        net_ = true;
        raConfig_.phyId = physical;
        raConfig_.nicPosition = NETWORK_OFFLINE;
        raConfig_.hdcType = 18;
        raConfig_.enableHdcAsync = true;
        const auto deadline = std::chrono::steady_clock::now() + 15s;
        int rc;
        while ((rc = RaInit(&raConfig_)) == SOCK_EAGAIN && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(50ms);
        Check(rc, "RaInit");
        ra_ = true;
        SelectEid(opt);
    }

    Jobs Connect(const Options& opt, const Source& host, const Buffers& sizes)
    {
        CtxInitCfg cfg{NETWORK_OFFLINE};
        CtxInitAttr attr{};
        attr.phyId = raConfig_.phyId;
        attr.ub.eid = address_.eid;
        attr.ub.eidIndex = address_.eidIndex;
        H2D_CHECK(RaCtxInit(&cfg, &attr, &ctx_));
        AllocateHbm(sizes.hbmSize);
        for (auto& ch : channels_) Create(ch);
        const auto& a = channels_[0];
        const auto& b = channels_[1];
        Require(a.qp.ub.id != b.qp.ub.id && a.qp.ub.sqBuffVa != b.qp.ub.sqBuffVa &&
                a.cq.out.bufAddr != b.cq.out.bufAddr && a.qp.ub.dbAddr != b.qp.ub.dbAddr &&
                a.cq.out.swdbAddr != b.cq.out.swdbAddr, "AIV cores must own separate queues");

        HccpTpInfo paths[kCores]{};
        const unsigned count = QueryPaths(opt.hostEid, paths);
        std::printf("[npu] HBM SVM ready, ctp_count=%u\n", count);
        Jobs jobs{};
        for (uint32_t i = 0; i < kCores; ++i)
            Import(i, host, paths[i % count].tpHandle, jobs[i].request);
        return jobs;
    }

    uint64_t Destination() const { return dst_; }

    ~Device()
    {
        for (auto& ch : channels_)
            if (ch.imported) H2D_FINISH(RaCtxQpUnimport(ctx_, ch.imported));
        for (auto& ch : channels_) {
            if (ch.jetty) H2D_FINISH(RaCtxQpDestroy(ch.jetty));
            if (ch.jfc) H2D_FINISH(RaCtxCqDestroy(ctx_, ch.jfc));
        }
        if (allocation_) H2D_FINISH(aclrtFree(allocation_));
        if (ctx_) H2D_FINISH(RaCtxDeinit(ctx_));
        if (ra_) H2D_FINISH(RaDeinit(&raConfig_));
        if (net_) H2D_FINISH(rtCloseNetService());
        if (bound_) H2D_FINISH(aclrtResetDevice(logical_));
        if (acl_) H2D_FINISH(aclFinalize());
    }
};
} // namespace h2d
