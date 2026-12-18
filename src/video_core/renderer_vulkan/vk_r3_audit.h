// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <tuple>
#include <type_traits>
#include <utility>

#include "common/logging.h"
#include "video_core/headchi_r_lean.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan::R3Audit {

// Check mode only. The original setter lambdas execute on an inert command
// buffer. The candidate is observed at dispatch, after all lean-state optimizations.
// Use individual fields, never padding bytes, pointers or value hashes.
enum Field : u32 {
    Bias, Blend, Bounds, Line, Cull, Compare, Face, BoundsOn, Test, Write, Stencil,
    Topology, Restart, Discard, BiasOn, Logic, Color, RefFront, RefBack, MaskFront,
    MaskBack, CompareFront, CompareBack, OpFront, OpBack, Viewports, Scissors, Input,
    Count, DrawCall, Strides,
};

inline constexpr std::array FieldNames{
    "Bias",
    "Blend",
    "Bounds",
    "Line",
    "Cull",
    "Compare",
    "Face",
    "BoundsOn",
    "Test",
    "Write",
    "Stencil",
    "Topology",
    "Restart",
    "Discard",
    "BiasOn",
    "Logic",
    "Color",
    "RefFront",
    "RefBack",
    "MaskFront",
    "MaskBack",
    "CompareFront",
    "CompareBack",
    "OpFront",
    "OpBack",
    "Viewports",
    "Scissors",
    "Input",
};
static_assert(FieldNames.size() == Count && Count <= 32);

inline u32 Bits(float f) { return std::bit_cast<u32>(f); }
template <typename T>
inline u32 Bits(T value) { return static_cast<u32>(value); }

struct State {
    u32 valid{};
    std::array<std::array<u32, 8>, Count> values{};
    std::array<std::array<u32, 6>, 16> viewport{};
    std::array<std::array<u32, 4>, 16> scissor{};
    std::array<std::array<u32, 4>, 32> binding{}, attribute{};

    template <typename... T>
    void Set(Field field, T... args) {
        valid |= 1u << field;
        values[field] = {Bits(args)...};
    }

    void SetInput(u32 nb, const VkVertexInputBindingDescription2EXT* b, u32 na,
                  const VkVertexInputAttributeDescription2EXT* a) {
        Set(Input, nb, na);
        for (u32 i = 0; i < nb; ++i) {
            binding[i] = {b[i].binding, b[i].stride, Bits(b[i].inputRate), b[i].divisor};
        }
        for (u32 i = 0; i < na; ++i) {
            attribute[i] = {a[i].location, a[i].binding, Bits(a[i].format), a[i].offset};
        }
    }
    void SetStrides(u32 first, u32 n, const VkDeviceSize* strides) {
        if (!strides || !(valid & (1u << Input))) return;
        for (u32 i = 0; i < values[Input][0]; ++i) {
            auto& b = binding[i];
            if (b[0] >= first && b[0] - first < n) b[1] = Bits(strides[b[0] - first]);
        }
    }
    void SetViewports(u32 first, u32 n, const VkViewport* v) {
        Set(Viewports, first, n);
        for (u32 i = 0; i < n; ++i) {
            viewport[i] = {Bits(v[i].x), Bits(v[i].y), Bits(v[i].width),
                           Bits(v[i].height), Bits(v[i].minDepth), Bits(v[i].maxDepth)};
        }
    }
    void SetScissors(u32 first, u32 n, const VkRect2D* r) {
        Set(Scissors, first, n);
        for (u32 i = 0; i < n; ++i) {
            scissor[i] = {Bits(r[i].offset.x), Bits(r[i].offset.y),
                          r[i].extent.width, r[i].extent.height};
        }
    }
    template <Field F, typename... Args>
    void Capture(Args... args) {
        if constexpr (F == Input) {
            SetInput(args...);
        } else if constexpr (F == Viewports) {
            SetViewports(args...);
        } else if constexpr (F == Scissors) {
            SetScissors(args...);
        } else if constexpr (F == Color) {
            const auto [n, enable] = std::tuple{args...};
            u32 mask = 0;
            for (u32 i = 0; i < n; ++i) mask |= (enable[i] != 0) << i;
            Set(F, n, mask);
        } else if constexpr (F == Blend) {
            const auto* c = (args, ...);
            Set(F, c[0], c[1], c[2], c[3]);
        } else if constexpr (F == Bias && sizeof...(args) == 1) {
            const auto* info = (args, ...);
            const auto* extra = static_cast<const VkDepthBiasRepresentationInfoEXT*>(info->pNext);
            Set(F, info->depthBiasConstantFactor, info->depthBiasClamp, info->depthBiasSlopeFactor,
                1u, extra ? Bits(extra->depthBiasRepresentation) : 0u,
                extra ? extra->depthBiasExact : 0u);
        } else if constexpr (F == RefFront || F == MaskFront || F == CompareFront || F == OpFront) {
            [this](VkStencilFaceFlags faces, auto... entry) {
                if (faces & VK_STENCIL_FACE_FRONT_BIT) this->Set(F, entry...);
                if (faces & VK_STENCIL_FACE_BACK_BIT) this->Set(static_cast<Field>(F + 1), entry...);
            }(args...);
        } else {
            Set(F, args...);
        }
    }

