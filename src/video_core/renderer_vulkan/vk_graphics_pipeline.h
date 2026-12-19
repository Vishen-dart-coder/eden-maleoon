// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <utility>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <type_traits>
#include <vector>

#include "common/thread_worker.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "video_core/renderer_vulkan/pipeline_helper.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_descriptor_buffer.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCore {
class ShaderNotify;
}

namespace Vulkan {

/// Pipelines Huawei's compiler takes seconds to minutes on; not precompiled at boot.
namespace HuaweiSlowPipelines {
void SetPath(const std::filesystem::path& path);
bool Contains(u64 hash);
} // namespace HuaweiSlowPipelines

/// Pipelines the game actually drew in recent sessions; these are the ones worth preloading.
namespace HuaweiUsedPipelines {
// Preloading stops earlier if memory runs low (PreloadMemoryIsLow)
inline constexpr size_t MAX_PRELOADS = 2000;
void SetPath(const std::filesystem::path& path);
/// Number of pipelines remembered from earlier sessions (at most MAX_PRELOADS)
size_t HistorySize();
bool WasUsedRecently(u64 hash);
void MarkUsed(u64 hash);
} // namespace HuaweiUsedPipelines

/// Huawei's compiler used to crash on geometry stages. Each game tries them once; if the driver
/// crashes or hangs, they are skipped from then on.
namespace HuaweiGeometry {
void SetPath(const std::filesystem::path& path);
bool Allowed();
void BeginCompile();
void EndCompile(bool success);
} // namespace HuaweiGeometry


struct GraphicsPipelineCacheKey {
    std::array<u64, 6> unique_hashes;
    FixedPipelineState state;

    size_t Hash() const noexcept;

    bool operator==(const GraphicsPipelineCacheKey& rhs) const noexcept;

    bool operator!=(const GraphicsPipelineCacheKey& rhs) const noexcept {
        return !operator==(rhs);
    }

    size_t Size() const noexcept {
        return sizeof(unique_hashes) + state.Size();
    }
};
static_assert(std::has_unique_object_representations_v<GraphicsPipelineCacheKey>);
static_assert(std::is_trivially_copyable_v<GraphicsPipelineCacheKey>);
static_assert(std::is_trivially_constructible_v<GraphicsPipelineCacheKey>);

} // namespace Vulkan

namespace std {
template <>
struct hash<Vulkan::GraphicsPipelineCacheKey> {
    size_t operator()(const Vulkan::GraphicsPipelineCacheKey& k) const noexcept {
        return k.Hash();
    }
};
} // namespace std

namespace Vulkan {

class Device;
class PipelineStatistics;
class RenderPassCache;
class RescalingPushConstant;
class RenderAreaPushConstant;
class Scheduler;

/// Whether attachment 0's dual-source blending is drawn in two passes, for devices without it
[[nodiscard]] bool UsesDualSourceEmulation(const Device& device, const FixedPipelineState& state);

class GraphicsPipeline {
    static constexpr size_t NUM_STAGES = Tegra::Engines::Maxwell3D::Regs::MaxShaderStage;

public:
    explicit GraphicsPipeline(
        Scheduler& scheduler, BufferCache& buffer_cache, TextureCache& texture_cache,
        vk::PipelineCache& pipeline_cache, VideoCore::ShaderNotify* shader_notify,
        const Device& device, DescriptorPool& descriptor_pool,
        GuestDescriptorQueue& guest_descriptor_queue,
        DescriptorBufferRing& descriptor_buffer_ring, Common::ThreadWorker* worker_thread,
        PipelineStatistics* pipeline_statistics, RenderPassCache& render_pass_cache,
        const GraphicsPipelineCacheKey& key, std::array<vk::ShaderModule, NUM_STAGES> stages,
        const std::array<const Shader::Info*, NUM_STAGES>& infos,
        vk::ShaderModule dual_source_fragment = {});

    /// Pipeline drawn first to scale the target by the second colour, or null
    [[nodiscard]] VkPipeline DualSourcePassHandle() const noexcept {
        return *dual_source_pass;
    }
    [[nodiscard]] VkPipeline Handle() const noexcept {
        return *pipeline;
    }
    [[nodiscard]] bool MayDrawDualSourcePass() const noexcept {
        return may_draw_dual_source_pass;
    }

    bool HasDynamicVertexInput() const noexcept { return key.state.dynamic_vertex_input; }
    bool SupportsAlphaToCoverage() const noexcept {
        return fragment_has_color0_output;
    }

    bool SupportsAlphaToOne() const noexcept {
        return fragment_has_color0_output;
    }

    bool UsesExtendedDynamicState() const noexcept {
        return key.state.extended_dynamic_state != 0;
    }
    GraphicsPipeline& operator=(GraphicsPipeline&&) noexcept = delete;
    GraphicsPipeline(GraphicsPipeline&&) noexcept = delete;

    GraphicsPipeline& operator=(const GraphicsPipeline&) = delete;
    GraphicsPipeline(const GraphicsPipeline&) = delete;

    void AddTransition(GraphicsPipeline* transition);

    bool Configure(bool is_indexed) {
        return configure_func(this, is_indexed);
    }

    /// True when a shader samples a texture whose handle arrives as a vertex attribute.
    [[nodiscard]] bool UsesAttributeHandle() const noexcept {
        return uses_attribute_handle;
    }

    /// Handle bound to those textures by the next Configure.
    void SetAttributeHandle(u32 handle) noexcept {
        attribute_handle = handle;
    }

