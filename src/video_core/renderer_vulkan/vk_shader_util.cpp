// SPDX-License-Identifier: GPL-2.0-or-later

// For spv::HasResultAndType and spv::OpToString (FindSpirvIdProblem). Defined before anything
// can include the SPIR-V header without them.
#ifndef SPV_ENABLE_UTILITY_CODE
#define SPV_ENABLE_UTILITY_CODE
#endif
#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/renderer_vulkan/spirv_direct_routes.h"
#include "video_core/renderer_vulkan/spirv_float_atomics.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/vulkan_common/shader_fallback.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

namespace {
/// HEADCHI_ROUTE_DIRECT (1 by default, read at the first shader and fixed from then on): 1 loads
/// from the buffer a pointer belongs to behind one compare, with the search's exact result; 2 the
/// same up to the end of that buffer's binding (DirectRoutes::Limit::Binding).
int RouteDirectSwitch() {
    static const int value = [] {
        const char* const text = std::getenv("HEADCHI_ROUTE_DIRECT");
        const int read = text != nullptr && (text[0] == '1' || text[0] == '2') && text[1] == '\0'
                             ? text[0] - '0'
                             : 0;
        if (read != 0) {
            LOG_INFO(Render_Vulkan,
                     "HEADCHI_ROUTE_DIRECT={}: loads whose pointer names a bound buffer skip the "
                     "buffer search ({})",
                     read,
                     read == 1 ? "up to the next buffer's base: the search's own result"
                               : "up to the end of the binding");
        }
        return read;
    }();
    return value;
}

struct RouteDirectTotals {
    std::atomic<u32> modules{};   ///< Handed to the driver
    std::atomic<u32> searching{}; ///< Of those, with a search
    std::atomic<u32> changed{};
    std::atomic<u32> refused{}; ///< Changed but dropped by the id check: the original was used
    std::atomic<u32> loads{};
    std::atomic<u32> direct{};
    std::atomic<u32> no_pointer{};
    std::atomic<u32> no_buffer{};
    std::atomic<u32> loop_header{};
    std::atomic<u64> nanoseconds{};
    std::atomic<u64> reported{}; ///< `searching` and the refusals at the last report
};
RouteDirectTotals route_direct;

/// The changed program, or nothing when the original is to be used.
std::vector<u32> RouteDirect(std::span<const u32> code) {
    const auto begin = std::chrono::steady_clock::now();
    DirectRoutes::Stats stats;
    std::vector<u32> changed = DirectRoutes::Rewrite(
        code,
        RouteDirectSwitch() == 2 ? DirectRoutes::Limit::Binding : DirectRoutes::Limit::Exact,
        stats);
    if (!changed.empty()) {
        if (const std::string problem = FindSpirvIdProblem(changed); !problem.empty()) {
            route_direct.refused.fetch_add(1, std::memory_order_relaxed);
            LOG_ERROR(Render_Vulkan,
                      "HEADCHI_ROUTE_DIRECT: a changed shader is wrong, the original is used: {}",
                      problem);
            changed.clear();
            stats.direct = 0;
        }
    }
    const auto add = [](auto& total, auto value) {
        total.fetch_add(value, std::memory_order_relaxed);
    };
    add(route_direct.modules, 1U);
    add(route_direct.searching, stats.searches != 0 ? 1U : 0U);
    add(route_direct.changed, changed.empty() ? 0U : 1U);
    add(route_direct.loads, stats.calls);
    add(route_direct.direct, stats.direct);
    add(route_direct.no_pointer, stats.no_pointer);
    add(route_direct.no_buffer, stats.no_buffer);
    add(route_direct.loop_header, stats.loop_header);
    add(route_direct.nanoseconds,
        static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - begin)
                             .count()));
    return changed;
}
} // Anonymous namespace

u32 RouteDirectStamp() {
    return DirectRoutes::Stamp(static_cast<u32>(RouteDirectSwitch()));
}

