#pragma once
#include <sys/mman.h>
#include <unistd.h>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>
#include <urma_api.h>
#include "check.h"

namespace h2d {
class Source {
    struct Target {
        urma_jfc_t* jfc = nullptr;
        urma_jfr_t* jfr = nullptr;
        urma_jetty_t* jetty = nullptr;
        uint32_t token = 0;
        uint64_t tp = 0;
    };

    bool owner_ = false;
    urma_context_t* ctx_ = nullptr;
    urma_token_id_t* id_ = nullptr;
    urma_target_seg_t* segment_ = nullptr;
    uint32_t token_ = 0;
    Target targets_[kCores]{};

    void* mapping_ = MAP_FAILED;
    uint8_t* data_ = nullptr;
    size_t page_ = 0;
    int node_ = -1;
    Bytes expected_;

    void CheckNuma(const char* phase) const
    {
        std::ifstream input("/proc/self/numa_maps");
        std::string line;
        while (std::getline(input, line)) {
            std::istringstream stream(line);
            uintptr_t va = 0;
            stream >> std::hex >> va;
            if (va != reinterpret_cast<uintptr_t>(data_)) continue;
            size_t total = 0, local = 0;
            std::string field;
            while (stream >> field) {
                int id;
                size_t count;
                if (std::sscanf(field.c_str(), "N%d=%zu", &id, &count) == 2) {
                    total += count;
                    if (id == node_) local += count;
                }
            }
            std::printf("[numa] %s node=%d pages=%zu/%zu\n", phase, node_, local, total);
            Require(local == total && total == expected_.size() / page_, "unexpected Host page placement");
            return;
        }
        throw std::runtime_error("source VMA missing from /proc/self/numa_maps");
    }

