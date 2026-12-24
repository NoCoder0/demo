/**
 * DynamicIO 2.1.1「三阶段流水」AIV 直驱 URMA 复现 Demo — Host 驱动
 *
 * 场景：单机双卡。rank0 是发起端(NPU)，rank1 提供"远端 DDR"数据。
 *
 * 链路：
 *   1. 初始化两张卡，HcclCommInitAll 建立单进程双卡通信域
 *   2. rank1 准备 8192 个 656 B 离散源块（块间留空洞，源地址不连续）
 *   3. rank0 准备 HBM 输出缓冲（目标按 dstStride 离散摆放）+ 地址表 + channel 句柄数组
 *   4. 两端注册本地内存，各自用 COMM_ENGINE_AIV 配对建链
 *   5. 从 channel 交换结果里取出 rank1 源缓冲的远端地址，填成地址表
 *   6. 下发 AIV kernel，分批发起最多 8192 条 READ
 *   7. 逐块校验 656 B 内容
 *
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
#include <algorithm>
#include <iterator>
#include <array>
#include <future>
#include <stdexcept>
#include <cstdint>

#include "acl/acl.h"
#include "hccl/hccl.h"
#include "hccl/hccl_types.h"
#include "hccl/hccl_comm.h"
#include "hccl/hccl_channel.h"
#include "hccl/hccl_res.h"
#include "hccl/hccl_rank_graph.h"
#ifdef AIV_READ_BENCH
#include "../../read_bench/read_bench.h"
#endif

#define CHECK_ACL(expr)                                                                      \
    do {                                                                                     \
        aclError _ret = (expr);                                                              \
        if (_ret != ACL_SUCCESS) {                                                           \
            std::fprintf(stderr, "[FATAL] ACL %s:%d ret=%d expr=%s\n", __FILE__, __LINE__,    \
                         static_cast<int>(_ret), #expr);                                     \
            throw std::runtime_error("ACL call failed");                                      \
        }                                                                                    \
    } while (0)

#define CHECK_HCCL(expr)                                                                     \
    do {                                                                                     \
        HcclResult _ret = (expr);                                                            \
        if (_ret != HCCL_SUCCESS) {                                                          \
            std::fprintf(stderr, "[FATAL] HCCL %s:%d ret=%d expr=%s\n", __FILE__, __LINE__,   \
                         static_cast<int>(_ret), #expr);                                     \
            throw std::runtime_error("HCCL call failed");                                     \
        }                                                                                    \
    } while (0)

// ---------------------------------------------------------------------------
// 实验参数与上限：8192 块 × 656 B，2 核
// ---------------------------------------------------------------------------
namespace cfg {
constexpr uint32_t kRankNum      = 2;
constexpr uint64_t kBlockNum     = 8192;
constexpr uint32_t kBlockBytes   = 656;
constexpr uint32_t kSrcRowStride = 2048;   // 源端块间距 > 块长 → 源地址离散
constexpr uint32_t kDstRowStride = 1024;   // 目标端块间距 → 目标地址离散
constexpr uint32_t kBatchBlocks  = 128;
constexpr uint32_t kAivBlocks    = 2;      // 使用 2 个 AIV 核
constexpr uint32_t kNotifyNum    = 4;
constexpr const char* kKernelName = "dynamicio_aiv_direct";

constexpr uint64_t kSrcTotalBytes = static_cast<uint64_t>(kSrcRowStride) * kBlockNum;
constexpr uint64_t kDstTotalBytes = static_cast<uint64_t>(kDstRowStride) * kBlockNum;
constexpr uint64_t kTableBytes    = kBlockNum * sizeof(uint64_t);
} // namespace cfg

//! 与 kernel 函数签名一一对应，顺序不能变
struct DirectKernelArgs {
    void*    srcAddrTable;
    void*    dstBase;
    uint64_t blockNum;
    uint32_t rowStride;
    uint32_t batchBlocks;
    uint32_t numBlocks;
    void*    channelHandles;
    void*    results;
};

struct RankCtx {
    uint32_t rank = 0;
    int32_t  devId = 0;
    aclrtStream stream = nullptr;

    void* srcBuf = nullptr;       // 离散源块
    void* dstBuf = nullptr;       // 输出
    void* addrTable = nullptr;    // 地址表
    void* chHandleBuf = nullptr;  // channel 句柄数组
    void* results = nullptr;

    HcclMemHandle srcMem = nullptr;
    HcclMemHandle dstMem = nullptr;
    HcclMemHandle tableMem = nullptr;
    HcclMemHandle chMem = nullptr;
};

static void FillSourceBlock(uint8_t* base, uint64_t blockIdx)
{
    uint8_t* p = base + blockIdx * cfg::kSrcRowStride;
    for (uint32_t j = 0; j < cfg::kBlockBytes; ++j) {
        // 将高位块号也写入有效载荷，避免块号相差 256 时漏检。
        p[j] = static_cast<uint8_t>((blockIdx >> (8 * (j % 4))) + j + 1U);
    }
}

// ---------------------------------------------------------------------------
// 建链：按 RankGraph 的 link 信息填充 HcclChannelDesc，AIV 引擎 + UB_CTP 协议
// ---------------------------------------------------------------------------
static std::vector<CommLink> FindCtpLinks(HcclComm comm, uint32_t rank)
{
    uint32_t* layers = nullptr;
    uint32_t n = 0;
    CHECK_HCCL(HcclRankGraphGetLayers(comm, &layers, &n));
    std::vector<CommLink> candidates;
    for (uint32_t j = 0; j < n; ++j) {
        CommLink* links = nullptr;
        uint32_t count = 0;
        CHECK_HCCL(HcclRankGraphGetLinks(comm, layers[j], rank, 1 - rank, &links, &count));
        std::printf("[INFO] rank%u layer%u links=%u\n", rank, layers[j], count);
        for (uint32_t i = 0; i < count; ++i) {
            const auto& l = links[i];
            const auto& a = l.srcEndpointDesc;
            const auto& b = l.dstEndpointDesc;
            std::printf("  link%u protocol=%d endpoints=%d/%d loc=%d/%d\n", i,
                        l.linkAttr.linkProtocol, a.protocol, b.protocol, a.loc.locType, b.loc.locType);
            if (l.linkAttr.linkProtocol == COMM_PROTOCOL_UB_CTP &&
                a.protocol == COMM_PROTOCOL_UB_CTP && b.protocol == COMM_PROTOCOL_UB_CTP &&
                a.loc.locType == ENDPOINT_LOC_TYPE_DEVICE && b.loc.locType == ENDPOINT_LOC_TYPE_DEVICE) {
                candidates.push_back(l); // 下一次 GetLinks 会复用输出缓冲
            }
        }
    }
    return candidates;
}

static bool SameEndpoint(const EndpointDesc& a, const EndpointDesc& b)
{
    if (a.loc.device.devPhyId != b.loc.device.devPhyId || a.commAddr.type != b.commAddr.type) {
        return false;
    }
    switch (a.commAddr.type) {
        case COMM_ADDR_TYPE_EID:
            return std::memcmp(a.commAddr.eid, b.commAddr.eid, sizeof(a.commAddr.eid)) == 0;
        case COMM_ADDR_TYPE_IP_V4: return a.commAddr.addr.s_addr == b.commAddr.addr.s_addr;
        case COMM_ADDR_TYPE_IP_V6:
            return std::memcmp(&a.commAddr.addr6, &b.commAddr.addr6, sizeof(a.commAddr.addr6)) == 0;
        case COMM_ADDR_TYPE_ID: return a.commAddr.id == b.commAddr.id;
        default: return false;
    }
}

using LinkPair = std::array<CommLink, 2>;
static LinkPair SelectPair(HcclComm* comms, const std::vector<RankCtx>& ranks)
{
    std::array<std::vector<CommLink>, 2> links;
    for (uint32_t r = 0; r < 2; ++r) {
        CHECK_ACL(aclrtSetDevice(ranks[r].devId));
        links[r] = FindCtpLinks(comms[r], r);
    }
    for (const auto& a : links[0]) {
        for (const auto& b : links[1]) {
            if (SameEndpoint(a.srcEndpointDesc, b.dstEndpointDesc) &&
                SameEndpoint(a.dstEndpointDesc, b.srcEndpointDesc)) {
#ifdef AIV_READ_BENCH
                char src[INET6_ADDRSTRLEN]{}, dst[INET6_ADDRSTRLEN]{};
                auto format = [](const EndpointDesc& ep, char* out) {
                    const auto& addr = ep.commAddr;
                    const void* raw = nullptr;
                    if (addr.type == COMM_ADDR_TYPE_IP_V6) raw = &addr.addr6;
                    if (addr.type == COMM_ADDR_TYPE_EID) raw = addr.eid;
                    return raw && inet_ntop(AF_INET6, raw, out, INET6_ADDRSTRLEN);
                };
                if (!format(a.srcEndpointDesc, src) || !format(a.dstEndpointDesc, dst))
                    throw std::runtime_error("Expected two EIDs for benchmark");
                std::printf("[BENCH] EID0=%s EID1=%s\n", src, dst);
#endif
                return {a, b};
            }
        }
    }
    throw std::runtime_error("No matching device UB_CTP endpoint pair");
}

static std::vector<ChannelHandle> CreateAivChannels(
    HcclComm comm, const RankCtx& c, const CommLink& link, uint32_t channelNum)
{
    CHECK_ACL(aclrtSetDevice(c.devId));
    HcclMemHandle mems[] = {c.srcMem, c.dstMem, c.tableMem, c.chMem};
    std::vector<HcclChannelDesc> descs(channelNum);
    CHECK_HCCL(HcclChannelDescInit(descs.data(), channelNum));
    for (auto& desc : descs) {
        desc.remoteRank = 1 - c.rank;
        desc.channelProtocol = link.linkAttr.linkProtocol;
        desc.localEndpoint = link.srcEndpointDesc;
        desc.remoteEndpoint = link.dstEndpointDesc;
        desc.notifyNum = cfg::kNotifyNum;
        desc.memHandles = mems;
        desc.memHandleNum = std::size(mems);
    }
    std::vector<ChannelHandle> channels(channelNum);
    std::printf("[INFO] rank%u device%d acquiring %u UB_CTP channel(s)\n", c.rank, c.devId, channelNum);
    CHECK_HCCL(HcclChannelAcquire(comm, COMM_ENGINE_AIV, descs.data(), channelNum, channels.data()));
    if (channels[0] == 0 || (channelNum == 2 && (!channels[1] || channels[1] == channels[0]))) {
        throw std::runtime_error("Invalid or duplicate AIV channel");
    }
    std::printf("[INFO] rank%u acquired %u channel(s)\n", c.rank, channelNum);
    return channels;
}

static uint64_t RemoteSource(HcclComm comm, ChannelHandle ch, uint64_t blockNum)
{
    uint32_t count = 0;
    CommMem* mems = nullptr;
    char** tags = nullptr;
    CHECK_HCCL(HcclChannelGetRemoteMems(comm, ch, &count, &mems, &tags));
    uint64_t base = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (!tags || !tags[i] || std::strcmp(tags[i], "dio_src") != 0) continue;
        if (base || !mems[i].addr || mems[i].type != COMM_MEM_TYPE_DEVICE ||
            mems[i].size < (blockNum - 1) * cfg::kSrcRowStride + cfg::kBlockBytes) {
            throw std::runtime_error("Duplicate or invalid remote dio_src");
        }
        base = reinterpret_cast<uint64_t>(mems[i].addr);
    }
    if (!base) throw std::runtime_error("Missing remote dio_src");
    return base;
}

static void LaunchAivKernel(RankCtx& ctx, const DirectKernelArgs& args, const std::string& objPath)
{
    aclrtBinHandle binHandle = nullptr;
    aclrtBinaryLoadOptions loadOptions{};
    aclrtBinaryLoadOption option{};
    option.type = ACL_RT_BINARY_LOAD_OPT_LAZY_LOAD;
    option.value.isLazyLoad = 0;
    loadOptions.numOpt = 1;
    loadOptions.options = &option;
    CHECK_ACL(aclrtBinaryLoadFromFile(objPath.c_str(), &loadOptions, &binHandle));

    aclrtFuncHandle funcHandle = nullptr;
    CHECK_ACL(aclrtBinaryGetFunction(binHandle, cfg::kKernelName, &funcHandle));

    aclrtLaunchKernelCfg launchCfg{};
    aclrtLaunchKernelAttr attrs[3]{};
    attrs[0].id = ACL_RT_LAUNCH_KERNEL_ATTR_SCHEM_MODE;
    attrs[0].value.schemMode = 1;
    attrs[1].id = ACL_RT_LAUNCH_KERNEL_ATTR_TIMEOUT_US;
    attrs[1].value.timeoutUs.timeoutLow = 60U * 1000000U;
    attrs[1].value.timeoutUs.timeoutHigh = 0;
    attrs[2].id = ACL_RT_LAUNCH_KERNEL_ATTR_ENGINE_TYPE;
    attrs[2].value.engineType = ACL_RT_ENGINE_TYPE_AIV;
    launchCfg.numAttrs = 3;
    launchCfg.attrs = attrs;

    auto launch = [&] {
        return aclrtLaunchKernelWithHostArgs(funcHandle, args.numBlocks, ctx.stream, &launchCfg,
                                             const_cast<DirectKernelArgs*>(&args), sizeof(args), nullptr, 0);
    };
#ifdef AIV_READ_BENCH
    if (args.blockNum != read_bench::kBlocks || args.batchBlocks != read_bench::kBatch ||
        args.rowStride != read_bench::kStride) read_bench::Stop("expected 8192 blocks, batch=128");
    read_bench::Run("hcomm", ctx.stream, args.numBlocks, args.dstBase, 0, launch, [&](unsigned) {
        uint32_t report[cfg::kAivBlocks * 16]{};
        read_bench::Check(aclrtMemcpy(report, sizeof(report), ctx.results, args.numBlocks * 64,
                                     ACL_MEMCPY_DEVICE_TO_HOST), "HCOMM report");
        for (unsigned i = 0; i < args.numBlocks; ++i)
            if (report[16 * i] || report[16 * i + 1] != args.blockNum / args.numBlocks / args.batchBlocks)
                read_bench::Stop("HCOMM status or batch count");
    });
#else
    CHECK_ACL(launch());
    CHECK_ACL(aclrtSynchronizeStream(ctx.stream));
#endif
    CHECK_ACL(aclrtBinaryUnLoad(binHandle));
}

static bool VerifyOutput(const uint8_t* dst, const uint8_t* src, uint64_t blocks)
{
    for (uint64_t i = 0; i < blocks; ++i) {
        const auto* row = dst + i * cfg::kDstRowStride;
        if (std::memcmp(row, src + i * cfg::kSrcRowStride, cfg::kBlockBytes) != 0) {
            std::fprintf(stderr, "[FAIL] block %llu mismatch\n", (unsigned long long)i);
            return false;
        }
        if (std::any_of(row + cfg::kBlockBytes, row + cfg::kDstRowStride, [](uint8_t v) { return v != 0; })) {
            std::fprintf(stderr, "[FAIL] block %llu padding overwritten\n", (unsigned long long)i);
            return false;
        }
    }
    return true;
}

static int ParseNumber(const char* s, int low, int high)
{
    char* end = nullptr;
    long v = std::strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < low || v > high) throw std::invalid_argument("Invalid argument");
    return static_cast<int>(v);
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    HcclComm comms[cfg::kRankNum]{};
    std::vector<RankCtx> ranks(cfg::kRankNum);
    bool initialized = false;
    int rc = 1;
    try {
        if (argc == 3 || argc > 6) {
            throw std::invalid_argument("usage: dynamicio_demo [--link-only|kernel.o [device0 device1 [cores [blocks]]]]");
        }
        const std::string obj = argc > 1 ? argv[1] : "./dynamicio_aiv_direct.o";
        int32_t devices[] = {argc >= 4 ? ParseNumber(argv[2], 0, 65535) : 0,
                             argc >= 4 ? ParseNumber(argv[3], 0, 65535) : 1};
        if (devices[0] == devices[1]) throw std::invalid_argument("Need two distinct devices");
        const uint32_t cores = argc >= 5 ? ParseNumber(argv[4], 1, cfg::kAivBlocks) : cfg::kAivBlocks;
        const uint64_t blocks = argc >= 6 ? ParseNumber(argv[5], cores, cfg::kBlockNum) : cfg::kBlockNum;
        std::printf("[INFO] devices=%d,%d cores=%u blocks=%llu blockBytes=%u batch=%u\n",
                    devices[0], devices[1], cores, (unsigned long long)blocks, cfg::kBlockBytes, cfg::kBatchBlocks);
        CHECK_ACL(aclInit(nullptr));
        initialized = true;
        for (uint32_t r = 0; r < cfg::kRankNum; ++r) {
            ranks[r].rank = r;
            ranks[r].devId = devices[r];
            CHECK_ACL(aclrtSetDevice(devices[r]));
        }
        CHECK_HCCL(HcclCommInitAll(cfg::kRankNum, devices, comms));
        std::printf("[INFO] comm domain created\n");
        for (auto& c : ranks) {
            CHECK_ACL(aclrtSetDevice(c.devId));
            auto reg = [&](const char* tag, void** buf, uint64_t bytes, HcclMemHandle* handle) {
                CHECK_ACL(aclrtMalloc(buf, bytes, ACL_MEM_MALLOC_HUGE_ONLY));
                CHECK_ACL(aclrtMemset(*buf, bytes, 0, bytes));
                CommMem mem{COMM_MEM_TYPE_DEVICE, *buf, bytes};
                CHECK_HCCL(HcclCommMemReg(comms[c.rank], tag, &mem, handle));
            };
            reg("dio_src", &c.srcBuf, cfg::kSrcTotalBytes, &c.srcMem);
            reg("dio_dst", &c.dstBuf, cfg::kDstTotalBytes, &c.dstMem);
            reg("dio_table", &c.addrTable, cfg::kTableBytes, &c.tableMem);
            reg("dio_ch", &c.chHandleBuf, cfg::kAivBlocks * sizeof(ChannelHandle), &c.chMem);
        }

        std::vector<uint8_t> hostSrc(cfg::kSrcTotalBytes);
        CHECK_ACL(aclrtSetDevice(devices[1]));
        for (uint64_t i = 0; i < blocks; ++i) FillSourceBlock(hostSrc.data(), i);
        CHECK_ACL(aclrtMemcpy(ranks[1].srcBuf, hostSrc.size(), hostSrc.data(), hostSrc.size(),
                              ACL_MEMCPY_HOST_TO_DEVICE));

        const auto pair = SelectPair(comms, ranks);
        // 每个本地通信域只做一次批量申请，两端同时推进握手。
        auto acquire = [&](uint32_t r) { return CreateAivChannels(comms[r], ranks[r], pair[r], cores); };
        auto peer = std::async(std::launch::async, acquire, 1);
        auto channels = acquire(0);
        auto peerChannels = peer.get();
        uint64_t srcBase = 0;
        for (uint32_t r = 0; r < cfg::kRankNum; ++r) {
            CHECK_ACL(aclrtSetDevice(devices[r]));
            const auto& local = r ? peerChannels : channels;
            uint64_t base = RemoteSource(comms[r], local[0], blocks);
            for (uint32_t j = 1; j < cores; ++j) {
                if (RemoteSource(comms[r], local[j], blocks) != base)
                    throw std::runtime_error("Remote source differs between channels");
            }
            if (!r) srcBase = base;
        }
        std::printf("[PASS] UB_CTP links verified, %u channels per rank, remote dio_src found\n", cores);
        if (obj != "--link-only") {
            RankCtx& dst = ranks[0];
            CHECK_ACL(aclrtSetDevice(dst.devId));
            CHECK_ACL(aclrtCreateStream(&dst.stream));
            std::vector<uint64_t> table(blocks);
            for (uint64_t i = 0; i < blocks; ++i) table[i] = srcBase + i * cfg::kSrcRowStride;
            CHECK_ACL(aclrtMemcpy(dst.addrTable, cfg::kTableBytes, table.data(),
                                  blocks * sizeof(uint64_t), ACL_MEMCPY_HOST_TO_DEVICE));
            CHECK_ACL(aclrtMemcpy(dst.chHandleBuf, cfg::kAivBlocks * sizeof(ChannelHandle), channels.data(),
                                  cores * sizeof(ChannelHandle), ACL_MEMCPY_HOST_TO_DEVICE));
            // 每核独占一个缓存行。未写回时保留非零错误标志。
            std::vector<uint32_t> results(cores * 16);
            const size_t resultBytes = results.size() * sizeof(uint32_t);
            CHECK_ACL(aclrtMalloc(&dst.results, resultBytes, ACL_MEM_MALLOC_HUGE_ONLY));
            CHECK_ACL(aclrtMemset(dst.results, resultBytes, 0xff, resultBytes));
            DirectKernelArgs args{dst.addrTable, dst.dstBuf, blocks, cfg::kDstRowStride,
                                  cfg::kBatchBlocks, cores, dst.chHandleBuf, dst.results};
            std::printf("[INFO] launch AIV kernel %s\n", obj.c_str());
            LaunchAivKernel(dst, args, obj);
            CHECK_ACL(aclrtMemcpy(results.data(), resultBytes, dst.results, resultBytes, ACL_MEMCPY_DEVICE_TO_HOST));
            const uint64_t perCore = (blocks + cores - 1) / cores;
            for (uint32_t r = 0; r < cores; ++r) {
                auto p = results.data() + r * 16;
                std::printf("[INFO] core%u status=%d batches=%u sqDepth=%u cqDepth=%u\n",
                            r, (int32_t)p[0], p[1], p[2], p[3]);
                if (p[0]) throw std::runtime_error("Device communication failed");
                const auto count = std::min(perCore, blocks - r * perCore);
                if (p[1] != (count + cfg::kBatchBlocks - 1) / cfg::kBatchBlocks)
                    throw std::runtime_error("Unexpected number of committed batches");
            }
            std::vector<uint8_t> hostDst(cfg::kDstTotalBytes);
            CHECK_ACL(aclrtMemcpy(hostDst.data(), hostDst.size(), dst.dstBuf, hostDst.size(),
                                  ACL_MEMCPY_DEVICE_TO_HOST));
            if (!VerifyOutput(hostDst.data(), hostSrc.data(), blocks)) {
                throw std::runtime_error("Output verification failed");
            }
            std::printf("[PASS] %llu blocks verified, padding intact, effective payload %llu B\n",
                        (unsigned long long)blocks, (unsigned long long)(blocks * cfg::kBlockBytes));
        }
        rc = 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[ERROR] %s\n", e.what());
    }
    if (initialized) {
        for (auto& c : ranks) {
            if (aclrtSetDevice(c.devId) != ACL_SUCCESS) { rc = 1; continue; }
            if (c.stream && aclrtDestroyStream(c.stream) != ACL_SUCCESS) rc = 1;
            if (comms[c.rank] && HcclCommDestroy(comms[c.rank]) != HCCL_SUCCESS) rc = 1;
        }
        for (auto& c : ranks) {
            if (aclrtSetDevice(c.devId) != ACL_SUCCESS) { rc = 1; continue; }
            for (void* buf : {c.srcBuf, c.dstBuf, c.addrTable, c.chHandleBuf, c.results}) {
                if (buf && aclrtFree(buf) != ACL_SUCCESS) rc = 1;
            }
        }
        if (aclFinalize() != ACL_SUCCESS) rc = 1;
    }
    return rc;
}
