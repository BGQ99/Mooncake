// Copyright 2026 KVCache.AI
// SPDX-License-Identifier: Apache-2.0
#include "fake_urma.h"
#include <thread>
#include <ylt/coro_io/urma/urma_socket.hpp>
#include <ylt/coro_io/urma/urma_rpc_env.hpp>

using namespace std::chrono_literals;
static void verify(bool value, const char* expr, int line) {
    if (value) return;
    std::fprintf(stderr, "line %d: %s\n", line, expr);
    std::abort();
}
#define VERIFY(x) verify((x), #x, __LINE__)

// Native event-mode entry points must never run in this polling test.
extern "C" {
urma_status_t urma_delete_context(urma_context_t*) { std::abort(); }
urma_status_t urma_delete_jfce(urma_jfce_t*) { std::abort(); }
#ifndef YLT_URMA_NO_JFC_MODERATION
urma_status_t urma_modify_jfc(urma_jfc_t*, urma_jfc_attr_t*) { std::abort(); }
#endif
urma_status_t urma_rearm_jfc(urma_jfc_t*, bool) { std::abort(); }
int urma_wait_jfc(urma_jfce_t*, uint32_t, int, urma_jfc_t**) { std::abort(); }
void urma_ack_jfc(urma_jfc_t**, uint32_t*, uint32_t) { std::abort(); }
}