    void Allocate(const Options& opt, const Buffers& sizes, size_t page)
    {
        page_ = page;
        node_ = opt.node;
        expected_ = MakeSource(opt, sizes);
        // Two PROT_NONE pages isolate this mapping for numa_maps checks.
        mapping_ = mmap(nullptr, sizes.sourceSize + 2 * page_, PROT_NONE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        Require(mapping_ != MAP_FAILED, "mmap Host source failed");
        data_ = static_cast<uint8_t*>(mapping_) + page_;
        Require(mprotect(data_, sizes.sourceSize, PROT_READ | PROT_WRITE) == 0, "mprotect failed");
        Require(madvise(data_, sizes.sourceSize, MADV_NOHUGEPAGE) == 0, "madvise failed");
        int actual = -1;
        std::thread touch([&] {
            cpu_set_t cpus;
            CPU_ZERO(&cpus);
            CPU_SET(opt.cpu, &cpus);
            if (sched_setaffinity(0, sizeof(cpus), &cpus) != 0) return;
            actual = sched_getcpu();
            std::memcpy(data_, expected_.data(), expected_.size());
        });
        touch.join();
        Require(actual == opt.cpu, "cannot bind Host first-touch CPU");
        CheckNuma("first-touch");
    }

    void Register(const Eid& eid)
    {
        id_ = H2D_HANDLE(urma_alloc_token_id(ctx_));
        token_ = Token();
        urma_seg_cfg_t seg{};
        seg.va = Base();
        seg.len = expected_.size();
        seg.token_id = id_;
        seg.token_value.token = token_;
        seg.flag.bs.access = URMA_ACCESS_READ;
        seg.flag.bs.token_id_valid = URMA_TOKEN_ID_VALID;
        seg.flag.bs.token_policy = URMA_TOKEN_PLAIN_TEXT;
        segment_ = H2D_HANDLE(urma_register_seg(ctx_, &seg));
        const auto& saved = segment_->seg;
        Require(saved.ubva.va == Base() && saved.len == expected_.size() &&
                saved.token_id == id_->token_id &&
                !std::memcmp(saved.ubva.eid.raw, eid.data(), eid.size()), "inconsistent Host segment");
        CheckNuma("registered");
    }

    void CreateTarget(Target& target, const Eid& eid)
    {
        urma_jfc_cfg_t cq{};
        cq.depth = 64;
        target.jfc = H2D_HANDLE(urma_create_jfc(ctx_, &cq));

        urma_jfr_cfg_t rx{};
        rx.depth = 32;
        rx.jfc = target.jfc;
        rx.max_sge = 1;
        rx.trans_mode = URMA_TM_RM;
        rx.flag.bs.token_policy = URMA_TOKEN_PLAIN_TEXT;
        target.token = rx.token_value.token = Token();
        target.jfr = H2D_HANDLE(urma_create_jfr(ctx_, &rx));

        urma_jetty_cfg_t jet{};
        jet.flag.bs.share_jfr = 1;
        jet.shared.jfr = target.jfr;
        jet.jfs_cfg.jfc = target.jfc;
        jet.jfs_cfg.depth = 32;
        jet.jfs_cfg.trans_mode = URMA_TM_RM;
        jet.jfs_cfg.max_rsge = jet.jfs_cfg.max_sge = 1;
        target.jetty = H2D_HANDLE(urma_create_jetty(ctx_, &jet));
        Require(!std::memcmp(target.jetty->jetty_id.eid.raw, eid.data(), eid.size()), "Host Jetty EID mismatch");
    }

public:
    Source() = default;
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;

    void Open(const Options& opt)
    {
        urma_init_attr_t config{};
        int rc = urma_init(&config);
        if (rc != URMA_EEXIST) Check(rc, "urma_init");
        owner_ = rc == 0;
        auto name = opt.hostDev;
        auto* dev = H2D_HANDLE(urma_get_device_by_name(name.data()));
        uint32_t count = 0, index = 0, matches = 0;
        std::unique_ptr<urma_eid_info_t, decltype(&urma_free_eid_list)> list(
            H2D_HANDLE(urma_get_eid_list(dev, &count)), urma_free_eid_list);
        Require(count > 0, "no Host EIDs");
        for (uint32_t i = 0; i < count; ++i) {
            const auto& info = list.get()[i];
            if (opt.mode == "list") {
                std::printf("[host] device=%s index=%u eid=%s\n", name.c_str(), info.eid_index,
                            Address(info.eid.raw).c_str());
            } else if (!std::memcmp(info.eid.raw, opt.hostEid.data(), opt.hostEid.size())) {
                index = info.eid_index;
                ++matches;
            }
        }
        if (opt.mode == "list") return;
        Require(matches == 1, "missing or ambiguous Host EID on selected UDMA device");
        int nicNode = -1;
        std::ifstream numa("/sys/class/ubcore/" + name + "/device/numa");
        numa >> std::hex >> nicNode;
        std::printf("[host] device=%s nic_node=%d index=%u eid=%s touch_cpu=%d\n",
                    name.c_str(), nicNode, index, Address(opt.hostEid.data()).c_str(), opt.cpu);
        ctx_ = H2D_HANDLE(urma_create_context(dev, index));
    }

    void Prepare(const Options& opt, const Buffers& sizes, size_t page)
    {
        Allocate(opt, sizes, page);
        Register(opt.hostEid);
        for (auto& target : targets_) CreateTarget(target, opt.hostEid);
        Require(targets_[0].jetty->jetty_id.id != targets_[1].jetty->jetty_id.id,
                "duplicate Host Jetty");

        urma_get_tp_cfg_t query{};
        query.flag.bs.ctp = 1;
        query.trans_mode = URMA_TM_RM;
        query.local_eid = targets_[0].jetty->jetty_id.eid;
        std::memcpy(query.peer_eid.raw, opt.npuEid.data(), opt.npuEid.size());
        urma_tp_info_t paths[kCores]{};
        uint32_t count = kCores;
        H2D_CHECK(urma_get_tp_list(ctx_, &query, &count, paths));
        Require(count > 0 && count <= kCores, "no Host CTP for EID pair");
        for (uint32_t i = 0; i < kCores; ++i) {
            targets_[i].tp = paths[i % count].tp_handle;
            Require(targets_[i].tp != 0, "empty Host CTP handle");
        }
        std::printf("[host] read-only segment=%zu B target_jetties=%u,%u ctp_count=%u\n",
                    sizes.sourceSize, targets_[0].jetty->jetty_id.id, targets_[1].jetty->jetty_id.id, count);
    }

    uint64_t Base() const { return reinterpret_cast<uint64_t>(data_); }
    const Target& Peer(uint32_t core) const { return targets_[core]; }

    void SetRemote(Request& r) const
    {
        // Only the segment's raw ID bits 27:8 belong in the WQE remote object ID.
        r.tid = (segment_->seg.token_id >> 8) & 0xfffffu;
        r.token = token_;
        const auto& eid = segment_->seg.ubva.eid.raw;
        std::reverse_copy(eid, eid + 16, reinterpret_cast<uint8_t*>(r.eid));
    }

    void CheckContents() const
    {
        CheckNuma("final");
        Verify("Host source", expected_, data_);
    }

    ~Source()
    {
        for (auto& t : targets_) {
            if (t.jetty) H2D_FINISH(urma_delete_jetty(t.jetty));
            if (t.jfr) H2D_FINISH(urma_delete_jfr(t.jfr));
            if (t.jfc) H2D_FINISH(urma_delete_jfc(t.jfc));
        }
        if (segment_) H2D_FINISH(urma_unregister_seg(segment_));
        if (id_) H2D_FINISH(urma_free_token_id(id_));
        if (mapping_ != MAP_FAILED) H2D_FINISH(munmap(mapping_, expected_.size() + 2 * page_));
        if (ctx_) H2D_FINISH(urma_delete_context(ctx_));
        if (owner_) H2D_FINISH(urma_uninit());
    }
};
} // namespace h2d
