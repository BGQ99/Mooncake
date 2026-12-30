// Copyright 2026 KVCache.AI
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <atomic>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include "ub_reliability/device.h"

namespace coro_io::detail {
namespace ubrel = mooncake::ub_reliability;

// One Device per logical socket. The engine owns every physical queue.
// The host pins the native context and existing pool registration.
class urma_reliable_backend {
    struct Resources {
        Resources* next{};
        std::shared_ptr<void> pool;
        std::unique_ptr<ubrel::Device> device;
    };
    std::unique_ptr<Resources> resources_ = std::make_unique<Resources>();
    urma_target_seg_t* local_{};
    urma_target_jetty_t* target_{};
    bool pooled_, stats_;
    uint16_t members_;
    size_t socket_id_{}, anchor_{};
    bool connected_{}, paths_{};

    static bool enabled(const char* name) {
        const char* value = std::getenv(name);
        return value && !std::strcmp(value, "1");
    }

    static void log_event(const char* line) noexcept {
        std::fprintf(stderr, "%s\n", line);
    }

   public:
    urma_reliable_backend(bool pooled, uint16_t members, bool stats,
                          size_t socket_id)
        : pooled_(pooled), stats_(stats), members_(members),
          socket_id_(socket_id), paths_(enabled("MC_UB_RM_PATH_STATS")) {}

    bool open(std::shared_ptr<urma_context_t> context, std::shared_ptr<void> pool,
              urma_target_seg_t* registration, uint32_t depth,
              urma_jfr_cfg_t rx, urma_jetty_cfg_t jetty,
              std::chrono::milliseconds timeout, urma_jetty_id_t& id) {
        ubrel::Rail rail{};
        rail.id = 1;
        rail.context = std::move(context);
        rail.jfc.depth = depth;
        rail.jfr = rx;
        rail.jetty = jetty;
        ubrel::Options options{};
        options.pool_enabled = options.software_ordered_send_imm = pooled_;
        options.send_jettys_per_rail = members_;
        options.collect_send_stats = stats_;
        options.diagnostic_id = socket_id_;
        if (paths_) options.path_stats_log = log_event;
        if (enabled("MC_UB_RM_FAULT_DIAG")) options.fault_log = log_event;
        options.fail_on_rail_fault = true;
        options.send_timeout = timeout;
        resources_->pool = std::move(pool);
        auto& device = resources_->device;
        auto created = ubrel::Device::create({rail}, options, &device);
        if (!created) return false;
        device = std::move(created);
        local_ = device->borrowLocalSegment(registration);
        const auto ids = device->jettyIds();
        if (!local_ || ids.size() != 1) return false;
        id = ids.front();
        anchor_ = id.id;
        return true;
    }

    bool bind(urma_rjetty_t remote, urma_token_t token) {
        ubrel::Peer peer{};
        peer.jetty = remote;
        peer.token = token;
        target_ = resources_->device->importJetty({peer});
        return target_ != nullptr;
    }
    bool ready() const { return local_ != nullptr; }
    urma_target_jetty_t* target() const { return target_; }

    int receive(urma_jfr_wr_t& wr, urma_jfr_wr_t*& bad) {
        wr.src.sge->tseg = local_;
        return resources_->device->postJfrWr(&wr, &bad);
    }

    int send(urma_jfs_wr_t& wr, urma_jfs_wr_t*& bad) {
        if (wr.send.src.num_sge) wr.send.src.sge->tseg = local_;
        return resources_->device->postJettySendWr(&wr, &bad);
    }

    int poll(int count, urma_cr_t* records) {
        return resources_->device->pollJfc(count, records);
    }

    auto stats() const { return resources_->device->sendPoolStats(); }

    const char* connected() {
        connected_ = true;
        return pooled_ ? "Reliable Device Pooled" : "Reliable Device Fixed";
    }

    bool needs_timer() const { return paths_ || stats_; }

    void sample() {
        if (paths_) resources_->device->reportPathStats();
        report("periodic");
    }

    void report(const char* phase) const noexcept {
        if (!stats_ || !connected_) return;
        try {
            const auto s = stats();
            std::fprintf(stderr,
                "UB SEND_IMM socket=%zu phase=%s anchor=%zu "
                "physical_ok=%zu submitted=%zu inflight=%zu peak=%zu pressure=%zu "
                "leases=%zu returned=%zu retired=%zu post_errors=%zu unknown=%zu\n",
                socket_id_, phase, anchor_, size_t(s.reliable), size_t(s.submitted),
                s.inflight, s.peak, size_t(s.pressure), size_t(s.leases),
                size_t(s.returned), size_t(s.retired), size_t(s.failures),
                size_t(s.ambiguous));
            for (size_t i = 1; i < s.by_slot.size(); ++i)
                std::fprintf(stderr,
                    "UB SEND_IMM socket=%zu phase=%s slot=%zu jetty=%u posts=%zu\n",
                    socket_id_, phase, i, s.jetty_ids[i], size_t(s.by_slot[i]));
        } catch (const std::bad_alloc&) {
            // Snapshot allocation must not interfere with socket shutdown.
        }
    }

    bool drain() {
        if (!resources_ || !resources_->device) return true;
        auto& device = resources_->device;
        device->beginStop();
        std::array<urma_cr_t, 64> discarded{};
        if (poll(discarded.size(), discarded.data()) < 0) return false;
        if (device->close() != 0) return false;
        report("final");
        device.reset();
        target_ = nullptr;
        local_ = nullptr;
        return true;
    }

    // Last resort when the executor itself disappears before provider proof.
    // Process lifetime pin: destruction would unmap live DMA memory.
    void quarantine() noexcept {
        report("quarantine");
        std::fputs("UB reliable socket: unproven drain, retaining DMA resources\n",
                   stderr);
        static std::atomic<Resources*> pinned{};
        auto* node = resources_.release();
        node->next = pinned.load();
        while (!pinned.compare_exchange_weak(node->next, node)) {}
        target_ = nullptr;
        local_ = nullptr;
    }
};
}  // namespace coro_io::detail