std::string RouteDirectStampText() {
    return DirectRoutes::StampText(RouteDirectStamp());
}

void ReportRouteDirect() {
    if (RouteDirectSwitch() == 0) {
        return;
    }
    const auto get = [](const auto& total) { return total.load(std::memory_order_relaxed); };
    const u32 searching = get(route_direct.searching);
    const vk::ShaderFallback::Counts refused = vk::ShaderFallback::GetCounts();
    const u64 news = searching + refused.modules + refused.pipelines;
    if (route_direct.reported.exchange(news, std::memory_order_relaxed) == news) {
        return;
    }
    LOG_INFO(Render_Vulkan,
             "HEADCHI_ROUTE_DIRECT={} so far: {} shader modules built, {} with a buffer search, {} "
             "changed ({} dropped by the id check); of their {} searched loads {} go direct; left "
             "alone: {} with no pointer to follow, {} whose buffer is not bound, {} in a loop's "
             "first block; {:.1f} ms spent changing; the driver refused {} changed modules and {} "
             "pipelines with one ({} of these failed with the original too); original words held "
             "{:.2f} MiB, at most {:.2f}",
             RouteDirectSwitch(), get(route_direct.modules), searching, get(route_direct.changed),
             get(route_direct.refused), get(route_direct.loads), get(route_direct.direct),
             get(route_direct.no_pointer), get(route_direct.no_buffer),
             get(route_direct.loop_header),
             static_cast<double>(get(route_direct.nanoseconds)) / 1e6, refused.modules,
             refused.pipelines, refused.failed,
             static_cast<double>(refused.held_bytes) / (1024.0 * 1024.0),
             static_cast<double>(refused.most_bytes) / (1024.0 * 1024.0));
}

namespace {
struct FloatAtomicsTotals {
    std::atomic<u32> modules{}; ///< Looked at
    std::atomic<u32> looping{}; ///< Of those, with a float add loop
    std::atomic<u32> changed{};
    std::atomic<u32> refused{}; ///< Changed but dropped by the id check
    std::atomic<u32> calls{};
    std::atomic<u32> replaced{};
    std::atomic<u32> other{}; ///< Compare-exchanges that are no such loop
    std::atomic<u64> nanoseconds{};
    std::atomic<u64> reported{}; ///< What the last report had
};
FloatAtomicsTotals float_atomics;

/// HEADCHI_FLOAT_ATOMICS: the changed program, or nothing when `code` is to be used.
std::vector<u32> FloatAtomicsRewrite(std::span<const u32> code) {
    const auto begin = std::chrono::steady_clock::now();
    FloatAtomics::Stats stats;
    std::vector<u32> changed = FloatAtomics::Rewrite(code, stats);
    if (!changed.empty()) {
        if (const std::string problem = FindSpirvIdProblem(changed); !problem.empty()) {
            float_atomics.refused.fetch_add(1, std::memory_order_relaxed);
            LOG_ERROR(Render_Vulkan,
                      "HEADCHI_FLOAT_ATOMICS: a changed shader is wrong, its loops are kept: {}",
                      problem);
            changed.clear();
            stats.replaced = 0;
        }
    }
    const auto add = [](auto& total, auto value) {
        return total.fetch_add(value, std::memory_order_relaxed);
    };
    add(float_atomics.modules, 1U);
    add(float_atomics.looping, stats.loops != 0 ? 1U : 0U);
    add(float_atomics.calls, stats.calls);
    add(float_atomics.replaced, stats.replaced);
    add(float_atomics.other, stats.other);
    // The word count tells the programs apart; the first ones are enough.
    if (!changed.empty() && add(float_atomics.changed, 1U) < 64) {
        LOG_INFO(Render_Vulkan,
                 "HEADCHI_FLOAT_ATOMICS: {} of {} float adds of a program of {} words run in "
                 "hardware now",
                 stats.replaced, stats.calls, code.size());
    }
    add(float_atomics.nanoseconds,
        static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - begin)
                             .count()));
    return changed;
}
} // Anonymous namespace

