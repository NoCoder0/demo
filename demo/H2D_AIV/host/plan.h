#pragma once
#include <arpa/inet.h>
#include <sched.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/abi.h"

namespace h2d {
using Eid = std::array<uint8_t, 16>;
using Bytes = std::vector<uint8_t>;
using Jobs = std::array<Job, kCores>;
constexpr uint8_t kSrcPad = 0x5a, kDstPad = 0xa5;

inline void Require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Layout {
    uint32_t blocks, bytes, srcStride, dstStride, batch;
    size_t SourceBytes() const { return size_t(blocks) * srcStride; }
    size_t DestinationBytes() const { return size_t(blocks) * dstStride; }
};

constexpr Layout kProbe{kCores, 4096, 4096, 4096, 1};

struct Options {
    std::string mode, hostDev;
    int physical = 0, cpu = 0, node = 0;
    Eid npuEid{}, hostEid{};
    Layout data{8192, 656, 2048, 1024, 128};
    uint32_t rounds = 1;
};

inline uint32_t Number(const char* value, uint32_t min, uint32_t max, const char* name)
{
    uint32_t n = 0;
    const char* end = value + std::strlen(value);
    const auto result = std::from_chars(value, end, n);
    Require(result.ec == std::errc{} && result.ptr == end && min <= n && n <= max,
            std::string("invalid ") + name + " (" + std::to_string(min) + ".." + std::to_string(max) + ")");
    return n;
}

inline Options Parse(int argc, const char* const* argv)
{
    constexpr auto usage =
        "usage: h2d_aiv list PHYSICAL_NPU HOST_DEVICE\n"
        "       h2d_aiv host|link|smoke PHYSICAL_NPU NPU_EID HOST_DEVICE HOST_EID TOUCH_CPU NODE\n"
        "       h2d_aiv read PHYSICAL_NPU NPU_EID HOST_DEVICE HOST_EID TOUCH_CPU NODE [BLOCKS [BATCH [ROUNDS]]]";
    Require(argc >= 4, usage);
    Options opt;
    opt.mode = argv[1];
    opt.physical = Number(argv[2], 0, 65535, "physical NPU");
    if (opt.mode == "list") {
        Require(argc == 4, usage);
        opt.hostDev = argv[3];
        return opt;
    }
    const bool read = opt.mode == "read";
    Require(read || opt.mode == "host" || opt.mode == "link" || opt.mode == "smoke", usage);
    Require(argc >= 8 && argc <= (read ? 11 : 8), usage);
    opt.hostDev = argv[4];
    Require(inet_pton(AF_INET6, argv[3], opt.npuEid.data()) == 1, "invalid NPU EID");
    Require(inet_pton(AF_INET6, argv[5], opt.hostEid.data()) == 1, "invalid Host EID");
    opt.cpu = Number(argv[6], 0, CPU_SETSIZE - 1, "first-touch CPU");
    opt.node = Number(argv[7], 0, 65535, "NUMA node");
    if (argc >= 9) opt.data.blocks = Number(argv[8], kCores, kMaxBlocks, "blocks");
    if (argc >= 10) opt.data.batch = Number(argv[9], 1, kMaxBatch, "batch");
    if (argc >= 11) opt.rounds = Number(argv[10], 1, 1000, "rounds");
    return opt;
}

inline size_t AlignUp(size_t n, size_t alignment)
{
    return ((n + alignment - 1) / alignment) * alignment;
}

// Keep two distinct 4 KiB probe blocks after the bulk region in the same segment.
struct Buffers {
    size_t probeOffset, sourceSize, hbmSize;
    Buffers(const Options& opt, size_t page)
    {
        const bool bulk = opt.mode == "read";
        probeOffset = bulk ? AlignUp(opt.data.SourceBytes(), page) : 0;
        sourceSize = AlignUp(probeOffset + kProbe.SourceBytes(), page);
        const size_t payload = bulk ? opt.data.DestinationBytes() : 0;
        hbmSize = AlignUp(std::max(payload, kProbe.DestinationBytes()) + kLine, 4096);
    }
};

inline void Fill(uint8_t* base, const Layout& shape, uint32_t stride)
{
    for (uint32_t i = 0; i < shape.blocks; ++i)
        for (uint32_t j = 0; j < shape.bytes; ++j)
            base[size_t(i) * stride + j] = uint8_t((i >> (8 * (j % 4))) + j + 1);
}

inline Bytes MakeSource(const Options& opt, const Buffers& buffers)
{
    Bytes image(buffers.sourceSize, kSrcPad);
    if (opt.mode == "read") Fill(image.data(), opt.data, opt.data.srcStride);
    Fill(image.data() + buffers.probeOffset, kProbe, kProbe.srcStride);
    return image;
}

inline Bytes ExpectedHbm(const Layout& shape, size_t size)
{
    Bytes image(size, kDstPad);
    Fill(image.data(), shape, shape.dstStride);
    return image;
}

inline void Verify(const char* where, const Bytes& expected, const uint8_t* actual)
{
    const auto diff = std::mismatch(expected.begin(), expected.end(), actual);
    if (diff.first == expected.end()) return;
    throw std::runtime_error(std::string(where) + " mismatch at byte " +
        std::to_string(diff.first - expected.begin()) + " expected=" +
        std::to_string(*diff.first) + " got=" + std::to_string(*diff.second));
}

// Set only the work for this launch. SQ/CQ cursors survive the probe and every repeat.
inline void Assign(Jobs& jobs, const Layout& shape, uint64_t src, uint64_t dst)
{
    uint32_t first = 0;
    for (uint32_t core = 0; core < kCores; ++core) {
        auto& r = jobs[core].request;
        r.src = src;
        r.dst = dst;
        r.srcBytes = shape.SourceBytes();
        r.dstBytes = shape.DestinationBytes();
        r.first = first;
        r.count = shape.blocks / kCores + (core < shape.blocks % kCores);
        r.bytes = shape.bytes;
        r.srcStride = shape.srcStride;
        r.dstStride = shape.dstStride;
        r.batch = shape.batch;
        first += r.count;
        jobs[core].report = {};
        jobs[core].report.status = kNotRun;
    }
}

inline bool Complete(const Request& r, const Report& report)
{
    if (report.status != kOk || !r.batch || !r.count) return false;
    const uint32_t expected = (r.count + r.batch - 1) / r.batch;
    const uint32_t lastOwner = 1u ^ (((r.cqBase + expected - 1) / kCqSlots) & 1u);
    return report.submitted == r.count &&
           report.doorbells == expected && report.completed == expected &&
           (report.lastCqe >> 16) == 0 && ((report.lastCqe >> 2) & 1u) == lastOwner;
}

inline void Advance(Jobs& jobs)
{
    for (auto& job : jobs) {
        job.request.sqBase += job.report.submitted;
        job.request.cqBase += job.report.completed;
    }
}
} // namespace h2d
