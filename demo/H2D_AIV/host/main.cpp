#include <filesystem>
#include "device.h"

namespace h2d {
namespace {
class Launcher {
    aclrtBinHandle binary_ = nullptr;
    aclrtFuncHandle function_ = nullptr;
    aclrtStream stream_ = nullptr;
    aclrtEvent start_ = nullptr, end_ = nullptr;
    void* jobs_ = nullptr;

    float Execute(Jobs& jobs)
    {
        H2D_CHECK(aclrtMemcpy(jobs_, sizeof(Jobs), jobs.data(), sizeof(Jobs), ACL_MEMCPY_HOST_TO_DEVICE));
        aclrtLaunchKernelAttr attrs[3]{};
        attrs[0].id = ACL_RT_LAUNCH_KERNEL_ATTR_ENGINE_TYPE;
        attrs[0].value.engineType = ACL_RT_ENGINE_TYPE_AIV;
        attrs[1].id = ACL_RT_LAUNCH_KERNEL_ATTR_SCHEM_MODE;
        attrs[1].value.schemMode = 1;
        attrs[2].id = ACL_RT_LAUNCH_KERNEL_ATTR_TIMEOUT_US;
        attrs[2].value.timeoutUs.timeoutLow = 60000000;
        aclrtLaunchKernelCfg config{};
        config.attrs = attrs;
        config.numAttrs = 3;

        H2D_CHECK(aclrtRecordEvent(start_, stream_));
        H2D_FINISH(aclrtLaunchKernelWithHostArgs(function_, kCores, stream_, &config, &jobs_,
                                                 sizeof(jobs_), nullptr, 0));
        H2D_FINISH(aclrtRecordEvent(end_, stream_));
        H2D_FINISH(aclrtSynchronizeStreamWithTimeout(stream_, 65000));
        // Stream completion alone cannot establish that URMA has stopped touching memory.
        Jobs result{};
        H2D_FINISH(aclrtMemcpy(result.data(), sizeof(result), jobs_, sizeof(result),
                               ACL_MEMCPY_DEVICE_TO_HOST));
        bool success = true;
        for (uint32_t core = 0; core < kCores; ++core) {
            const auto& r = jobs[core].request;
            const auto& report = result[core].report;
            std::printf("[core%u] first=%u blocks=%u submitted=%u doorbells=%u cqes=%u "
                        "pi=%u ci=%u result=%u cqe=%08x max_poll=%u\n",
                        core, r.first, r.count, report.submitted, report.doorbells, report.completed,
                        r.sqBase + report.submitted, r.cqBase + report.completed,
                        report.status, report.lastCqe, report.maxPoll);
            if (!Complete(r, report)) {
                std::fprintf(stderr, "[core%u] initial_pi=%u initial_ci=%u CQE status=%02x substatus=%02x\n",
                             core, r.sqBase, r.cqBase, report.lastCqe >> 24, (report.lastCqe >> 16) & 0xff);
                success = false;
            }
            jobs[core].report = report;
        }
        if (!success) Stop("missing or invalid READ completions");
        Advance(jobs);
        float ms = 0;
        H2D_CHECK(aclrtEventElapsedTime(&ms, start_, end_));
        return ms * 1000;
    }

public:
    Launcher() = default;
    Launcher(const Launcher&) = delete;
    Launcher& operator=(const Launcher&) = delete;

