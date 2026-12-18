// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "video_core/dma_pusher.h"
#include "video_core/headchi_front_trace.h"

namespace Tegra::F3Events {

inline constexpr size_t MaxWords = 64;
inline constexpr u64 Limit = 24;
inline constexpr size_t NoHeader = ~size_t{0};

struct Config {
    enum Kind { Off, Discover, Exact } kind{};
    // Exact: channel, GP address, run start, run words, E2C header word offset.
    // Discover: the first two fields are skips for the old 26- and 25-header families.
    std::array<u64, 5> fields{};
};

inline Config Parse(std::string_view value) {
    if (value == "discover") {
        return {Config::Discover};
    }
    const bool discover = value.starts_with("discover:");
    if (discover) {
        value.remove_prefix(sizeof("discover:") - 1);
    }
    Config config{discover ? Config::Discover : Config::Exact};
    const size_t count = discover ? 2 : config.fields.size();
    for (size_t i = 0; i < count; ++i) {
        const size_t colon = value.find(':');
        const auto field = value.substr(0, colon);
        if (field.empty() || (colon == value.npos) != (i + 1 == count)) {
            return {};
        }
        const auto result = std::from_chars(field.data(), field.data() + field.size(),
                                            config.fields[i], 16);
        if (result.ec != std::errc{} || result.ptr != field.data() + field.size()) {
            return {};
        }
        if (colon != value.npos) {
            value.remove_prefix(colon + 1);
        }
    }
    if (discover) {
        if (config.fields[0] > ~u64{0} - Limit || config.fields[1] > ~u64{0} - Limit) {
            return {};
        }
    } else {
        const u64 start = config.fields[2], length = config.fields[3], target = config.fields[4];
        if (config.fields[0] > 0x7fffffffu || length == 0 || length > MaxWords || target < start ||
            target - start >= length) {
            return {};
        }
    }
    return config;
}

inline const Config& Settings() {
    static const Config config = [] {
        const char* value = std::getenv("HEADCHI_F3_EVENTS");
        return value != nullptr ? Parse(value) : Config{};
    }();
    return config;
}

inline std::array<std::atomic<u64>, 3> seen{};

inline const Config* Select(s32 channel, u64 gp) {
    const auto& config = Settings();
    if (config.kind == Config::Discover && FrontRuns::Mode() == 2 &&
        (seen[0].load(std::memory_order_relaxed) < config.fields[0] + Limit ||
         seen[1].load(std::memory_order_relaxed) < config.fields[1] + Limit)) {
        return &config;
    }
    if (config.kind == Config::Exact && channel >= 0 && u64(channel) == config.fields[0] &&
        gp == config.fields[1] && seen[2].load(std::memory_order_relaxed) < Limit) {
        return &config;
    }
    return nullptr;
}

struct Hit {
    size_t run;
    size_t target;
    std::string key;
    mutable u32 records{};
    mutable std::optional<u64> snapshot_page;

    template <typename... Args>
    void Log(fmt::format_string<Args...> message, Args&&... args) const {
        if (records < 40) {
            ++records;
            LOG_INFO(HW_GPU, "F3 event {} {}", key,
                     fmt::format(message, std::forward<Args>(args)...));
        } else if (records == 40) {
            ++records;
            LOG_WARNING(HW_GPU, "F3 event {} truncated", key);
        }
    }
};

class Chunk;
inline thread_local Chunk* current_chunk{};
inline thread_local const Hit* current_dma{};

class DmaScope {
public:
    explicit DmaScope(const Hit* hit) : active{hit != nullptr} {
        if (active) {
            previous = current_dma;
            current_dma = hit;
        }
    }
    ~DmaScope() {
        if (active) {
            current_dma = previous;
        }
    }
    DmaScope(const DmaScope&) = delete;
    DmaScope& operator=(const DmaScope&) = delete;

private:
    bool active;
    const Hit* previous{};
};

// Observes the pusher's existing command buffer and decode boundary. Never reads guest memory.
class Chunk {
public:
    Chunk(const Config& config_, s32 channel_, u64 gp_, size_t base_,
          std::span<const CommandHeader> commands_)
        : config{config_}, channel{channel_}, gp{gp_}, base{base_}, commands{commands_},
          previous{current_chunk} {
        if (config.kind == Config::Exact && config.fields[2] >= base &&
            config.fields[2] - base < commands.size()) {
            Mark(static_cast<size_t>(config.fields[2] - base),
                 static_cast<size_t>(config.fields[3]), 2);
        }
        current_chunk = this;
    }
    ~Chunk() {
        current_chunk = previous;
    }
    Chunk(const Chunk&) = delete;
    Chunk& operator=(const Chunk&) = delete;

