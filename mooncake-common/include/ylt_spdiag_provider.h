#pragma once

#include <cstdint>
#include <exception>
#include <optional>

#include "spdiag/perf_point.h"

// Share the host's slot numbering without running auto_perf.h registration
// from every translation unit that includes YLT.
namespace ylt::rpc_perf {

enum class Key : uint32_t {
    NONE = 0,
#define PERF_KEY_DEF(key, module, point) key,
#include "mooncake_perf_points.def"
#undef PERF_KEY_DEF
    COUNT
};

static_assert(static_cast<uint32_t>(Key::COUNT) <= SpDiag::MAX_PERF_SLOTS,
              "Mooncake and YLT PerfKeys exceed the SpDiag SDK slot capacity");

using Level = SpDiag::PerfLevel;

class Point {
   public:
    Point() = default;
    Point(Key key, Level level, bool enabled = true,
          bool cross_thread = false) noexcept {
        if (enabled) start(key, level, cross_thread);
    }

    ~Point() {
        if (point_ && std::uncaught_exceptions() > exceptions_at_start_) {
            end(false);
        }
    }

    void start(Key key, Level level, bool cross_thread = false) noexcept {
        if (point_) return;
        exceptions_at_start_ = std::uncaught_exceptions();
        try {
            if (cross_thread) {
                point_.emplace(key, SpDiag::global_perf, level);
            } else {
                point_.emplace(key, level);
            }
            point_->Start();
        } catch (...) {
            point_.reset();
        }
    }

    void end(bool success) noexcept {
        if (!point_) return;
        try {
            point_->End(success ? 0 : -1);
        } catch (...) {
            // Diagnostics must never change the outcome of an RPC.
        }
        point_.reset();
    }

    void abandon() noexcept {
        // The SDK destructor abandons an unfinished point. Calling Abandon()
        // explicitly before destruction can count it twice with SpDiag 1.0.0.
        point_.reset();
    }

   private:
    std::optional<SpDiag::PerfPoint> point_;
    int exceptions_at_start_ = 0;
};

}  // namespace ylt::rpc_perf
