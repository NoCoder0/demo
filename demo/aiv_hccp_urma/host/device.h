#pragma once

#include <arpa/inet.h>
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
    HccpEid eid[2]{};
    bool Page() const { return mode == "read4k" || mode == "write4k"; }
    bool Write() const { return mode == "write4k" || mode == "write"; }
    unsigned Bytes() const { return Page() ? 4096 : 656; }
    unsigned SrcStride() const { return Page() ? 4096 : 2048; }
    unsigned DstStride() const { return Page() ? 4096 : 1024; }
};

Options Parse(int argc, const char* const* argv)
{
    constexpr auto usage =
        "usage: udma_demo list DEV0 DEV1\n"
        "       udma_demo link DEV0 DEV1 EID0 EID1 [CORES]\n"
        "       udma_demo read4k|write4k DEV0 DEV1 EID0 EID1\n"
        "       udma_demo read|write DEV0 DEV1 EID0 EID1 [CORES [BLOCKS [BATCH]]]";
    Require(argc >= 4 && argc <= 9, usage);
    Options opt{};
    opt.mode = argv[1];
    opt.device[0] = Number(argv[2], 0, 65535);
    opt.device[1] = Number(argv[3], 0, 65535);
    Require(opt.device[0] != opt.device[1], "two distinct devices required");
    if (opt.mode == "list") {
        Require(argc == 4, usage);
        return opt;
    }
    Require(opt.mode == "link" || opt.Page() || opt.mode == "read" || opt.mode == "write", usage);
    Require(argc >= 6 && (!opt.Page() || argc == 6) && (opt.mode != "link" || argc <= 7), usage);
    Require(inet_pton(AF_INET6, argv[4], opt.eid[0].raw) == 1, "invalid EID0, expected an IPv6 address");
    Require(inet_pton(AF_INET6, argv[5], opt.eid[1].raw) == 1, "invalid EID1, expected an IPv6 address");
    if (argc > 6) opt.cores = Number(argv[6], 1, 2);
    opt.blocks = argc > 7 ? Number(argv[7], opt.cores, 8192) : opt.cores;
    if (argc > 8) opt.batch = Number(argv[8], 1, 128);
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

    void Open()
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
    }

    std::vector<HccpDevEidInfo> EnumerateEids() const
    {
        unsigned eidCount = 0;
        RaInfo raInfo{NETWORK_OFFLINE, raConfig.phyId};
        CHECK(RaGetDevEidInfoNum(raInfo, &eidCount));
        Require(eidCount && eidCount <= 4096, "invalid EID count");
        std::vector<HccpDevEidInfo> eidEntries(eidCount);
        CHECK(RaGetDevEidInfoList(raInfo, eidEntries.data(), &eidCount));
        Require(eidCount && eidCount <= eidEntries.size(), "invalid EID list");
        eidEntries.resize(eidCount);
        return eidEntries;
    }

    void PrintEids(const std::vector<HccpDevEidInfo>& entries) const
    {
        for (const auto& entry : entries) {
            std::printf("[r%d] %.*s index=%u eid=%s type=%u die=%u\n", rank, int(sizeof(entry.name)),
                        entry.name, entry.eidIndex, EidString(entry.eid).c_str(), entry.type, entry.dieId);
        }
        std::printf("[r%d] EID count=%zu\n", rank, entries.size());
    }

    HccpDevEidInfo LookupEid(const std::vector<HccpDevEidInfo>& entries) const
    {
        const auto& requested = opt.eid[rank];
        const HccpDevEidInfo* match = nullptr;
        for (const auto& entry : entries) {
            if (std::memcmp(entry.eid.raw, requested.raw, sizeof(requested.raw)) != 0) continue;
            if (match) throw std::runtime_error("ambiguous EID " + EidString(requested));
            match = &entry;
        }
        if (!match) throw std::runtime_error("EID " + EidString(requested) + " not found on physical device " +
                                             std::to_string(raConfig.phyId) + ", run list to check addresses");
        std::printf("[r%d] EID=%s index=%u physical=%u device=%.*s\n", rank, EidString(requested).c_str(),
                    match->eidIndex, raConfig.phyId, int(sizeof(match->name)), match->name);
        return *match; // RaCtxInit needs the device-local index from the same record.
    }

    void Close()
    {
        if (started) CHECK(RaDeinit(&raConfig));
        if (service) CHECK(rtCloseNetService());
        if (bound) CHECK(aclrtResetDevice(opt.device[rank]));
    }
};
} // namespace