    void Discover(size_t headers, size_t words, size_t macros) {
        if (config.kind != Config::Discover) {
            return;
        }
        if (headers == 26 && words == 53 && macros == 18) {
            Mark(header, words, 0);
        } else if (headers == 25 && words == 48 && macros == 17) {
            Mark(header, words, 1);
        }
    }

    [[nodiscard]] const Hit* Find(size_t index) const {
        for (const auto& hit : hits) {
            if (hit.target == index) {
                return &hit;
            }
        }
        return nullptr;
    }

    template <typename... Args>
    void LogRun(size_t run, fmt::format_string<Args...> message, Args&&... args) const {
        ForRun(run, [&](const Hit& hit) { hit.Log(message, std::forward<Args>(args)...); });
    }

    template <typename Callback>
    void ForRun(size_t run, const Callback& callback) const {
        for (const auto& hit : hits) {
            if (hit.run == run) {
                callback(hit);
            }
        }
    }

    size_t header{NoHeader}; // index inside the current ProcessCommands span
    size_t check{NoHeader};  // run index for the pusher's pending ordinary comparison

private:
    void Mark(size_t run, size_t words, size_t family) {
        if (words > MaxWords || run >= commands.size() || words > commands.size() - run) {
            return;
        }
        const auto input = commands.subspan(run, words);
        // Validate all boundaries before making any observation eligible for logging.
        std::array<size_t, MaxWords> targets;
        size_t target_count = 0;
        for (size_t at = 0; at < input.size();) {
            const u32 raw = input[at].argument;
            const u32 mode = FrontRuns::HeaderMode(raw);
            if (mode != FrontRuns::ModeInline && mode != FrontRuns::ModeIncreasing &&
                mode != FrontRuns::ModeNonIncreasing && mode != FrontRuns::ModeIncreaseOnce) {
                return;
            }
            const size_t words_here = mode == FrontRuns::ModeInline ? 1 :
                                      1 + FrontRuns::HeaderCount(raw);
            if (words_here > input.size() - at) {
                return;
            }
            if (FrontRuns::HeaderMethod(raw) == 0xe2c && words_here >= 4 &&
                (family != 2 || base + run + at == config.fields[4]) && !Find(run + at)) {
                targets[target_count++] = at;
            }
            at += words_here;
        }
        if (target_count == 0) {
            return;
        }
        const u64 skip = family == 2 ? 0 : config.fields[family];
        for (const size_t at : std::span{targets}.first(target_count)) {
            if (seen[family].load(std::memory_order_relaxed) >= skip + Limit) {
                break;
            }
            const u64 ticket = seen[family].fetch_add(1, std::memory_order_relaxed);
            if (ticket < skip || ticket - skip >= Limit) {
                continue;
            }
            constexpr u64 InitialHash = 0xcbf29ce484222325ULL;
            u64 hash = InitialHash;
            std::string raw;
            for (const auto& word : input) {
                hash = FrontRuns::HashStep(hash, word.argument);
                fmt::format_to(std::back_inserter(raw), " {:08x}", word.argument);
            }
            auto key = fmt::format("mode={} family={} ticket={} input={:x}:{:x}:{:x}:{:x}:{:x}/"
                                   "{:016x}", FrontRuns::Mode(), family, ticket, channel, gp,
                                   base + run, words, base + run + at, hash);
            hits.push_back(Hit{run, run + at, std::move(key)});
            hits.back().Log("input words{}", raw);
        }
    }

    const Config& config;
    s32 channel;
    u64 gp;
    size_t base;
    std::span<const CommandHeader> commands;
    Chunk* previous;
    std::vector<Hit> hits;
};

} // namespace Tegra::F3Events
