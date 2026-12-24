// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <ostream>
#include <streambuf>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_pipeline_cache_data.h"

namespace {

using namespace Vulkan;

constexpr size_t Header = sizeof(VkPipelineCacheHeaderVersionOne);

/// Takes `room` bytes, then no more: a disk that fills up.
class FullDisk : public std::streambuf {
public:
    explicit FullDisk(size_t room_) : room{room_} {}
    std::string written;

protected:
    std::streamsize xsputn(const char* data, std::streamsize count) override {
        const size_t taken = (std::min)(static_cast<size_t>(count), room - written.size());
        written.append(data, taken);
        return static_cast<std::streamsize>(taken);
    }
    int_type overflow(int_type) override {
        return traits_type::eof();
    }

private:
    size_t room;
};

template <typename T>
struct NoMemory {
    using value_type = T;
    NoMemory() = default;
    template <typename U>
    NoMemory(const NoMemory<U>&) {}
    T* allocate(size_t) {
        throw std::bad_alloc{};
    }
    void deallocate(T*, size_t) {}
    bool operator==(const NoMemory&) const = default;
};

} // Anonymous namespace

TEST_CASE("A driver cache read keeps the driver's answer", "[video_core][pipeline_cache_data]") {
    std::vector<char> bytes;
    size_t size = 100;
    CHECK(ReadPipelineCacheData(
              [](size_t* count, void* data) {
                  std::memset(data, 7, *count);
                  return VK_SUCCESS;
              },
              size, bytes) == VK_SUCCESS);
    CHECK(size == 100);
    CHECK(bytes == std::vector<char>(100, 7));

    // A build overtook the read.
    CHECK(ReadPipelineCacheData(
              [](size_t* count, void*) {
                  *count = 60;
                  return VK_INCOMPLETE;
              },
              size, bytes) == VK_INCOMPLETE);
    CHECK(size == 60);

    size = 100;
    CHECK(ReadPipelineCacheData([](size_t*, void*) { return VK_ERROR_DEVICE_LOST; }, size, bytes) ==
          VK_ERROR_DEVICE_LOST);
    CHECK(size == 0);
}

TEST_CASE("No memory for a driver cache read is an answer, not an exception",
          "[video_core][pipeline_cache_data]") {
    std::vector<char, NoMemory<char>> bytes;
    size_t size = 100;
    bool read = false;
    CHECK(ReadPipelineCacheData(
              [&read](size_t*, void*) {
                  read = true;
                  return VK_SUCCESS;
              },
              size, bytes) == VK_ERROR_OUT_OF_HOST_MEMORY);
    CHECK_FALSE(read);
    CHECK(size == 0);
}

TEST_CASE("Only a real driver cache replaces the file", "[video_core][pipeline_cache_data]") {
    CHECK(UsablePipelineCacheData(VK_SUCCESS, Header));
    CHECK(UsablePipelineCacheData(VK_SUCCESS, 1 << 20));
    CHECK_FALSE(UsablePipelineCacheData(VK_SUCCESS, 0));
    CHECK_FALSE(UsablePipelineCacheData(VK_SUCCESS, Header - 1));
    CHECK(UsablePipelineCacheData(VK_INCOMPLETE, 1 << 20));
    CHECK_FALSE(UsablePipelineCacheData(VK_INCOMPLETE, Header));
    CHECK_FALSE(UsablePipelineCacheData(VK_ERROR_OUT_OF_HOST_MEMORY, 1 << 20));
}

TEST_CASE("A write cut short by a full disk throws", "[video_core][pipeline_cache_data]") {
    constexpr std::array<char, 8> magic{'y', 'u', 'z', 'u', 'v', 'k', 'c', 'h'};
    const std::vector<char> data(100, 'x');
    int pieces = 0;
    const auto progress = [&pieces] { ++pieces; };
    {
        FullDisk disk{1000};
        std::ostream out{&disk};
        WritePipelineCacheFile(out, magic, 5, data, 32, progress);
        CHECK(disk.written.size() == magic.size() + sizeof(u32) + data.size());
        CHECK(pieces == 4);
    }
    // In the last piece, the version and the magic.
    for (const size_t room : {size_t{111}, size_t{10}, size_t{3}}) {
        FullDisk disk{room};
        std::ostream out{&disk};
        CHECK_THROWS_AS(WritePipelineCacheFile(out, magic, 5, data, 32, progress),
                        std::ios_base::failure);
    }
}
