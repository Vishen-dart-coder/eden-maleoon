// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>

#include "common/common_types.h"
#include "common/logging.h"

namespace Vulkan::FrameStats {

enum Counter : size_t {
    Draws,
    Clears,
    Dispatches,
    RenderPasses,
    GraphicsPipelines,
    ComputePipelines,
    NumCounters,
};

inline std::atomic<u64> counters[NumCounters]{};

inline void Add(Counter counter) noexcept {
    counters[counter].fetch_add(1, std::memory_order_relaxed);
}

/// Called once per presented frame; logs per-frame averages about once a second.
inline void OnFrame() {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point window_start = Clock::now();
    static u64 frames = 0;
    ++frames;
    const auto now = Clock::now();
    const auto elapsed = std::chrono::duration<double>(now - window_start).count();
    if (elapsed < 1.0) {
        return;
    }
    u64 totals[NumCounters];
    for (size_t i = 0; i < NumCounters; ++i) {
        totals[i] = counters[i].exchange(0, std::memory_order_relaxed);
    }
    const double per_frame = 1.0 / static_cast<double>(frames);
    LOG_INFO(Render_Vulkan,
             "Frame stats: {:.1f} fps, {:.2f} ms/frame | per frame: {:.0f} draws, {:.0f} clears, "
             "{:.0f} dispatches, {:.1f} render passes | new pipelines this second: {} graphics, "
             "{} compute",
             static_cast<double>(frames) / elapsed, elapsed * 1000.0 * per_frame,
             static_cast<double>(totals[Draws]) * per_frame,
             static_cast<double>(totals[Clears]) * per_frame,
             static_cast<double>(totals[Dispatches]) * per_frame,
             static_cast<double>(totals[RenderPasses]) * per_frame, totals[GraphicsPipelines],
             totals[ComputePipelines]);
    frames = 0;
    window_start = now;
}

} // namespace Vulkan::FrameStats
