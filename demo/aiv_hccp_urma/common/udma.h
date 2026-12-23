#pragma once
#include <stdint.h>

// One context per Jetty. The AIV is the only producer and CQ consumer.
struct alignas(64) UdmaReport {
    uint32_t status, head, tail, lastCqe, maxPoll;
    uint32_t reserved[11];
};

struct alignas(64) UdmaContext {
    uint64_t sq, cq, sqDb, cqDb;
    uint64_t local, remote, remoteBytes, localBytes;
    uint64_t eid[2];
    uint32_t sqDepth, cqDepth, tpn, tid, token;
    uint32_t first, count, batch, bytes, localStride, remoteStride, write;
    UdmaReport report;
};

static_assert(sizeof(UdmaContext) == 192, "context ABI");
static_assert(sizeof(UdmaReport) == 64, "report ABI");