    u32 Difference(const State& actual) const {
        u32 diff = valid & ~actual.valid;
        for (u32 bits = valid & actual.valid; bits; bits &= bits - 1) {
            const auto f = std::countr_zero(bits);
            if (values[f] != actual.values[f] ||
                (f == Viewports && !std::equal(viewport.begin(), viewport.begin() + values[f][1],
                                               actual.viewport.begin())) ||
                (f == Scissors && !std::equal(scissor.begin(), scissor.begin() + values[f][1],
                                              actual.scissor.begin())) ||
                (f == Input && (!std::equal(binding.begin(), binding.begin() + values[f][0],
                                            actual.binding.begin()) ||
                                !std::equal(attribute.begin(), attribute.begin() + values[f][1],
                                            actual.attribute.begin())))) {
                diff |= 1u << f;
            }
        }
        return diff;
    }
};

struct Worker {
    const vk::DeviceDispatch* driver{};
    vk::DeviceDispatch observed{}, inert{};
    State expected{}, actual{};
    bool checking{}, dynamic_input{};
    u64 buffers{}, checked{}, mismatches{}, inputs{}, shader{};

    // Distinguish command attempts from driver calls. A missing parent
    // cannot be hidden by a successful prepass in the same PrepareDraw.
    enum class Role : u32 { None, Direct, Prepass, Parent };
    Role pending{}, last_role{};
    u64 frame_id{~u64{0}}, frame_attempt{}, attempt_tick{}, fragment{};
    u64 attempts{}, missing{}, skipped{}, extra{};

    void CloseAttempt() {
        if (pending == Role::None) return;
        if (++missing <= 16) {
            LOG_ERROR(Render_Vulkan, "Lean-state worker missing draw attempt={} buffer={} shader={:016x} "
                      "frame={} ordinal={} tick={} fs={:016x} role={} missing={}",
                      attempts, buffers, shader, frame_id, frame_attempt, attempt_tick,
                      fragment, static_cast<u32>(pending), missing);
        }
        pending = Role::None;
    }
    void Expect(Role role, u64 frame, u64 tick, u64 vs, u64 fs) {
        CloseAttempt();
        if (frame != frame_id) {
            frame_id = frame;
            frame_attempt = 0;
        }
        ++frame_attempt;
        attempt_tick = tick;
        shader = vs;
        fragment = fs;
        last_role = pending = role;
        ++attempts;
    }
    void Skip() {
        if (pending != Role::None) {
            ++skipped;
            pending = Role::None;
        }
    }
    void End() {
        CloseAttempt();
        checking = false;
        if (attempts && (attempts % 250000 == 0 || attempts == 1)) {
            LOG_INFO(Render_Vulkan, "Lean-state worker attempts={} actual={} cpu_skipped={} "
                     "missing={} extra={} (last two must be 0)",
                     attempts, checked, skipped, missing, extra);
        }
    }
    void Submit() {
        ++buffers;
        actual.valid = 0;
        // Retain the requirements of a draw spanning this boundary. Its
        // original setters in the previous buffer cannot satisfy it here.
        if (!checking) expected.valid = 0;
    }
    void Begin(bool vertex, bool emulated, u64 hash) {
        checking = true;
        dynamic_input = vertex;
        shader = hash;
        if (!vertex) {
            expected.valid &= ~(1u << Input);
            actual.valid &= ~(1u << Input);
        }
        if (emulated) {
            constexpr u32 invalidate = (1u << Topology) | (1u << Restart);
            expected.valid &= ~invalidate;
            actual.valid &= ~invalidate;
        }
    }
    void Draw() {
        if (!checking) return;
        if (pending == Role::None) {
            if (++extra <= 16) {
                LOG_ERROR(Render_Vulkan, "Lean-state worker unexpected draw buffer={} extra={}", buffers, extra);
            }
        }
        pending = Role::None;
        ++checked;
        inputs += dynamic_input;
        const u32 required = (1u << Viewports) | (1u << Scissors) |
                             (dynamic_input ? (1u << Input) : 0u);
        const u32 diff = expected.Difference(actual) |
                         (required & ~(actual.valid & expected.valid));
        if (diff && ++mismatches <= 16) {
            LOG_ERROR(Render_Vulkan, "Lean-state worker mismatch draw={} buffer={} shader={:016x} "
                      "frame={} ordinal={} tick={} fs={:016x} role={} first={} "
                      "expected={:#x} set={:#x} diff={:#x}", checked, buffers, shader,
                      frame_id, frame_attempt, attempt_tick, fragment, static_cast<u32>(last_role),
                      FieldNames[std::countr_zero(diff)], expected.valid, actual.valid, diff);
        }
        if (checked == 1 || checked % 250000 == 0 || (diff && mismatches <= 16)) {
            LOG_INFO(Render_Vulkan, "Lean-state worker draws checked={} vertex={} mismatches={} "
                     "(must be 0)", checked, inputs, mismatches);
        }
    }
};

