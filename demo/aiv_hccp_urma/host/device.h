#pragma once

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "acl/acl.h"
#include "runtime/dev.h"
#include "rt_external_device.h"
#include "hccp.h"
#include "hccp_ctx.h"

namespace {
using namespace std::chrono_literals;

void Check(int rc, const char* call)
{
    if (rc) throw std::runtime_error(std::string(call) + " rc=" + std::to_string(rc));
}
#define CHECK(call) Check((call), #call)

void Require(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}

int Number(const char* arg, int low, int high)
{
    char* end = nullptr;
    long v = std::strtol(arg, &end, 10);
    Require(end != arg && !*end && low <= v && v <= high, "argument out of range");
    return static_cast<int>(v);
}

struct Options {
    std::string mode;
    int device[2];
    unsigned cores = 1, blocks = 1, batch = 1;
    std::string eid[2];
    bool Page() const { return mode == "read4k" || mode == "write4k"; }
    bool Write() const { return mode == "write4k" || mode == "write"; }
    unsigned Bytes() const { return Page() ? 4096 : 656; }
    unsigned SrcStride() const { return Page() ? 4096 : 2048; }
    unsigned DstStride() const { return Page() ? 4096 : 1024; }
};

Options Parse(int argc, char** argv)
{
    Require(argc >= 4 && argc <= 7,
            "usage: udma_demo list|link|read4k|write4k|read|write dev0 dev1 [cores [blocks [batch]]]");
    Options opt{};
    opt.mode = argv[1];
    opt.device[0] = Number(argv[2], 0, 65535);
    opt.device[1] = Number(argv[3], 0, 65535);
    Require(opt.device[0] != opt.device[1], "two distinct devices required");
    Require(opt.mode == "list" || opt.mode == "link" || opt.Page() ||
            opt.mode == "read" || opt.mode == "write", "invalid mode");
    Require(opt.mode != "list" || argc == 4, "list only needs device IDs");
    Require(opt.mode != "link" || argc <= 5, "link only accepts an optional core count");
    if (argc > 4) opt.cores = Number(argv[4], 1, 2);
    opt.blocks = argc > 5 ? Number(argv[5], opt.cores, 8192) : opt.cores;
    if (argc > 6) opt.batch = Number(argv[6], 1, 128);
    Require(!opt.Page() || argc == 4, "4K mode uses a single WQE");
    if (auto* e = std::getenv("EID0")) opt.eid[0] = e;
    if (auto* e = std::getenv("EID1")) opt.eid[1] = e;
    return opt;
}

std::string EidString(const HccpEid& eid)
{
    char buf[INET6_ADDRSTRLEN]{};
    Require(inet_ntop(AF_INET6, eid.raw, buf, sizeof(buf)), "invalid EID");
    return buf;
}

struct Device {
    int rank;
    const Options& opt;
    bool bound = false, service = false, started = false;
    RaInitConfig ra{};

    HccpDevEidInfo Open()
    {
        CHECK(aclrtSetDevice(opt.device[rank]));
        bound = true;
        int32_t physical = -1;
        CHECK(aclrtGetPhyDevIdByLogicDevId(opt.device[rank], &physical));
        Require(physical >= 0, "invalid physical ID");
        ra.phyId = physical;
        constexpr char flag[] = "--hdcType=18";
        rtProcExtParam param{flag, sizeof(flag) - 1};
        rtNetServiceOpenArgs args{&param, 1};
        CHECK(rtOpenNetService(&args));
        service = true;
        ra.nicPosition = NETWORK_OFFLINE;
        ra.hdcType = 18; // PID_HDC_TYPE
        ra.enableHdcAsync = true;
        std::printf("[r%d] logical=%d physical=%u RaInit\n", rank, opt.device[rank], ra.phyId);
        auto deadline = std::chrono::steady_clock::now() + 15s;
        int rc;
        while ((rc = RaInit(&ra)) == SOCK_EAGAIN && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(50ms);
        Check(rc, "RaInit");
        started = true;
        unsigned n = 0;
        RaInfo info{NETWORK_OFFLINE, ra.phyId};
        CHECK(RaGetDevEidInfoNum(info, &n));
        Require(n && n <= 4096, "invalid EID count");
        std::vector<HccpDevEidInfo> list(n);
        CHECK(RaGetDevEidInfoList(info, list.data(), &n));
        Require(n && n <= list.size(), "invalid EID list");
        const auto& want = opt.eid[rank];
        HccpEid specified{};
        if (opt.mode != "list" && !want.empty()) Require(inet_pton(AF_INET6, want.c_str(), specified.raw) == 1, "invalid EID override");
        unsigned selected = n;
        for (unsigned i = 0; i < n; ++i) {
            const auto& e = list[i];
            if (opt.mode == "list")
                std::printf("[r%d] %.*s index=%u eid=%s type=%u die=%u\n", rank, int(sizeof(e.name)),
                            e.name, e.eidIndex, EidString(e.eid).c_str(), e.type, e.dieId);
            // The tested 950DT pair used port d1e5, index 2. A successful
            // CTP import alone cannot establish that an arbitrary EID supports HBM DMA.
            const std::string name(e.name, strnlen(e.name, sizeof(e.name)));
            const bool preset = e.dieId == 1 && e.eidIndex == 2 && name.size() >= 4 &&
                                name.compare(name.size() - 4, 4, "d1e5") == 0;
            if (want.empty() ? preset : !std::memcmp(e.eid.raw, specified.raw, 16)) selected = i;
        }
        if (opt.mode == "list") {
            std::printf("[r%d] EID count=%u\n", rank, n);
            return {};
        }
        Require(selected < n, "EID unavailable, run list and set EID0 and EID1");
        const auto& e = list[selected];
        std::printf("[r%d] selected EID=%s index=%u of %u\n", rank, EidString(e.eid).c_str(), e.eidIndex, n);
        return e;
    }

    void Close()
    {
        if (started) CHECK(RaDeinit(&ra));
        if (service) CHECK(rtCloseNetService());
        if (bound) CHECK(aclrtResetDevice(opt.device[rank]));
    }
};
} // namespace