    [[nodiscard]] GraphicsPipeline* Next(const GraphicsPipelineCacheKey& current_key) noexcept {
        if (key == current_key) {
            return this;
        }
        const auto it{std::find(transition_keys.begin(), transition_keys.end(), current_key)};
        return it != transition_keys.end() ? transitions[std::distance(transition_keys.begin(), it)]
                                           : nullptr;
    }

    /// Waits briefly for an in-flight build so fast pipelines draw on their first frame instead
    /// of being skipped. Each pipeline gets a small total budget; GPU thread only.
    /// True the first time it is called for this pipeline
    [[nodiscard]] bool MarkUsedOnce() noexcept {
        return !std::exchange(marked_used, true);
    }

    [[nodiscard]] bool WaitBuiltWithinBudget() {
        using namespace std::chrono;
        if (IsBuilt()) {
            return true;
        }
        if (wait_budget.count() <= 0) {
            return false;
        }
        // All waits share a per-frame allowance, so a burst of new pipelines shows up as a few
        // skipped draws instead of frames held for hundreds of milliseconds
        const auto start = steady_clock::now();
        if (start - wait_window_start >= microseconds{16667}) {
            wait_window_start = start;
            wait_window_used = nanoseconds{0};
        }
        const nanoseconds window_left = frame_wait_cap - wait_window_used;
        if (window_left.count() <= 0) {
            return false;
        }
        const nanoseconds timeout = std::min<nanoseconds>(wait_budget, window_left);
        std::unique_lock lock{build_mutex};
        const bool built = build_condvar.wait_for(
            lock, timeout, [this] { return is_built.load(std::memory_order::relaxed); });
        const auto waited = steady_clock::now() - start;
        wait_budget -= duration_cast<milliseconds>(waited);
        wait_window_used += duration_cast<nanoseconds>(waited);
        return built;
    }

    /// Longest the GPU thread waits for in-flight builds per 1/60 s, summed over all pipelines
    static void SetFrameWaitCap(std::chrono::milliseconds cap) noexcept {
        frame_wait_cap = cap;
    }

    [[nodiscard]] bool IsBuilt() const noexcept {
        return is_built.load(std::memory_order::relaxed);
    }

    /// A stage writes memory (storage buffers, images, global memory)
    [[nodiscard]] bool HasSideEffects() const noexcept {
        return has_side_effects;
    }

    template <typename Spec>
    static auto MakeConfigureSpecFunc() {
        return [](GraphicsPipeline* pl, bool is_indexed) { return pl->ConfigureImpl<Spec>(is_indexed); };
    }

    void SetEngine(Tegra::Engines::Maxwell3D* maxwell3d_, Tegra::MemoryManager* gpu_memory_) {
        maxwell3d = maxwell3d_;
        gpu_memory = gpu_memory_;
    }

private:
    template <typename Spec>
    bool ConfigureImpl(bool is_indexed);

    bool ConfigureDraw(const RescalingPushConstant& rescaling,
                       const RenderAreaPushConstant& render_are);

    void MakePipeline(VkRenderPass render_pass);

    void Validate();

    const GraphicsPipelineCacheKey key;
    Tegra::Engines::Maxwell3D* maxwell3d;
    Tegra::MemoryManager* gpu_memory;
    const Device& device;
    TextureCache& texture_cache;
    BufferCache& buffer_cache;
    vk::PipelineCache& pipeline_cache;
    Scheduler& scheduler;
    GuestDescriptorQueue& guest_descriptor_queue;
    DescriptorBufferRing& descriptor_buffer_ring;

    bool (*configure_func)(GraphicsPipeline*, bool){};

    std::vector<GraphicsPipelineCacheKey> transition_keys;
    std::vector<GraphicsPipeline*> transitions;

    std::array<vk::ShaderModule, NUM_STAGES> spv_modules;

    std::array<Shader::Info, NUM_STAGES> stage_infos;
    std::array<u32, 5> enabled_uniform_buffer_masks{};
    VideoCommon::UniformBufferSizes uniform_buffer_sizes{};
    u32 num_descriptor_entries{};
    size_t num_image_elements{};
    u32 num_textures{};
    u32 attribute_handle{};
    bool uses_attribute_handle{};
    bool fragment_has_color0_output{};

    vk::DescriptorSetLayout descriptor_set_layout;
    DescriptorAllocator descriptor_allocator;
    vk::PipelineLayout pipeline_layout;
    vk::DescriptorUpdateTemplate descriptor_update_template;
    vk::Pipeline pipeline;
    vk::ShaderModule dual_source_module;
    vk::Pipeline dual_source_pass;
    bool may_draw_dual_source_pass{};

    DescriptorBufferLayout descriptor_buffer_layout;
    std::vector<DescriptorUpdateEntry> last_descriptor_payload;
    bool has_side_effects{false};
    VkDeviceSize last_descriptor_buffer_offset{};
    u32 last_descriptor_buffer_chunk{};
    u64 last_descriptor_buffer_generation{};

    std::condition_variable build_condvar;
    std::mutex build_mutex;
    std::chrono::milliseconds wait_budget{600};
    // GPU thread only
    static inline std::chrono::milliseconds frame_wait_cap{600};
    static inline std::chrono::steady_clock::time_point wait_window_start{};
    static inline std::chrono::nanoseconds wait_window_used{};
    bool marked_used{};
    std::atomic_bool is_built{false};
    bool uses_push_descriptor{false};
    bool uses_descriptor_buffer{false};
};

} // namespace Vulkan
