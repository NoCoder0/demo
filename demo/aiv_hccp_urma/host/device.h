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
    long value = std::strtol(arg, &end, 10);
    Require(end != arg && !*end && low <= value && value <= high, "argument out of range");
    return static_cast<int>(value);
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
    if (auto* eidOverride = std::getenv("EID0")) opt.eid[0] = eidOverride;
    if (auto* eidOverride = std::getenv("EID1")) opt.eid[1] = eidOverride;
    return opt;
}

std::string EidString(const HccpEid& eid)
{
    char eidText[INET6_ADDRSTRLEN]{};
    Require(inet_ntop(AF_INET6, eid.raw, eidText, sizeof(eidText)), "invalid EID");
    return eidText;
}

struct Device {
    int rank;
    const Options& opt;
    bool bound = false, service = false, started = false;
    RaInitConfig raConfig{};

    HccpDevEidInfo Open()
    {
        CHECK(aclrtSetDevice(opt.device[rank]));
        bound = true;
        int32_t physicalDeviceId = -1;
        CHECK(aclrtGetPhyDevIdByLogicDevId(opt.device[rank], &physicalDeviceId));
        Require(physicalDeviceId >= 0, "invalid physical ID");
        raConfig.phyId = physicalDeviceId;
        constexpr char hdcTypeArg[] = "--hdcType=18";
        rtProcExtParam serviceParam{hdcTypeArg, sizeof(hdcTypeArg) - 1};
        rtNetServiceOpenArgs serviceArgs{&serviceParam, 1};
        CHECK(rtOpenNetService(&serviceArgs));
        service = true;
        raConfig.nicPosition = NETWORK_OFFLINE;
        raConfig.hdcType = 18; // PID_HDC_TYPE
        raConfig.enableHdcAsync = true;
        std::printf("[r%d] logical=%d physical=%u RaInit\n", rank, opt.device[rank], raConfig.phyId);
        auto deadline = std::chrono::steady_clock::now() + 15s;
        int rc;
        while ((rc = RaInit(&raConfig)) == SOCK_EAGAIN && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(50ms);
        Check(rc, "RaInit");
        started = true;

        unsigned eidCount = 0;
        RaInfo raInfo{NETWORK_OFFLINE, raConfig.phyId};
        CHECK(RaGetDevEidInfoNum(raInfo, &eidCount));
        Require(eidCount && eidCount <= 4096, "invalid EID count");
        std::vector<HccpDevEidInfo> eidEntries(eidCount);
        CHECK(RaGetDevEidInfoList(raInfo, eidEntries.data(), &eidCount));
        Require(eidCount && eidCount <= eidEntries.size(), "invalid EID list");

        const auto& requestedEidText = opt.eid[rank];
        HccpEid requestedEid{};
        if (opt.mode != "list" && !requestedEidText.empty()) {
            Require(inet_pton(AF_INET6, requestedEidText.c_str(), requestedEid.raw) == 1, "invalid EID override");
        }
        unsigned selectedEntryIndex = eidCount;
        for (unsigned entryIndex = 0; entryIndex < eidCount; ++entryIndex) {
            const auto& candidate = eidEntries[entryIndex];
            if (opt.mode == "list")
                std::printf("[r%d] %.*s index=%u eid=%s type=%u die=%u\n", rank, int(sizeof(candidate.name)),
                            candidate.name, candidate.eidIndex, EidString(candidate.eid).c_str(),
                            candidate.type, candidate.dieId);
            // The tested 950DT pair used port d1e5, index 2. A successful
            // CTP import alone cannot establish that an arbitrary EID supports HBM DMA.
            const std::string portName(candidate.name, strnlen(candidate.name, sizeof(candidate.name)));
            const bool matchesPreset = candidate.dieId == 1 && candidate.eidIndex == 2 &&
                                       portName.size() >= 4 && portName.compare(portName.size() - 4, 4, "d1e5") == 0;
            if (requestedEidText.empty() ? matchesPreset : !std::memcmp(candidate.eid.raw, requestedEid.raw, 16)) {
                selectedEntryIndex = entryIndex;
            }
        }
        if (opt.mode == "list") {
            std::printf("[r%d] EID count=%u\n", rank, eidCount);
            return {};
        }
        Require(selectedEntryIndex < eidCount, "EID unavailable, run list and set EID0 and EID1");
        const auto& selectedEntry = eidEntries[selectedEntryIndex];
        std::printf("[r%d] selected EID=%s index=%u of %u\n", rank,
                    EidString(selectedEntry.eid).c_str(), selectedEntry.eidIndex, eidCount);
        return selectedEntry;
    }

    void Close()
    {
        if (started) CHECK(RaDeinit(&raConfig));
        if (service) CHECK(rtCloseNetService());
        if (bound) CHECK(aclrtResetDevice(opt.device[rank]));
    }
};
} // namespace
