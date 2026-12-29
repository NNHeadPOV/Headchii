// SPDX-License-Identifier: GPL-3.0-only
#include <ff4/session.hpp>
#include "graph.hpp"
#include "pyramid_probe.hpp"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <limits>
#include <stdexcept>
namespace {
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("Invariant failed");
}
template <class F> void rejects(F f) {
    try {
        f();
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("Invalid argument accepted");
}
// Exercise the PE reader without distributing real model data. All 32 entries
// point to one fake DXBC header. Even a complete directory must fail the digest.
void checkContainer() {
    constexpr unsigned root = 512, size = 4096;
    std::vector<uint8_t> bytes(root + size);
    auto put = [&](size_t i, uint32_t v) {
        for (int j = 0; j < 4; ++j)
            bytes.at(i + j) = uint8_t(v >> (8 * j));
    };
    put(0, 0x5a4d);
    put(60, 64);
    put(64, 0x4550);
    put(70, 1);
    put(84, 136);
    put(88, 0x20b);
    put(216, 4096);
    put(220, size);
    put(236, 4096);
    put(240, size);
    put(244, root);
    put(root + 12, 1u << 16);
    put(root + 16, 10);
    put(root + 20, 0x80000020);
    put(root + 44, 32u << 16);
    for (unsigned i = 0; i < 32; ++i) {
        unsigned lang = 320 + 24 * i;
        put(root + 48 + 8 * i, 401 + i);
        put(root + 52 + 8 * i, 0x80000000 | lang);
        put(root + lang + 12, 1u << 16);
        put(root + lang + 16, 1033);
        put(root + lang + 20, 1200);
    }
    put(root + 1200, 4096 + 1280);
    put(root + 1204, 32);
    put(root + 1280, 0x43425844);
    put(root + 1280 + 24, 32);
    require(!ff4::accepts(bytes));
    for (unsigned offset : {60u, 216u, 220u, 244u, root + 44, root + 52, root + 1200, root + 1204}) {
        auto broken = bytes;
        std::fill_n(broken.begin() + offset, 4, 0xff);
        require(!ff4::accepts(broken));
    }
    bytes.pop_back();
    require(!ff4::accepts(bytes));
}

// Optional local check. Never write a copy of the supplied file to disk.
void checkLicensedFile(const char* path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const std::streamoff length = in.tellg();
    require(length > 0 && length < static_cast<std::streamoff>(ff4::maxFileBytes));
    std::vector<uint8_t> bytes(static_cast<size_t>(length));
    in.seekg(0);
    require(bool(in.read(reinterpret_cast<char*>(bytes.data()), length)));
    require(ff4::accepts(bytes));
    bytes.push_back(1);
    require(ff4::accepts(bytes));
    for (size_t i = 0; i + 16 < bytes.size(); ++i)
        if (bytes[i] == 'D' && bytes[i + 1] == 'X' && bytes[i + 2] == 'B' && bytes[i + 3] == 'C')
            bytes[i + 16] ^= 1;
    require(!ff4::accepts(bytes));
    std::puts("Accepted a repackaged file and rejected changed model bytes.");
}
} // namespace
int main(int argc, char** argv) {
    checkContainer();
    if (argc == 2)
        checkLicensedFile(argv[1]);
    VkPhysicalDeviceLimits caps{};
    caps.maxComputeWorkGroupSize[0] = caps.maxComputeWorkGroupSize[1] = 256;
    caps.maxComputeSharedMemorySize = 4096;
    caps.maxComputeWorkGroupInvocations = 512;
    require(fg4::fitsPyramid(caps, 16) && !fg4::fitsPyramid(caps, 32));
    caps.maxComputeWorkGroupInvocations = 1024;
    require(fg4::fitsPyramid(caps, 32));
    caps.maxComputeSharedMemorySize = 2048;
    require(!fg4::fitsPyramid(caps, 16));
    require(fg4::preferTiled(100, 70));
    require(!fg4::preferTiled(100, 85) && !fg4::preferTiled(50, 100));
    require(!fg4::preferTiled(100, 0) && !fg4::preferTiled(0, 10));
    require(!ff4::accepts({}));
    require(!ff4::accepts(std::vector<uint8_t>(6267904)));
    require(!ff4::supports({}));
    require(!ff4::supportsMixedPrecision({}));
    const ff4::Device defaults{};
    require(!defaults.mixedWeightDots && !defaults.edgeGuard &&
            defaults.pyramidMode == ff4::PyramidMode::automatic);
    rejects([] { ff4::Session s({}, {{1280, 720}}, {}, {}); });
    rejects([] { fg4::Plan p({128, 128}, .5f, true); });
    rejects([] { fg4::Plan p({4097, 2160}, 1.f, true); });
    rejects([] { fg4::Plan p({1280, 720}, std::numeric_limits<float>::quiet_NaN(), true); });
    int checked = 0;
    for (auto e : {fg4::Extent{1280, 720}, {1920, 1080}, {2560, 1440}, {1281, 721}, {3840, 2160}}) {
        for (float q : {.70f, .85f, 1.f}) {
            fg4::Plan p(e, q, true);
            rejects([&] { p.build(2); });
            const auto size = p.images.size();
            for (int bank : {0, 1, 0}) {
                p.build(bank);
                require(p.images.size() == size && p.prepareEnd > 0 && p.prepareEnd < p.synthBegin);
                require(p.synthBegin + 1 == p.steps.size());
                auto& synth = p.steps.back();
                require(synth.id == 404 && synth.in.size() == 13 && synth.out == fg4::Ids{fg4::Plan::output});
                require(synth.in[0] == p.originals[bank ^ 1] && synth.in[1] == p.originals[bank]);
                for (auto& pass : p.steps) {
                    require(pass.groups.w > 0 && pass.groups.h > 0 && pass.id >= 401 && pass.id <= 432);
                    for (int x : pass.in)
                        require(x == fg4::Plan::source || size_t(x) < size);
                    for (int x : pass.out)
                        require(x == fg4::Plan::output || size_t(x) < size);
                }
                ++checked;
            }
        }
    }
    std::printf("Checked %d schedules, invalid input handling and file selection.\n", checked);
}