inline Worker& Get() {
    static thread_local Worker worker{};
    return worker;
}

// Resolve signatures from the project's actual PFN types, including the ABI.
// Never forward a reference call. Only the observed table has a driver.
template <Field F, auto Member, class P>
struct Hook;

template <Field F, auto Member, class... Args>
struct Hook<F, Member, void(VKAPI_PTR*)(VkCommandBuffer, Args...)> {
    static VKAPI_ATTR void VKAPI_CALL Reference(VkCommandBuffer, Args... args) {
        Get().expected.Capture<F>(args...);
    }
    static VKAPI_ATTR void VKAPI_CALL Observe(VkCommandBuffer cmd, Args... args) {
        Worker& w = Get();
        if constexpr (F == DrawCall) {
            w.Draw();
        } else if constexpr (F == Strides) {
            const auto [first, n, buffers, offsets, sizes, strides] = std::tuple{args...};
            w.actual.SetStrides(first, n, strides);
            w.expected.SetStrides(first, n, strides);
        } else {
            w.actual.Capture<F>(args...);
        }
        (w.driver->*Member)(cmd, args...);
    }
};

template <Field F, auto Member>
inline void Install(Worker& w) {
    using H = Hook<F, Member, std::remove_reference_t<decltype(w.observed.*Member)>>;
    if (w.observed.*Member) w.observed.*Member = H::Observe;
    if constexpr (F != DrawCall && F != Strides) w.inert.*Member = H::Reference;
}