    void Open()
    {
        const auto file = std::filesystem::read_symlink("/proc/self/exe").parent_path() / "h2d_read.o";
        aclrtBinaryLoadOption eager{};
        eager.type = ACL_RT_BINARY_LOAD_OPT_LAZY_LOAD;
        eager.value.isLazyLoad = 0;
        aclrtBinaryLoadOptions opts{};
        opts.numOpt = 1;
        opts.options = &eager;
        H2D_CHECK(aclrtBinaryLoadFromFile(file.c_str(), &opts, &binary_));
        H2D_CHECK(aclrtBinaryGetFunction(binary_, "h2d_read", &function_));
        H2D_CHECK(aclrtCreateStream(&stream_));
        H2D_CHECK(aclrtCreateEventWithFlag(&start_, ACL_EVENT_TIME_LINE));
        H2D_CHECK(aclrtCreateEventWithFlag(&end_, ACL_EVENT_TIME_LINE));
        H2D_CHECK(aclrtMalloc(&jobs_, sizeof(Jobs), ACL_MEM_MALLOC_HUGE_ONLY));
        Require(!(reinterpret_cast<uint64_t>(jobs_) & 63u), "unaligned device job array");
    }

    void Read(const char* label, Jobs& jobs, const Layout& shape, uint64_t src,
              uint64_t dst, size_t hbmSize, uint32_t rounds)
    {
        const auto expected = ExpectedHbm(shape, hbmSize);
        Bytes actual(hbmSize);
        auto* hbm = reinterpret_cast<void*>(dst);
        const size_t payload = size_t(shape.blocks) * shape.bytes;
        double totalUs = 0;
        for (uint32_t turn = 1; turn <= rounds; ++turn) {
            std::printf("[%s] round=%u cores=%u blocks=%u bytes=%u batch=%u\n",
                        label, turn, kCores, shape.blocks, shape.bytes, shape.batch);
            Assign(jobs, shape, src, dst);
            H2D_CHECK(aclrtMemset(hbm, hbmSize, kDstPad, hbmSize));
            const double us = Execute(jobs);
            H2D_CHECK(aclrtMemcpy(actual.data(), actual.size(), hbm, hbmSize, ACL_MEMCPY_DEVICE_TO_HOST));
            Verify("HBM", expected, actual.data());
            std::printf("[%s] verified payload=%zu B, padding and guard intact, kernel_us=%.3f\n",
                        label, payload, us);
            totalUs += us;
        }
        if (totalUs > 0)
            std::printf("[%s] rounds=%u mean_us=%.3f payload_GB_s=%.3f\n",
                        label, rounds, totalUs / rounds, double(payload) * rounds / (totalUs * 1000));
    }

    ~Launcher()
    {
        if (end_) H2D_FINISH(aclrtDestroyEvent(end_));
        if (start_) H2D_FINISH(aclrtDestroyEvent(start_));
        if (stream_) H2D_FINISH(aclrtDestroyStream(stream_));
        if (jobs_) H2D_FINISH(aclrtFree(jobs_));
        if (binary_) H2D_FINISH(aclrtBinaryUnLoad(binary_));
    }
};

void Run(const Options& opt)
{
    // Destruction order: launcher, NPU imports/queues/HBM, then Host resources.
    Source source;
    source.Open(opt);
    Device npu;
    if (opt.mode == "list") {
        npu.Open(opt);
        return;
    }
    const long page = sysconf(_SC_PAGESIZE);
    Require(page > 0, "cannot query page size");
    const Buffers sizes(opt, page);
    source.Prepare(opt, sizes, page);
    if (opt.mode != "host") {
        npu.Open(opt);
        auto jobs = npu.Connect(opt, source, sizes);
        if (opt.mode != "link") {
            Launcher kernel;
            kernel.Open();
            // Check both Jetty pairs on the data plane before bulk posting.
            kernel.Read("probe", jobs, kProbe, source.Base() + sizes.probeOffset,
                        npu.Destination(), sizes.hbmSize, 1);
            if (opt.mode == "read")
                kernel.Read("read", jobs, opt.data, source.Base(), npu.Destination(),
                            sizes.hbmSize, opt.rounds);
        }
    }
    source.CheckContents();
    std::puts("[host] source intact");
}
} // namespace
} // namespace h2d

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    try {
        const auto opt = h2d::Parse(argc, argv);
        h2d::Run(opt);
        std::printf("[PASS] %s\n", opt.mode.c_str());
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[FAIL] %s\n", e.what());
        return 1;
    }
}
