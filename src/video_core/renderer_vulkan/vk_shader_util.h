// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <string>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;

vk::ShaderModule BuildShader(const Device& device, std::span<const u32> code);

/// HEADCHI_ROUTE_DIRECT's part of the stamps of prepared pipelines, as a number (0 when off) and as
/// text (empty when off).
[[nodiscard]] u32 RouteDirectStamp();
[[nodiscard]] std::string RouteDirectStampText();

/// Logs what HEADCHI_ROUTE_DIRECT has changed so far, if anything was added since the last call.
void ReportRouteDirect();

/// The same three for HEADCHI_FLOAT_ATOMICS (Device::RewritesFloatAtomics).
[[nodiscard]] u32 FloatAtomicsStamp(const Device& device);
[[nodiscard]] std::string FloatAtomicsStampText(const Device& device);
void ReportFloatAtomics();

/// EDEN_NX2_SPIRV_SELFCHECK=1 (off by default, read at the first emitted shader): every emitted
/// shader is scanned with FindSpirvIdProblem before it goes to the driver, and one with a problem
/// is logged and its pipeline dropped (its draws are skipped) instead of reaching the driver.
bool SpirvSelfCheck();

/// A cheap scan of the ids of emitted SPIR-V: an instruction that uses its own result, a value
/// used before its definition (OpPhi aside, whose values may come from a back edge, but those
/// must still be defined somewhere), an id past the bound, or a result defined twice. Only the
/// instructions whose operands are known to be ids are checked, so valid code is never flagged;
/// it is no spirv-val. Empty when nothing was found, else what it found.
[[nodiscard]] std::string FindSpirvIdProblem(std::span<const u32> code);

} // namespace Vulkan
