/**
 * DynamicIO 2.1.1「三阶段流水」AIV 直驱 URMA 复现 Demo — Host 驱动
 *
 * 场景：单机双卡。rank0 是发起端(NPU)，rank1 提供"远端 DDR"数据。
 *
 * 链路：
 *   1. 初始化两张卡，HcclCommInitAll 建立单进程双卡通信域
 *   2. rank1 准备 8192 个 656 B 离散源块（块间留空洞，源地址不连续）
 *   3. rank0 准备 HBM 输出缓冲（目标按 dstStride 离散摆放）+ 地址表 + channel 句柄数组
 *   4. 两端注册相同数量的内存段（AIV 直驱硬约束），rank0 用 COMM_ENGINE_AIV 建链
 *   5. 从 channel 交换结果里取出 rank1 源缓冲的远端地址，填成地址表
 *   6. 下发 AIV kernel，kernel 内部按三阶段流水发 8192 条 READ
 *   7. 逐块校验 656 B 内容
 *
 * 所有 host API 签名均已与 hcomm 仓库 include/ 下的真实头文件核对。
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
#include <thread>
#include <chrono>

#include "acl/acl.h"
#include "hccl/hccl.h"
#include "hccl/hccl_types.h"
#include "hccl/hccl_comm.h"
#include "hccl/hccl_channel.h"
#include "hccl/hccl_rank_graph.h"
#include "hcomm_res_defs.h"
#include "hcomm_channel.h"   // HcommChannelGetStatus（Hccl 层没有对应封装）

#define CHECK_ACL(expr)                                                                      \
    do {                                                                                     \
        aclError _ret = (expr);                                                              \
        if (_ret != ACL_SUCCESS) {                                                           \
            std::fprintf(stderr, "[FATAL] ACL %s:%d ret=%d expr=%s\n", __FILE__, __LINE__,    \
                         static_cast<int>(_ret), #expr);                                     \
            std::exit(1);                                                                    \
        }                                                                                    \
    } while (0)

#define CHECK_HCCL(expr)                                                                     \
    do {                                                                                     \
        HcclResult _ret = (expr);                                                            \
        if (_ret != HCCL_SUCCESS) {                                                          \
            std::fprintf(stderr, "[FATAL] HCCL %s:%d ret=%d expr=%s\n", __FILE__, __LINE__,   \
                         static_cast<int>(_ret), #expr);                                     \
            std::exit(1);                                                                    \
        }                                                                                    \
    } while (0)

// ---------------------------------------------------------------------------
// 实验参数（对齐原文 2.1.1 / 2.1.2 消融实验：8192 块 × 656 B，2 核）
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
};

struct RankCtx {
    uint32_t rank = 0;
    int32_t  devId = 0;
    aclrtStream stream = nullptr;

    void* srcBuf = nullptr;       // 离散源块
    void* dstBuf = nullptr;       // 输出
    void* addrTable = nullptr;    // 地址表
    void* chHandleBuf = nullptr;  // channel 句柄数组

    HcclMemHandle srcMem = nullptr;
    HcclMemHandle dstMem = nullptr;
    HcclMemHandle tableMem = nullptr;
    HcclMemHandle chMem = nullptr;
};

static void FillSourceBlock(uint8_t* base, uint64_t blockIdx)
{
    uint8_t* p = base + blockIdx * cfg::kSrcRowStride;
    for (uint32_t j = 0; j < cfg::kBlockBytes; ++j) {
        p[j] = static_cast<uint8_t>((blockIdx * 7U + j) & 0xFFU);
    }
}

// ---------------------------------------------------------------------------
// 建链：按 RankGraph 的 link 信息填充 HcclChannelDesc，AIV 引擎 + UB_CTP 协议
// ---------------------------------------------------------------------------
static std::vector<ChannelHandle> CreateAivChannels(
    HcclComm comm, uint32_t myRank, uint32_t peerRank, uint32_t channelNum,
    const std::vector<HcclMemHandle>& mems)
{
    uint32_t* netLayers = nullptr;
    uint32_t layerNum = 0;
    CHECK_HCCL(HcclRankGraphGetLayers(comm, &netLayers, &layerNum));
    if (layerNum == 0) {
        std::fprintf(stderr, "[ERROR] no net layer\n");
        std::exit(1);
    }

    CommLink* links = nullptr;
    uint32_t linkNum = 0;
    CHECK_HCCL(HcclRankGraphGetLinks(comm, netLayers[0], myRank, peerRank, &links, &linkNum));
    std::printf("[INFO] rank%u->rank%u : %u link(s) on layer %u\n", myRank, peerRank, linkNum, netLayers[0]);
    if (linkNum == 0) {
        std::fprintf(stderr, "[ERROR] no link\n");
        std::exit(1);
    }

    std::vector<HcclChannelDesc> descs(channelNum);
    for (uint32_t i = 0; i < channelNum; ++i) {
        HcclChannelDescInit(&descs[i], 1);
        const CommLink& link = links[i % linkNum];
        descs[i].remoteRank        = peerRank;
        descs[i].channelProtocol   = COMM_PROTOCOL_UB_CTP;
        descs[i].localEndpoint.protocol  = link.srcEndpointDesc.protocol;
        descs[i].localEndpoint.commAddr  = link.srcEndpointDesc.commAddr;
        descs[i].localEndpoint.loc       = link.srcEndpointDesc.loc;
        descs[i].remoteEndpoint.protocol = link.dstEndpointDesc.protocol;
        descs[i].remoteEndpoint.commAddr = link.dstEndpointDesc.commAddr;
        descs[i].remoteEndpoint.loc      = link.dstEndpointDesc.loc;
        descs[i].notifyNum   = cfg::kNotifyNum;
        descs[i].memHandles  = const_cast<HcclMemHandle*>(mems.data());
        descs[i].memHandleNum = static_cast<uint32_t>(mems.size());
    }

    std::vector<ChannelHandle> channels(channelNum, 0);
    CHECK_HCCL(HcclChannelAcquire(comm, COMM_ENGINE_AIV, descs.data(), channelNum, channels.data()));

    // 轮询就绪：Hccl 层无 GetStatus 封装，用 Hcomm 层同名接口
    std::vector<int32_t> status(channelNum, 0);
    const int maxSpin = 4000;
    for (int spin = 0; spin < maxSpin; ++spin) {
        HcommResult hret = HcommChannelGetStatus(channels.data(), channelNum, status.data());
        if (hret != 0) {
            std::fprintf(stderr, "[ERROR] HcommChannelGetStatus ret=%d\n", static_cast<int>(hret));
            std::exit(1);
        }
        bool ready = true;
        for (uint32_t i = 0; i < channelNum; ++i) {
            if (status[i] != HCOMM_CHANNEL_STATUS_READY) { ready = false; break; }
        }
        if (ready) {
            std::printf("[INFO] %u channel(s) READY\n", channelNum);
            return channels;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::fprintf(stderr, "[ERROR] channel not ready after %d polls\n", maxSpin);
    std::exit(1);
}

static void LaunchAivKernel(RankCtx& ctx, const DirectKernelArgs& args, const std::string& objPath)
{
    aclrtBinHandle binHandle = nullptr;
    aclrtBinaryLoadOptions loadOptions{};
    aclrtBinaryLoadOption option{};
    option.type = ACL_RT_BINARY_LOAD_OPT_LAZY_LOAD;
    option.value.cpuKernelMode = 0;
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
    attrs[1].value.timeoutUs.timeoutLow = 1800U * 1000000U;
    attrs[1].value.timeoutUs.timeoutHigh = 0;
    attrs[2].id = ACL_RT_LAUNCH_KERNEL_ATTR_ENGINE_TYPE;
    attrs[2].value.engineType = ACL_RT_ENGINE_TYPE_AIV;
    launchCfg.numAttrs = 3;
    launchCfg.attrs = attrs;

    CHECK_ACL(aclrtLaunchKernelWithHostArgs(funcHandle, cfg::kAivBlocks, ctx.stream, &launchCfg,
                                            const_cast<DirectKernelArgs*>(&args),
                                            sizeof(DirectKernelArgs), nullptr, 0));
    CHECK_ACL(aclrtSynchronizeStream(ctx.stream));
    CHECK_ACL(aclrtBinaryUnLoad(binHandle));
}

static bool VerifyOutput(const uint8_t* dst, const uint8_t* src, uint32_t* bad)
{
    for (uint64_t i = 0; i < cfg::kBlockNum; ++i) {
        if (std::memcmp(dst + i * cfg::kDstRowStride, src + i * cfg::kSrcRowStride, cfg::kBlockBytes) != 0) {
            *bad = static_cast<uint32_t>(i);
            return false;
        }
    }
    return true;
}

int main(int argc, char** argv)
{
    const std::string kernelObj = (argc > 1) ? argv[1] : "./dynamicio_aiv_direct.o";

    std::printf("=== DynamicIO 2.1.1 三阶段流水 / AIV 直驱 URMA ===\n");
    std::printf("blocks=%llu blockBytes=%u srcStride=%u dstStride=%u batch=%u cores=%u\n",
                static_cast<unsigned long long>(cfg::kBlockNum), cfg::kBlockBytes, cfg::kSrcRowStride,
                cfg::kDstRowStride, cfg::kBatchBlocks, cfg::kAivBlocks);

    CHECK_ACL(aclInit(nullptr));

    int32_t devIds[cfg::kRankNum] = {0, 1};
    for (uint32_t i = 0; i < cfg::kRankNum; ++i) {
        CHECK_ACL(aclrtSetDevice(devIds[i]));
    }

    HcclComm comms[cfg::kRankNum] = {nullptr, nullptr};
    CHECK_HCCL(HcclCommInitAll(cfg::kRankNum, devIds, comms));
    std::printf("[INFO] comm domain created (%u ranks)\n", cfg::kRankNum);

    std::vector<RankCtx> ctxs(cfg::kRankNum);
    for (uint32_t i = 0; i < cfg::kRankNum; ++i) {
        ctxs[i].rank = i;
        ctxs[i].devId = devIds[i];
    }

    // ---- 两端各自申请同构内存，保证注册数量一致（AIV 直驱硬约束）----
    for (uint32_t i = 0; i < cfg::kRankNum; ++i) {
        RankCtx& c = ctxs[i];
        CHECK_ACL(aclrtSetDevice(c.devId));
        CHECK_ACL(aclrtCreateStream(&c.stream));

        CHECK_ACL(aclrtMalloc(&c.srcBuf, cfg::kSrcTotalBytes, ACL_MEM_MALLOC_HUGE_ONLY));
        CHECK_ACL(aclrtMalloc(&c.dstBuf, cfg::kDstTotalBytes, ACL_MEM_MALLOC_HUGE_ONLY));
        CHECK_ACL(aclrtMalloc(&c.addrTable, cfg::kTableBytes, ACL_MEM_MALLOC_HUGE_ONLY));
        CHECK_ACL(aclrtMalloc(&c.chHandleBuf, cfg::kAivBlocks * sizeof(uint64_t), ACL_MEM_MALLOC_HUGE_ONLY));
        CHECK_ACL(aclrtMemset(c.srcBuf, cfg::kSrcTotalBytes, 0, cfg::kSrcTotalBytes));
        CHECK_ACL(aclrtMemset(c.dstBuf, cfg::kDstTotalBytes, 0, cfg::kDstTotalBytes));

        CommMem mSrc{COMM_MEM_TYPE_DEVICE, c.srcBuf, cfg::kSrcTotalBytes};
        CommMem mDst{COMM_MEM_TYPE_DEVICE, c.dstBuf, cfg::kDstTotalBytes};
        CommMem mTab{COMM_MEM_TYPE_DEVICE, c.addrTable, cfg::kTableBytes};
        CommMem mCh {COMM_MEM_TYPE_DEVICE, c.chHandleBuf, cfg::kAivBlocks * sizeof(uint64_t)};
        CHECK_HCCL(HcclCommMemReg(comms[i], "dio_src",   &mSrc, &c.srcMem));
        CHECK_HCCL(HcclCommMemReg(comms[i], "dio_dst",   &mDst, &c.dstMem));
        CHECK_HCCL(HcclCommMemReg(comms[i], "dio_table", &mTab, &c.tableMem));
        CHECK_HCCL(HcclCommMemReg(comms[i], "dio_ch",    &mCh,  &c.chMem));
    }

    // ---- rank1：填充离散源块 ----
    {
        RankCtx& src = ctxs[1];
        CHECK_ACL(aclrtSetDevice(src.devId));
        std::vector<uint8_t> hostSrc(cfg::kSrcTotalBytes, 0);
        for (uint64_t i = 0; i < cfg::kBlockNum; ++i) {
            FillSourceBlock(hostSrc.data(), i);
        }
        CHECK_ACL(aclrtMemcpy(src.srcBuf, cfg::kSrcTotalBytes, hostSrc.data(), cfg::kSrcTotalBytes,
                              ACL_MEMCPY_HOST_TO_DEVICE));
        std::printf("[INFO] rank1 source: %llu blocks x %u B, stride %u (%llu B total)\n",
                    static_cast<unsigned long long>(cfg::kBlockNum), cfg::kBlockBytes, cfg::kSrcRowStride,
                    static_cast<unsigned long long>(cfg::kSrcTotalBytes));
    }

    // ---- rank0：建链 ----
    RankCtx& dst = ctxs[0];
    CHECK_ACL(aclrtSetDevice(dst.devId));
    std::vector<HcclMemHandle> mems = {ctxs[1].srcMem, dst.dstMem, dst.tableMem, dst.chMem};
    std::vector<ChannelHandle> channels = CreateAivChannels(comms[0], 0, 1, cfg::kAivBlocks, mems);

    // ---- 取 rank1 源缓冲的远端地址 ----
    uint32_t memNum = 0;
    CommMem* remoteMems = nullptr;
    char** memTags = nullptr;
    CHECK_HCCL(HcclChannelGetRemoteMems(comms[0], channels[0], &memNum, &remoteMems, &memTags));

    uint64_t remoteSrcBase = 0;
    for (uint32_t i = 0; i < memNum; ++i) {
        const char* tag = (memTags && memTags[i]) ? memTags[i] : "";
        std::printf("        remote[%u] tag=%s addr=%p size=%llu\n", i, tag, remoteMems[i].addr,
                    static_cast<unsigned long long>(remoteMems[i].size));
        if (std::strcmp(tag, "dio_src") == 0) {
            remoteSrcBase = reinterpret_cast<uint64_t>(remoteMems[i].addr);
        }
    }
    if (remoteSrcBase == 0) {
        std::fprintf(stderr, "[ERROR] 'dio_src' not found among remote mems\n");
        return 1;
    }

    // ---- 地址表：第 i 块的远端源地址 ----
    std::vector<uint64_t> hostTable(cfg::kBlockNum, 0);
    for (uint64_t i = 0; i < cfg::kBlockNum; ++i) {
        hostTable[i] = remoteSrcBase + i * cfg::kSrcRowStride;
    }
    CHECK_ACL(aclrtMemcpy(dst.addrTable, cfg::kTableBytes, hostTable.data(), cfg::kTableBytes,
                          ACL_MEMCPY_HOST_TO_DEVICE));

    // ---- channel 句柄数组：每核一个 ----
    std::vector<uint64_t> hostCh(cfg::kAivBlocks, 0);
    for (uint32_t i = 0; i < cfg::kAivBlocks; ++i) {
        hostCh[i] = channels[i % channels.size()];
    }
    CHECK_ACL(aclrtMemcpy(dst.chHandleBuf, cfg::kAivBlocks * sizeof(uint64_t), hostCh.data(),
                          cfg::kAivBlocks * sizeof(uint64_t), ACL_MEMCPY_HOST_TO_DEVICE));

    // ---- 下发 kernel ----
    DirectKernelArgs args{};
    args.srcAddrTable   = dst.addrTable;
    args.dstBase        = dst.dstBuf;
    args.blockNum       = cfg::kBlockNum;
    args.rowStride      = cfg::kDstRowStride;
    args.batchBlocks    = cfg::kBatchBlocks;
    args.numBlocks      = cfg::kAivBlocks;
    args.channelHandles = dst.chHandleBuf;

    std::printf("[INFO] launch AIV kernel: %s\n", kernelObj.c_str());
    LaunchAivKernel(dst, args, kernelObj);

    // ---- 校验 ----
    std::vector<uint8_t> hostDst(cfg::kDstTotalBytes, 0);
    CHECK_ACL(aclrtMemcpy(hostDst.data(), cfg::kDstTotalBytes, dst.dstBuf, cfg::kDstTotalBytes,
                          ACL_MEMCPY_DEVICE_TO_HOST));

    RankCtx& src = ctxs[1];
    CHECK_ACL(aclrtSetDevice(src.devId));
    std::vector<uint8_t> hostSrc(cfg::kSrcTotalBytes, 0);
    CHECK_ACL(aclrtMemcpy(hostSrc.data(), cfg::kSrcTotalBytes, src.srcBuf, cfg::kSrcTotalBytes,
                          ACL_MEMCPY_DEVICE_TO_HOST));

    uint32_t bad = 0;
    if (!VerifyOutput(hostDst.data(), hostSrc.data(), &bad)) {
        std::fprintf(stderr, "[FAIL] block %u mismatch\n", bad);
        return 1;
    }
    std::printf("[PASS] %llu blocks verified, effective payload %llu B (%.3f MB)\n",
                static_cast<unsigned long long>(cfg::kBlockNum),
                static_cast<unsigned long long>(cfg::kBlockNum * cfg::kBlockBytes),
                cfg::kBlockNum * cfg::kBlockBytes / 1024.0 / 1024.0);

    // ---- 清理 ----
    for (uint32_t i = 0; i < cfg::kRankNum; ++i) {
        CHECK_ACL(aclrtSetDevice(ctxs[i].devId));
        aclrtFree(ctxs[i].srcBuf);
        aclrtFree(ctxs[i].dstBuf);
        aclrtFree(ctxs[i].addrTable);
        aclrtFree(ctxs[i].chHandleBuf);
        aclrtDestroyStream(ctxs[i].stream);
        CHECK_HCCL(HcclCommDestroy(comms[i]));
    }
    CHECK_ACL(aclFinalize());
    std::printf("[INFO] done\n");
    return 0;
}