enum class Case { Pooled, Fixed, Unknown, Fenced, PollFailure, Deadline };
static void exercise(Case test) {
    auto& hw = fake::state;
    hw = {};
    asio::io_context io;
    coro_io::ExecutorWrapper<> executor{io.get_executor()};
    auto ctx = std::make_shared<urma_context_t>();
    ctx->eid_index = 1;
    auto pool = std::make_shared<coro_io::urma_buffer_pool_t>(ctx.get(), 4096, 32);
    VERIFY(pool->is_valid());
    auto s = std::make_shared<coro_io::detail::urma_socket_shared_state_t>(
        std::make_shared<coro_io::urma_device_wrapper_t>(), &executor, 4, 4, 16);
    s->buffer_pool_ = pool;
    s->configure_ordering(2, 8, 1000ms);
    s->backend_ = std::make_unique<coro_io::detail::urma_reliable_backend>(
        test != Case::Fixed, 3, true);
    s->set_send_capacity(6);
    urma_jfr_cfg_t rx{};
    urma_jetty_cfg_t tx{};
    rx.depth = 5;
    tx.jfs_cfg.depth = 6;
    rx.trans_mode = tx.jfs_cfg.trans_mode = URMA_TM_RM;
    rx.max_sge = tx.jfs_cfg.max_sge = 1;
    urma_rjetty_t remote{};
    remote.type = URMA_JETTY;
    remote.trans_mode = URMA_TM_RM;
    VERIFY(s->backend_->open(ctx, pool, pool->registration(), 16, rx, tx,
                             1000ms, remote.jetty_id));
    VERIFY(!s->fill_recv_queue());
    VERIFY(hw.calls.size() == 4);
    VERIFY(s->backend_->bind(remote, {}));
    size_t first_pending = 0;
    int completed = 0;
    if (test == Case::PollFailure) {
        hw.poll_error = -EIO;
        s->poll_once();
        VERIFY(s->has_close_);
    } else if (test != Case::Pooled) {
        if (test == Case::Fenced) hw.unknown = EIO;
        if (test == Case::Unknown) {
            hw.hold_marker = true;
            hw.unknown = EIO;
            s->retry_timeout_ = 5ms;
        }
        if (test == Case::Deadline) s->retry_timeout_ = 0ms;
        s->post_send(pool->get_buffer(), 1, [&](auto result) {
            VERIFY(bool(result.first) == (test != Case::Fixed));
            ++completed;
        });
        if (test == Case::Fixed) {
            VERIFY(hw.calls.at(4).jetty->jetty_id.id == remote.jetty_id.id);
            hw.finish(4, 1);
            VERIFY(!s->poll_completion().first);
        } else if (test == Case::Unknown) {
            VERIFY(hw.calls.size() == 5);
            std::this_thread::sleep_for(10ms);
            s->poll_once();
            VERIFY(s->has_close_);
            VERIFY(pool->outstanding_buffer_count() == 5);
            hw.finish(4, 1);
            urma_cr_t marker{};
            marker.local_id = hw.calls[4].jetty->jetty_id.id;
            marker.status = URMA_CR_WR_FLUSH_ERR_DONE;
            hw.cq[hw.calls[4].jfc].push_back(marker);
        } else if (test == Case::Fenced) {
            // A returned flush marker and empty SQ prove release before timeout.
            s->poll_once();
            VERIFY(s->has_close_ && hw.calls.size() == 5);
            VERIFY(pool->outstanding_buffer_count() == 4);
        } else {
            VERIFY(s->has_close_ && hw.calls.size() == 4);
        }
        VERIFY(completed == 1);
    } else {
        const std::string data[] = {"first", "second", "third!"};
        hw.reject = EAGAIN;
        for (int i = 0; i < 3; ++i) {
            auto b = pool->get_buffer();
            std::memcpy(b.addr, data[i].data(), data[i].size());
            s->post_send(b, data[i].size(), [&, i](auto result) {
                VERIFY(!result.first && result.second == data[i].size());
                VERIFY(completed++ == i);
            });
        }
        VERIFY(s->wire_send_order_.current() == 0);
        VERIFY(!s->poll_completion().first);
        VERIFY(hw.calls.size() == 8);
        VERIFY(s->backend_->stats().peak == 3);
        for (int i = 0; i < 3; ++i) {
            auto& c = hw.calls.at(5 + i);
            VERIFY(c.tx.opcode == URMA_OPC_SEND_IMM && c.tx.send.imm_data == unsigned(i));
            VERIFY(c.tx.tjetty == hw.calls[5].tx.tjetty);
            VERIFY(c.jetty != hw.calls[5 + (i + 1) % 3].jetty);
        }
        for (int i = 0; i < 3; ++i) {
            const auto& tx = hw.calls[5 + (i + 1) % 3].tx.send;
            auto len = tx.src.sge->len;
            std::memcpy(reinterpret_cast<void*>(hw.calls[i].rx.src.sge->addr),
                        reinterpret_cast<void*>(tx.src.sge->addr), len);
            hw.finish(i, len);
            auto& cr = hw.cq[hw.calls[i].jfc].back();
            cr.opcode = URMA_CR_OPC_SEND_WITH_IMM;
            cr.imm_data = tx.imm_data;
            VERIFY(!s->poll_completion().first);
        }
        for (int i : {2, 1, 0}) {
            hw.finish(5 + i, data[i].size());
            VERIFY(!s->poll_completion().first);
            VERIFY(completed == (i ? 0 : 3));
            // Four posted RX, three buffered RX and all TX until FIFO release.
            VERIFY(pool->outstanding_buffer_count() == (i ? 10 : 7));
        }
        for (auto& expected : data) {
            std::string value;
            s->async_receive([&](auto result) {
                VERIFY(!result.first);
                value.assign(static_cast<char*>(s->recv_buffer_.addr), result.second);
                pool->return_buffer(s->recv_buffer_);
            });
            VERIFY(value == expected);
        }
        first_pending = 3;
    }
    s->close();
    for (size_t i = first_pending; i < hw.calls.size(); ++i)
        if (hw.calls[i].receive) hw.finish(i, 0, URMA_CR_WR_FLUSH_ERR);
    io.run_for(50ms);
    VERIFY(s->drained_);
    if (test == Case::Unknown) VERIFY(completed == 1 && hw.calls.size() == 5);
    s.reset();
    VERIFY(pool->outstanding_buffer_count() == 0);
    pool.reset();
    VERIFY(hw.live == 0);
}

int main() {
    coro_io::urma_socket_t::config_t config;
    config.reliability = config.send_pool = true;
    config.event_mode = config.shared_jfc = false;
    config.order_mode = 2;
    config.validate_backend();
    for (int i = 0; i < 4; ++i) {
        auto bad = config;
        if (i == 0) bad.order_mode = 1;
        if (i == 1) bad.shared_jfc = true;
        if (i == 2) bad.event_mode = true;
        if (i == 3) bad.send_jettys = 1;
        try {
            bad.validate_backend();
            VERIFY(false);
        } catch (const std::invalid_argument&) {}
    }
    for (auto test : {Case::Pooled, Case::Fixed, Case::Unknown,
                      Case::Deadline, Case::PollFailure, Case::Fenced, Case::Pooled})
        exercise(test);
}
