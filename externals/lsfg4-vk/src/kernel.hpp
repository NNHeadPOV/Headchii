// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include <array>
#include <stdexcept>
#include <string>
#include <vector>
#include "model.hpp"
#include <dxbc_module.h>
namespace fg4 {
struct Shader {
    std::vector<uint32_t> spirv;
    std::vector<uint32_t> bindings;
    uint32_t x = 0, y = 0, z = 0;
    void compile(const uint8_t* data, size_t length, bool compat11, bool mixed) {
        dxvk::DxbcReader reader(reinterpret_cast<const char*>(data), length);
        dxvk::DxbcModule shader(reader);
        dxvk::DxbcModuleInfo info{};
        info.spirvMinor = compat11 ? 4 : 5;
        info.mixedWeightDots = mixed;
        auto result = shader.compile(info, "CS");
        if (shader.icbInfo().size || result.dwords() < 5 ||
            result.data()[1] != (compat11 ? 0x10400u : 0x10500u))
            throw std::runtime_error("Unexpected DXBC conversion");
        spirv.assign(result.data(), result.data() + result.dwords());
        for (size_t i = 5; i < spirv.size();) {
            auto op = spirv[i] & 65535u, n = spirv[i] >> 16;
            if (!n || n > spirv.size() - i)
                throw std::runtime_error("Invalid SPIR-V");
            if (op == 71 && n == 4 && spirv[i + 2] == 33) {
                auto& b = spirv[i + 3];
                // Compact the DXVK compute stage's constant, sampler, SRV and UAV ranges.
                if (b == 800)
                    b = 0;
                else if (b >= 816 && b <= 817)
                    b = b - 816 + 1;
                else if (b >= 832 && b < 845)
                    b = b - 832 + 3;
                else if (b >= 1088 && b < 1096)
                    b = b - 1088 + 16;
                else
                    throw std::runtime_error("Unsupported binding " + std::to_string(b));
                bindings.push_back(b);
            }
            if (op == 16 && n == 6 && spirv[i + 2] == 17) {
                x = spirv[i + 3];
                y = spirv[i + 4];
                z = spirv[i + 5];
            }
            i += n;
        }
        if (!x || !y || !z || bindings.empty())
            throw std::runtime_error("Missing compute metadata");
    }
};
struct Module {
    Model model;
    explicit Module(const std::vector<uint8_t>& file) : model(file) {}
    Shader get(int resource, bool compat11, bool mixed = false) const {
        const auto data = model.shader(resource);
        Shader shader;
        shader.compile(data.data(), data.size(), compat11,
                       mixed &&
                           ((resource >= 406 && resource <= 409) || (resource >= 412 && resource <= 414) ||
                            (resource >= 423 && resource <= 425)));
        return shader;
    }
};
} // namespace fg4