u32 FloatAtomicsStamp(const Device& device) {
    return FloatAtomics::Stamp(device.RewritesFloatAtomics());
}

std::string FloatAtomicsStampText(const Device& device) {
    return FloatAtomics::StampText(FloatAtomicsStamp(device));
}

void ReportFloatAtomics() {
    const auto get = [](const auto& total) { return total.load(std::memory_order_relaxed); };
    if (get(float_atomics.modules) == 0) {
        return;
    }
    const vk::ShaderFallback::Counts refused = vk::ShaderFallback::GetCounts();
    // One more than the count, so that a first report without any loop is written too.
    const u64 news = u64{get(float_atomics.looping)} + refused.modules + refused.pipelines + 1;
    if (float_atomics.reported.exchange(news, std::memory_order_relaxed) == news) {
        return;
    }
    LOG_INFO(Render_Vulkan,
             "HEADCHI_FLOAT_ATOMICS so far: {} shader modules looked at, {} with a float add "
             "loop, {} changed ({} dropped by the id check); {} of their {} adds run in hardware; "
             "{} other compare-exchanges left alone; {:.1f} ms spent; the driver refused {} "
             "changed modules and {} pipelines (HEADCHI_ROUTE_DIRECT's included)",
             get(float_atomics.modules), get(float_atomics.looping), get(float_atomics.changed),
             get(float_atomics.refused), get(float_atomics.replaced), get(float_atomics.calls),
             get(float_atomics.other), static_cast<double>(get(float_atomics.nanoseconds)) / 1e6,
             refused.modules, refused.pipelines);
}

vk::ShaderModule BuildShader(const Device& device, std::span<const u32> code) {
    if (RouteDirectSwitch() != 0 || device.RewritesFloatAtomics()) [[unlikely]] {
        std::vector<u32> changed;
        if (RouteDirectSwitch() != 0) {
            changed = RouteDirect(code);
        }
        if (device.RewritesFloatAtomics()) {
            std::vector<u32> atomics =
                FloatAtomicsRewrite(changed.empty() ? code : std::span<const u32>{changed});
            if (!atomics.empty()) {
                changed = std::move(atomics);
            }
        }
        if (!changed.empty()) {
            return vk::ShaderFallback::CreateModule(device.GetLogical(), changed, code);
        }
    }
    return device.GetLogical().CreateShaderModule({
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .codeSize = static_cast<u32>(code.size_bytes()),
        .pCode = code.data(),
    });
}

bool SpirvSelfCheck() {
    // Read at the first emitted shader, not at static init: nx2_switches.txt is applied by then.
    static const bool on = [] {
        const char* const value = std::getenv("EDEN_NX2_SPIRV_SELFCHECK");
        const bool enabled = value != nullptr && value[0] == '1';
        if (enabled) {
            LOG_INFO(Render_Vulkan, "EDEN_NX2_SPIRV_SELFCHECK=1: emitted shaders are checked for "
                                    "undefined and self-used ids before the driver gets them");
        }
        return enabled;
    }();
    return on;
}

