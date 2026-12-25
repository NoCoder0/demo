#pragma once

#include <arpa/inet.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include "acl/acl.h"

namespace read_bench {
constexpr unsigned kBlocks = 8192, kBytes = 656, kStride = 1024, kBatch = 128;
constexpr unsigned kPayload = kBlocks * kBytes;

[[noreturn]] inline void Stop(const char* reason, int rc = 0)
{
    std::fprintf(stderr, "[BENCH ERROR] %s rc=%d\n", reason, rc);
    std::fflush(nullptr);
    std::_Exit(2); // No unwinding across a potentially active kernel or outstanding DMA.
}

inline void Check(aclError rc, const char* name)
{
    if (rc != ACL_SUCCESS) Stop(name, rc);
}

inline unsigned Count(const char* name, unsigned fallback)
{
    const char* arg = std::getenv(name);
    if (!arg) return fallback;
    char* end = nullptr;
    long n = std::strtol(arg, &end, 10);
    if (end == arg || *end || n <= 0 || n > 1000) Stop(name);
    return static_cast<unsigned>(n);
}

// Reuse the actual application's stream, kernel arguments, queues and EIDs.
// One pair of ACL events surrounds one launch. Never put a host readback inside it.
template <class Launch, class Verify>
unsigned Run(const char* path, aclrtStream stream, unsigned cores, void* dst, uint8_t padding,
             Launch launch, Verify verify)
{
    const unsigned warmup = Count("AIV_WARMUP", 10);
    const unsigned samples = Count("AIV_SAMPLES", 100);
    const unsigned gapMs = Count("AIV_GAP_MS", 0);
    std::vector<uint8_t> expected(kBlocks * kStride, padding), got(expected.size());
    for (unsigned i = 0; i < kBlocks; ++i)
        for (unsigned j = 0; j < kBytes; ++j)
            expected[i * kStride + j] = static_cast<uint8_t>((i >> (8 * (j % 4))) + j + 1u);
    aclrtEvent start{}, end{};
    Check(aclrtCreateEventWithFlag(&start, ACL_EVENT_TIME_LINE), "create start");
    Check(aclrtCreateEventWithFlag(&end, ACL_EVENT_TIME_LINE), "create end");
    std::printf("[BENCH] path=%s cores=%u warmup=%u samples=%u bytes=%u\n",
                path, cores, warmup, samples, kPayload);
    for (unsigned i = 1; i <= warmup + samples; ++i) {
        if (gapMs && i > 1) std::this_thread::sleep_for(std::chrono::milliseconds(gapMs));
        Check(aclrtMemset(dst, expected.size(), padding, expected.size()), "reset destination");
        Check(aclrtRecordEvent(start, stream), "record start");
        Check(launch(), "launch");
        Check(aclrtRecordEvent(end, stream), "record end");
        Check(aclrtSynchronizeStreamWithTimeout(stream, 65000), "synchronize");
        float ms = 0;
        Check(aclrtEventElapsedTime(&ms, start, end), "elapsed time");
        if (!(ms > 0)) Stop("invalid event time");
        verify(i);
        Check(aclrtMemcpy(got.data(), got.size(), dst, got.size(), ACL_MEMCPY_DEVICE_TO_HOST), "readback");
        if (got != expected) Stop("payload or padding mismatch", i);
        if (i > warmup)
            std::printf("SAMPLE,%s,%u,%u,%.6f\n", path, cores, i - warmup, double(ms) * 1000);
    }
    Check(aclrtDestroyEvent(end), "destroy end");
    Check(aclrtDestroyEvent(start), "destroy start");
    return warmup + samples;
}
} // namespace read_bench
