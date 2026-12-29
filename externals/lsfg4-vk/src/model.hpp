// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <ff4/session.hpp>
#include <picosha2.h>
#include <array>
#include <span>
#include <stdexcept>

namespace fg4 {
// PE32+ resources are read as data only. Keep the exact verified ranges so that
// the translator never performs a second lookup in the input file.
class Model {
    using Bytes = std::span<const uint8_t>;
    std::array<Bytes, 32> programs{};

    static void require(bool valid) {
        if (!valid)
            throw std::runtime_error("Invalid LSFG 4.0 model resources");
    }

    struct Reader {
        Bytes data;
        uint32_t u32(size_t pos) const {
            require(pos <= data.size() && data.size() - pos >= 4);
            return data[pos] | uint32_t(data[pos + 1]) << 8 | uint32_t(data[pos + 2]) << 16 |
                   uint32_t(data[pos + 3]) << 24;
        }
        unsigned u16(size_t pos) const {
            require(pos <= data.size() && data.size() - pos >= 2);
            return data[pos] | unsigned(data[pos + 1]) << 8;
        }

        // The directory offsets are relative to the start of the resource table.
        size_t find(size_t dir, unsigned id, bool sub) const {
            require(dir <= data.size() && data.size() - dir >= 16);
            const unsigned count = u16(dir + 12) + u16(dir + 14);
            require(count <= 4096 && 8 * count <= data.size() - dir - 16);
            for (unsigned i = 0; i < count; ++i) {
                const size_t entry = dir + 16 + i * 8;
                if (u32(entry) != id)
                    continue;
                const uint32_t value = u32(entry + 4);
                require((value >> 31) == unsigned(sub));
                return value & 0x7fffffffu;
            }
            throw std::runtime_error("Missing LSFG 4.0 model resource");
        }

        Reader resources(uint32_t rva, size_t pe) const {
            const unsigned sections = u16(pe + 6), header = u16(pe + 20);
            require(rva && sections <= 96 && header >= 136);
            const size_t size = u32(pe + 24 + 132);
            for (unsigned i = 0; i < sections; ++i) {
                const size_t pos = pe + 24 + header + 40 * i;
                const uint32_t va = u32(pos + 12), length = u32(pos + 16);
                if (rva < va || rva - va >= length)
                    continue;
                const size_t start = u32(pos + 20);
                require(start <= data.size() && length <= data.size() - start);
                require(size <= length - (rva - va));
                return {data.subspan(start + (rva - va), size)};
            }
            throw std::runtime_error("Missing PE resource section");
        }
    };

  public:
    explicit Model(Bytes bytes) {
        require(bytes.size() <= ff4::maxFileBytes);
        Reader file{bytes};
        const size_t pe = file.u32(60);
        require(pe < bytes.size() && file.u16(0) == 0x5a4d && file.u32(pe) == 0x4550 &&
                file.u16(pe + 24) == 0x20b);
        const uint32_t rva = file.u32(pe + 24 + 128);
        const Reader res = file.resources(rva, pe);
        const size_t table = res.find(0, 10, true); // RT_RCDATA
        picosha2::hash256_one_by_one hash;
        for (unsigned i = 0; i < programs.size(); ++i) {
            const size_t entry = res.find(res.find(table, 401 + i, true), 1033, false);
            const uint32_t ptr = res.u32(entry), len = res.u32(entry + 4);
            require(ptr >= rva && len >= 32 && len <= 1024 * 1024);
            const size_t offset = ptr - rva;
            require(offset <= res.data.size() && len <= res.data.size() - offset);
            require(res.u32(offset) == 0x43425844 && res.u32(offset + 24) == len);
            programs[i] = res.data.subspan(offset, len);
            // Same framing as XStreamingDesktop: uint32 LE byte length, then payload.
            hash.process(res.data.data() + entry + 4, res.data.data() + entry + 8);
            hash.process(programs[i].begin(), programs[i].end());
        }
        hash.finish();
        if (picosha2::get_hash_hex_string(hash) !=
            "3514a3db9af6e18275760fe150423f190913782445cc13e6cbba9498de359805")
            throw std::runtime_error("Unsupported LSFG 4.0 model payload");
    }

    Bytes shader(unsigned id) const { return programs.at(id - 401); }
};
} // namespace fg4
