#pragma once
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cerrno>
#include <fstream>
#include <sstream>
#include <urma_api.h>
#include "host/transfer.h"

namespace {

template<class Handle>
Handle* HostHandle(Handle* handle, const char* operation)
{
    if (!handle) throw std::runtime_error(std::string(operation) + " errno=" + std::to_string(errno));
    return handle;
}

// Keep the command thread on the same CPU for every run. Only first-touch moves.
struct HostPages {
    uint8_t* data = nullptr;
    size_t size = 0, page = 0;
    unsigned node = 0;

    void Allocate(const Bytes& expected, int touchCpu, unsigned target)
    {
        node = target;
        size = expected.size();
        page = sysconf(_SC_PAGESIZE);
        Require(page && !(size % page), "source not page aligned");
        // Guards make this mapping identifiable by its exact start address in numa_maps.
        void* mapping = mmap(nullptr, size + 2 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        Require(mapping != MAP_FAILED, "mmap failed");
        data = static_cast<uint8_t*>(mapping) + page;
        CHECK(mprotect(data, size, PROT_READ | PROT_WRITE));
        CHECK(madvise(data, size, MADV_NOHUGEPAGE));
        int actualCpu = -1;
        std::thread initializer([&] {
            cpu_set_t affinity;
            CPU_ZERO(&affinity);
            CPU_SET(touchCpu, &affinity);
            if (sched_setaffinity(0, sizeof(affinity), &affinity)) return;
            actualCpu = sched_getcpu();
            std::memcpy(data, expected.data(), size);
        });
        initializer.join();
        Require(actualCpu == touchCpu, "cannot pin initializer to requested CPU");
        CheckPlacement("first-touch");
    }

    void CheckPlacement(const char* when) const
    {
        std::ifstream mappings("/proc/self/numa_maps");
        std::string line;
        while (std::getline(mappings, line)) {
            std::istringstream fields(line);
            uintptr_t start = 0;
            fields >> std::hex >> start;
            if (start != reinterpret_cast<uintptr_t>(data)) continue;
            unsigned long total = 0, expected = 0;
            std::string field;
            while (fields >> field) {
                unsigned current;
                unsigned long count;
                if (std::sscanf(field.c_str(), "N%u=%lu", &current, &count) != 2) continue;
                total += count;
                if (current == node) expected += count;
            }
            std::printf("[numa] %s node=%u pages=%lu/%lu required=%zu\n", when, node, expected, total, size / page);
            Require(total == size / page && expected == total, "wrong NUMA placement");
            return;
        }
        throw std::runtime_error("source mapping missing from numa_maps");
    }

    void Release() const
    {
        if (data) CHECK(munmap(data - page, size + 2 * page));
    }
};

struct HostTarget {
    bool ownsUrma = false;
    urma_context_t* ctx = nullptr;
    urma_jfc_t* cq = nullptr;
    urma_jfr_t* receive = nullptr;
    urma_jetty_t* jetty = nullptr;
    urma_token_id_t* tokenId = nullptr;
    urma_target_seg_t* segment = nullptr;
    HostPages pages;
    Bytes expected;

    void Open(const char* name, EndpointDesc& desc)
    {
        urma_init_attr_t init{};
        // The CANN stack may already have initialized liburma for this process.
        const int initStatus = urma_init(&init);
        if (initStatus != URMA_EEXIST) Check(initStatus, "urma_init");
        ownsUrma = initStatus == 0;
        auto* device = HostHandle(urma_get_device_by_name(const_cast<char*>(name)), "urma_get_device_by_name");
        uint32_t count = 0;
        auto* list = HostHandle(urma_get_eid_list(device, &count), "urma_get_eid_list");
        unsigned matches = 0;
        for (unsigned position = 0; position < count; ++position) {
            if (std::memcmp(list[position].eid.raw, desc.addr.eid.raw, 16)) continue;
            desc.addr.eidIndex = list[position].eid_index;
            ++matches;
        }
        urma_free_eid_list(list);
        Require(matches == 1, "Host EID missing or ambiguous on selected device");
        std::ifstream numa(std::string("/sys/class/ubcore/") + name + "/device/numa");
        int nicNode = -1;
        numa >> std::hex >> nicNode;
        Require(nicNode >= 0, "could not read UDMA NUMA node");
        std::printf("[host] device=%s numa=%d eid=%s index=%u\n", name, nicNode,
                    EidString(desc.addr.eid).c_str(), desc.addr.eidIndex);
        ctx = HostHandle(urma_create_context(device, desc.addr.eidIndex), "urma_create_context");
    }