inline vk::CommandBuffer Observe(vk::CommandBuffer cmd, const vk::DeviceDispatch& driver) {
    auto& w = Get();
    if (w.driver != &driver) {
        w.driver = &driver;
        w.observed = driver;
        Install<Bias, &vk::DeviceDispatch::vkCmdSetDepthBias>(w);
        Install<Bias, &vk::DeviceDispatch::vkCmdSetDepthBias2EXT>(w);
        Install<Blend, &vk::DeviceDispatch::vkCmdSetBlendConstants>(w);
        Install<Bounds, &vk::DeviceDispatch::vkCmdSetDepthBounds>(w);
        Install<Line, &vk::DeviceDispatch::vkCmdSetLineWidth>(w);
        Install<Cull, &vk::DeviceDispatch::vkCmdSetCullModeEXT>(w);
        Install<Compare, &vk::DeviceDispatch::vkCmdSetDepthCompareOpEXT>(w);
        Install<Face, &vk::DeviceDispatch::vkCmdSetFrontFaceEXT>(w);
        Install<BoundsOn, &vk::DeviceDispatch::vkCmdSetDepthBoundsTestEnableEXT>(w);
        Install<Test, &vk::DeviceDispatch::vkCmdSetDepthTestEnableEXT>(w);
        Install<Write, &vk::DeviceDispatch::vkCmdSetDepthWriteEnableEXT>(w);
        Install<Stencil, &vk::DeviceDispatch::vkCmdSetStencilTestEnableEXT>(w);
        Install<Topology, &vk::DeviceDispatch::vkCmdSetPrimitiveTopologyEXT>(w);
        Install<Restart, &vk::DeviceDispatch::vkCmdSetPrimitiveRestartEnableEXT>(w);
        Install<Discard, &vk::DeviceDispatch::vkCmdSetRasterizerDiscardEnableEXT>(w);
        Install<BiasOn, &vk::DeviceDispatch::vkCmdSetDepthBiasEnableEXT>(w);
        Install<Logic, &vk::DeviceDispatch::vkCmdSetLogicOpEXT>(w);
        Install<Color, &vk::DeviceDispatch::vkCmdSetColorWriteEnableEXT>(w);
        Install<RefFront, &vk::DeviceDispatch::vkCmdSetStencilReference>(w);
        Install<MaskFront, &vk::DeviceDispatch::vkCmdSetStencilWriteMask>(w);
        Install<CompareFront, &vk::DeviceDispatch::vkCmdSetStencilCompareMask>(w);
        Install<OpFront, &vk::DeviceDispatch::vkCmdSetStencilOpEXT>(w);
        Install<Viewports, &vk::DeviceDispatch::vkCmdSetViewport>(w);
        Install<Scissors, &vk::DeviceDispatch::vkCmdSetScissor>(w);
        Install<Input, &vk::DeviceDispatch::vkCmdSetVertexInputEXT>(w);
        Install<Strides, &vk::DeviceDispatch::vkCmdBindVertexBuffers2EXT>(w);
        Install<DrawCall, &vk::DeviceDispatch::vkCmdDraw>(w);
        Install<DrawCall, &vk::DeviceDispatch::vkCmdDrawIndexed>(w);
        Install<DrawCall, &vk::DeviceDispatch::vkCmdDrawIndirect>(w);
        Install<DrawCall, &vk::DeviceDispatch::vkCmdDrawIndexedIndirect>(w);
        Install<DrawCall, &vk::DeviceDispatch::vkCmdDrawIndirectCount>(w);
        Install<DrawCall, &vk::DeviceDispatch::vkCmdDrawIndexedIndirectCount>(w);
        Install<DrawCall, &vk::DeviceDispatch::vkCmdDrawIndirectByteCountEXT>(w);
        Install<DrawCall, &vk::DeviceDispatch::vkCmdDrawMeshTasksEXT>(w);
        Install<DrawCall, &vk::DeviceDispatch::vkCmdDrawMeshTasksIndirectEXT>(w);
    }
    return vk::CommandBuffer{*cmd, w.observed};
}

// Only these original dynamic setter commands may enter the inert dispatch
// table. Other threads and other kinds of command always keep their real target.
inline thread_local bool capturing = false;
template <class Scheduler, class Command>
inline void Record(Scheduler& scheduler, Command&& cmd) {
    if (VideoCommon::HeadchiR::LeanStateCheck() && capturing) [[unlikely]] {
        scheduler.Record([setter = std::forward<Command>(cmd)](vk::CommandBuffer) {
            setter(vk::CommandBuffer{VK_NULL_HANDLE, Get().inert});
        });
    } else {
        scheduler.Record(std::forward<Command>(cmd));
    }
}

// Clear sets viewport state before draw checks begin and consumes the dirty flag.
// Replay this shared setter on the reference table and still record it once on Vulkan.
template <class Scheduler, class Command>
inline void RecordViewport(Scheduler& scheduler, Command&& cmd, bool from_clear) {
    if (from_clear && VideoCommon::HeadchiR::LeanStateCheck()) [[unlikely]] {
        scheduler.Record([setter = std::forward<Command>(cmd)](vk::CommandBuffer cmdbuf) {
            setter(vk::CommandBuffer{VK_NULL_HANDLE, Get().inert});
            setter(cmdbuf);
        });
    } else {
        Record(scheduler, std::forward<Command>(cmd));
    }
}

} // namespace Vulkan::R3Audit