namespace {
/// The words of an instruction that are value ids, for the opcodes the check knows: the range
/// [first, last), or {0, 0} for an opcode it does not check.
std::pair<size_t, size_t> ValueOperands(spv::Op op, size_t count) {
    const std::pair<size_t, size_t> all{3, count};
    switch (op) {
    case spv::OpLoad:
        return {3, (std::min<size_t>)(4, count)}; // The pointer; memory operands are literals
    case spv::OpStore:
        return {1, (std::min<size_t>)(3, count)}; // No result: the pointer and the object
    case spv::OpCompositeExtract:
        return {3, (std::min<size_t>)(4, count)}; // The composite; the indexes are literals
    case spv::OpCompositeInsert:
    case spv::OpVectorShuffle:
        return {3, (std::min<size_t>)(5, count)}; // Two ids, then literals
    case spv::OpBranchConditional:
    case spv::OpReturnValue:
        return {1, (std::min<size_t>)(2, count)}; // The condition or value; labels come later
    case spv::OpCompositeConstruct:
    case spv::OpAccessChain:
    case spv::OpInBoundsAccessChain:
    case spv::OpVectorExtractDynamic:
    case spv::OpVectorInsertDynamic:
        return all;
    default:
        break;
    }
    // Conversions up to OpGenericCastToPtr (OpGenericCastToPtrExplicit has a literal), and
    // OpBitcast, the arithmetic, the relational and logical operations (OpSelect included) and
    // the bit operations: every operand is an id.
    if ((op >= spv::OpConvertFToU && op <= spv::OpGenericCastToPtr) || op == spv::OpBitcast ||
        (op >= spv::OpSNegate && op <= spv::OpSMulExtended) ||
        (op >= spv::OpAny && op <= spv::OpFUnordGreaterThanEqual) ||
        (op >= spv::OpShiftRightLogical && op <= spv::OpBitCount)) {
        return all;
    }
    return {0, 0};
}
} // Anonymous namespace

std::string FindSpirvIdProblem(std::span<const u32> code) {
    if (code.size() < 5 || code[0] != spv::MagicNumber) {
        return "no SPIR-V header";
    }
    const u32 bound = code[3];
    std::vector<bool> defined(bound);
    std::vector<std::pair<u32, u32>> phi_values; // (value id, phi result), checked at the end
    for (size_t offset = 5; offset < code.size();) {
        const size_t count = code[offset] >> 16;
        const auto op = static_cast<spv::Op>(code[offset] & 0xffff);
        if (count == 0 || count > code.size() - offset) {
            return fmt::format("word {}: {} has length {}, past the end", offset,
                               spv::OpToString(op), count);
        }
        const std::span<const u32> words = code.subspan(offset, count);
        bool has_result{};
        bool has_type{};
        spv::HasResultAndType(op, &has_result, &has_type);
        const size_t result_word = has_type ? 2 : 1;
        u32 result{};
        if (has_result) {
            if (count <= result_word) {
                return fmt::format("word {}: {} has no result id", offset, spv::OpToString(op));
            }
            result = words[result_word];
            if (result == 0 || result >= bound) {
                return fmt::format("word {}: {} defines %{}, past the bound {}", offset,
                                   spv::OpToString(op), result, bound);
            }
            if (defined[result]) {
                return fmt::format("word {}: %{} = {} is defined a second time", offset, result,
                                   spv::OpToString(op));
            }
        }
        if (op == spv::OpPhi) {
            for (size_t index = 3; index < count; index += 2) {
                phi_values.emplace_back(words[index], result);
            }
        } else {
            const auto [first, last] = ValueOperands(op, count);
            if (first != 0 && has_type && (words[1] >= bound || !defined[words[1]])) {
                return fmt::format("word {}: %{} = {} has the undefined type %{}", offset, result,
                                   spv::OpToString(op), words[1]);
            }
            for (size_t index = first; index < last; ++index) {
                const u32 id = words[index];
                if (has_result && id == result) {
                    return fmt::format("word {}: %{} = {} uses itself", offset, result,
                                       spv::OpToString(op));
                }
                if (id >= bound || !defined[id]) {
                    return fmt::format("word {}: %{} = {} uses %{} before its definition", offset,
                                       result, spv::OpToString(op), id);
                }
            }
        }
        if (has_result) {
            defined[result] = true;
        }
        offset += count;
    }
    for (const auto& [id, phi] : phi_values) {
        if (id >= bound || !defined[id]) {
            return fmt::format("%{} = OpPhi uses %{}, which is never defined", phi, id);
        }
    }
    return {};
}

} // namespace Vulkan