    void Register(Region& source, const Options& opt, int touchCpu, unsigned node)
    {
        expected.assign(opt.blocks * opt.SrcStride(), 0x5a);
        FillBlocks(expected, opt, opt.SrcStride());
        pages.Allocate(expected, touchCpu, node);
        tokenId = HostHandle(urma_alloc_token_id(ctx), "urma_alloc_token_id");
        urma_seg_cfg_t cfg{};
        cfg.va = reinterpret_cast<uint64_t>(pages.data);
        cfg.len = pages.size;
        cfg.token_id = tokenId;
        cfg.token_value.token = std::random_device{}();
        cfg.flag.bs.token_id_valid = URMA_TOKEN_ID_VALID;
        cfg.flag.bs.token_policy = URMA_TOKEN_PLAIN_TEXT;
        cfg.flag.bs.access = URMA_ACCESS_READ;
        segment = HostHandle(urma_register_seg(ctx, &cfg), "urma_register_seg");
        const auto& registered = segment->seg;
        Require(registered.ubva.va == cfg.va && registered.len == cfg.len, "unexpected Host segment");
        source.va = cfg.va;
        source.size = cfg.len;
        source.token = cfg.token_value.token;
        Require(registered.token_id == tokenId->token_id, "unexpected Host segment token ID");
        // C310 WQE rmt_obj_id uses bits 27:8 of liburma's raw segment ID (trs_master_async.c).
        source.tid = (registered.token_id >> 8) & 0xfffff;
        pages.CheckPlacement("registered");
    }

    void Prepare(EndpointDesc& desc, const HccpEid& npuEid)
    {
        urma_jfc_cfg_t completion{};
        completion.depth = 64;
        cq = HostHandle(urma_create_jfc(ctx, &completion), "urma_create_jfc");
        urma_jfr_cfg_t receiver{};
        receiver.depth = 32;
        receiver.max_sge = 1;
        receiver.trans_mode = URMA_TM_RM;
        receiver.jfc = cq;
        receiver.flag.bs.token_policy = URMA_TOKEN_PLAIN_TEXT;
        receiver.token_value.token = std::random_device{}();
        receive = HostHandle(urma_create_jfr(ctx, &receiver), "urma_create_jfr");
        urma_jetty_cfg_t config{};
        config.flag.bs.share_jfr = 1;
        config.shared.jfr = receive;
        config.jfs_cfg.jfc = cq;
        config.jfs_cfg.depth = 32;
        config.jfs_cfg.max_sge = config.jfs_cfg.max_rsge = 1;
        config.jfs_cfg.trans_mode = URMA_TM_RM;
        jetty = HostHandle(urma_create_jetty(ctx, &config), "urma_create_jetty");
        Require(!std::memcmp(jetty->jetty_id.eid.raw, desc.addr.eid.raw, 16), "Jetty EID mismatch");
        Require(!std::memcmp(segment->seg.ubva.eid.raw, desc.addr.eid.raw, 16), "segment EID mismatch");

        // Same layout as HCCP's RsJettyKeyInfo. Only the initiator imports the target Jetty.
        struct ImportKey {
            urma_jetty_id_t id;
            urma_transport_mode_t mode;
        } key{jetty->jetty_id, URMA_TM_RM};
        auto& target = desc.jetty[0];
        static_assert(sizeof(key) <= sizeof(target.key.value));
        std::memcpy(target.key.value, &key, sizeof(key));
        target.key.size = sizeof(key);
        target.token = receiver.token_value.token;
        target.psn = 1;
        urma_get_tp_cfg_t query{};
        query.flag.bs.ctp = 1;
        query.trans_mode = URMA_TM_RM;
        query.local_eid = jetty->jetty_id.eid;
        std::memcpy(query.peer_eid.raw, npuEid.raw, 16);
        uint32_t count = 1;
        urma_tp_info_t path{};
        CHECK(urma_get_tp_list(ctx, &query, &count, &path));
        Require(count == 1 && path.tp_handle, "no Host CTP");
        target.tpHandle = path.tp_handle;
        std::puts("[host] read-only segment, Jetty and Host CTP ready");
    }

    void Verify() const
    {
        pages.CheckPlacement("final");
        Require(std::equal(expected.begin(), expected.end(), pages.data), "Host source changed");
    }

    void Close()
    {
        if (jetty) CHECK(urma_delete_jetty(jetty));
        if (receive) CHECK(urma_delete_jfr(receive));
        if (cq) CHECK(urma_delete_jfc(cq));
        if (segment) CHECK(urma_unregister_seg(segment));
        if (tokenId) CHECK(urma_free_token_id(tokenId));
        pages.Release();
        if (ctx) CHECK(urma_delete_context(ctx));
        if (ownsUrma) CHECK(urma_uninit());
    }
};

} // namespace
