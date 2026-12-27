// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <memory>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "video_core/capture.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/textures/decoders.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_surface.h"

namespace {

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    HeadlessWindow() {
        window_info.type = Core::Frontend::WindowSystemType::Headless;
        UpdateCurrentFramebufferLayout(64, 64);
    }

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }

    bool IsShown() const override {
        return true;
    }
};

VKAPI_ATTR VkResult VKAPI_CALL FailReset(VkDevice, u32, const VkFence*) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

VKAPI_ATTR VkResult VKAPI_CALL FailSubmit(VkQueue, u32, const VkSubmitInfo*, VkFence) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

struct CopySubmission {
    static inline PFN_vkQueueSubmit submit;
    static inline std::thread::id thread;
    static inline VkSemaphore waited;
    static inline VkFence signalled;

    static VKAPI_ATTR VkResult VKAPI_CALL Observe(VkQueue queue, u32 count,
                                                  const VkSubmitInfo* infos, VkFence fence) {
        if (count == 1 && infos->waitSemaphoreCount == 2) {
            thread = std::this_thread::get_id();
            waited = infos->pWaitSemaphores[1];
            signalled = fence;
        }
        return submit(queue, count, infos, fence);
    }
};

} // Anonymous namespace

TEST_CASE("Externally submitted frames retire on the presentation fence",
          "[video_core][present_submitted]") {
    using namespace Vulkan;
    HeadlessWindow window;
    auto library = OpenLibrary();
    if (!library) {
        SKIP("No Vulkan library");
    }
    vk::InstanceDispatch dispatch;
    vk::Instance instance;
    vk::SurfaceKHR surface;
    std::optional<Device> device;
    try {
        instance = CreateInstance(*library, dispatch, VK_API_VERSION_1_1);
        surface = CreateSurface(instance, window.GetWindowInfo());
        for (const auto physical : instance.EnumeratePhysicalDevices()) {
            try {
                device.emplace(*instance, vk::PhysicalDevice(physical, dispatch), *surface,
                               dispatch);
                break;
            } catch (const vk::Exception&) {
                continue;
            }
        }
    } catch (const vk::Exception&) {
        SKIP("No headless Vulkan surface");
    }
    if (!device) {
        SKIP("No Vulkan presentation device");
    }

    const bool async = Settings::values.async_presentation.GetValue();
    const bool generate = Settings::values.frame_gen.GetValue();
    SCOPE_EXIT {
        Settings::values.async_presentation.SetValue(async);
        Settings::values.frame_gen.SetValue(generate);
    };
    Settings::values.async_presentation.SetValue(false);
    Settings::values.frame_gen.SetValue(false);
    MemoryAllocator allocator{*device};
    StateTracker tracker;
    Scheduler scheduler{*device, tracker};
    Swapchain swapchain{*surface, *device, scheduler, 64, 64};
    PresentManager presenter{instance, window, *device, allocator, scheduler, swapchain, surface};
    const size_t capacity = presenter.FreeFrames();
    auto& dld = const_cast<vk::DeviceDispatch&>(device->GetDispatchLoader());
    REQUIRE(capacity > 0);
    REQUIRE_FALSE(presenter.UsesPresentThread());

    SECTION("A failed blocking fence wait never resets or takes the frame") {
        const auto wait = dld.vkWaitForFences;
        SCOPE_EXIT {
            dld.vkWaitForFences = wait;
        };
        dld.vkWaitForFences = [](VkDevice, u32, const VkFence*, VkBool32, u64) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        };
        REQUIRE_THROWS_AS(presenter.GetRenderFrame(), vk::Exception);
        CHECK(presenter.FreeFrames() == capacity);
    }

    SECTION("Blocking acquisition retains every frame when resetting its fence fails") {
        {
            const auto reset = dld.vkResetFences;
            SCOPE_EXIT {
                dld.vkResetFences = reset;
            };
            dld.vkResetFences = FailReset;
            for (size_t i = 0; i < capacity; ++i) {
                REQUIRE_THROWS_AS(presenter.GetRenderFrame(), vk::Exception);
            }
        }
        REQUIRE(presenter.FreeFrames() == capacity);
        auto* frame = presenter.GetRenderFrame();
        REQUIRE(frame->present_done.GetStatus() == VK_NOT_READY);
        presenter.ReturnFrame(frame);
        presenter.DrainForResize();
        REQUIRE(presenter.FreeFrames() == capacity);
    }

#ifdef __linux__
    SECTION("A failed present thread start leaves ordinary presentation inline and can retry") {
        if (getuid() == 0) {
            SKIP("RLIMIT_NPROC does not apply to root");
        }
        {
            rlimit previous{};
            REQUIRE(getrlimit(RLIMIT_NPROC, &previous) == 0);
            const rlimit blocked{0, previous.rlim_max};
            REQUIRE(setrlimit(RLIMIT_NPROC, &blocked) == 0);
            SCOPE_EXIT {
                setrlimit(RLIMIT_NPROC, &previous);
            };
            REQUIRE_THROWS_AS(presenter.EnablePresentThread(), std::system_error);
        }
        CHECK_FALSE(presenter.UsesPresentThread());
        const auto format = presenter.FrameFormat();
        const auto pass = CreateWrappedRenderPass(*device, format, VK_IMAGE_LAYOUT_UNDEFINED);
        auto* frame = presenter.GetRenderFrame();
        presenter.RecreateFrame(frame, 64, 64, format, *pass, false);
        scheduler.Record([&](vk::CommandBuffer cmd) {
            BeginRenderPass(cmd, *pass, *frame->framebuffer, {64, 64});
            cmd.EndRenderPass();
        });
        scheduler.Finish(*frame->render_ready);
        presenter.Present(frame);
        scheduler.WaitWorker();
        REQUIRE(presenter.FreeFrames() == capacity);
        REQUIRE(frame->present_done.Wait(2'000'000'000) == VK_SUCCESS);
        presenter.EnablePresentThread();
        REQUIRE(presenter.UsesPresentThread());
        presenter.DrainForResize();
    }
#endif

    SECTION("An acquisition or submission failure cannot lose or prematurely reuse a frame") {
        {
            const auto reset = dld.vkResetFences;
            SCOPE_EXIT {
                dld.vkResetFences = reset;
            };
            dld.vkResetFences = FailReset;
            REQUIRE_THROWS_AS(presenter.TryGetRenderFrame(), vk::Exception);
        }
        REQUIRE(presenter.FreeFrames() == capacity);
        Frame* frame = presenter.TryGetRenderFrame();
        REQUIRE(frame != nullptr);
        REQUIRE(frame->present_done.GetStatus() == VK_NOT_READY);
        {
            const auto submit = dld.vkQueueSubmit;
            SCOPE_EXIT {
                dld.vkQueueSubmit = submit;
            };
            dld.vkQueueSubmit = FailSubmit;
            REQUIRE_THROWS_AS(presenter.ReturnFrame(frame), vk::Exception);
        }
        REQUIRE(presenter.FreeFrames() == capacity - 1);
        presenter.ReturnFrame(frame);
        REQUIRE(frame->present_done.Wait(2'000'000'000) == VK_SUCCESS);
        REQUIRE(presenter.FreeFrames() == capacity);
    }

    SECTION("A pending fence does not hide a later ready frame") {
        std::vector<Frame*> held;
        for (size_t i = 0; i < capacity; ++i) {
            auto* frame = presenter.TryGetRenderFrame();
            REQUIRE(frame != nullptr);
            held.push_back(frame);
        }
        REQUIRE(presenter.TryGetRenderFrame() == nullptr);
        for (auto* frame : held) {
            frame->present_spacing = std::chrono::seconds{1};
            frame->game_frame_presents = 3;
            presenter.ReturnFrame(frame);
        }
        presenter.DrainForResize();
        held.front()->present_done.Reset();
        for (size_t i = 1; i < capacity; ++i) {
            Frame* frame = presenter.TryGetRenderFrame();
            REQUIRE(frame == held[i]);
            CHECK(frame->present_spacing.count() == 0);
            CHECK(frame->game_frame_presents == 1);
            CHECK(frame->present_done.GetStatus() == VK_NOT_READY);
        }
        CHECK(presenter.TryGetRenderFrame() == nullptr);
        CHECK(presenter.FreeFrames() == 1);
    }

#ifdef LICHII_ENABLE_VTX_HLE
    SECTION("Applet capture reads the most recent submitted picture without another present") {
        using namespace VideoCore::Capture;
        REQUIRE(presenter.CaptureSubmittedFrame().empty());
        const auto format = presenter.FrameFormat();
        const auto pass = CreateWrappedRenderPass(*device, format, VK_IMAGE_LAYOUT_UNDEFINED);
        for (const bool threaded : {false, true}) {
            if (threaded) {
                presenter.EnablePresentThread();
            }
            auto* frame = presenter.GetRenderFrame();
            presenter.RecreateFrame(frame, 64, 64, format, format, *pass, false, &allocator);
            frame->submitted_picture = {{0, 16}, {64, 32}};
            scheduler.Record([&](vk::CommandBuffer cmd) {
                BeginRenderPass(cmd, *pass, *frame->framebuffer, {64, 64});
                VkClearAttachment color{.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
                color.clearValue.color = {{threaded ? 0.f : 1.f, threaded ? 1.f : 0.f, 0.f, 1.f}};
                cmd.ClearAttachments(color, VkClearRect{{{0, 16}, {64, 16}}, 0, 1});
                color.clearValue.color = {{0.f, 0.f, 1.f, 1.f}};
                cmd.ClearAttachments(color, VkClearRect{{{0, 32}, {64, 16}}, 0, 1});
                cmd.EndRenderPass();
            });
            scheduler.Finish(*frame->render_ready);
            presenter.PresentSubmitted(frame);
            const auto capture = presenter.CaptureSubmittedFrame();
            REQUIRE(capture.size() == TiledSize);
            REQUIRE(presenter.FreeFrames() == capacity);
            std::vector<u8> pixels(LinearWidth * LinearHeight * BytesPerPixel);
            Tegra::Texture::UnswizzleTexture(pixels, capture, BytesPerPixel, LinearWidth,
                                             LinearHeight, LinearDepth, BlockHeight, BlockDepth);
            CHECK(pixels[0] == (threaded ? 0 : 255));
            CHECK(pixels[1] == (threaded ? 255 : 0));
            CHECK(pixels[2] == 0);
            CHECK(pixels[3] == 255);
            CHECK(pixels[pixels.size() - 2] == 255);
            CHECK(pixels.back() == 255);
            auto* unused = presenter.GetRenderFrame();
            presenter.ReturnFrame(unused);
            if (capacity > 1) {
                CHECK(presenter.CaptureSubmittedFrame() == capture);
            }
        }
    }
#endif

    SECTION("Both inline and threaded handoffs consume the producer's semaphore") {
        const auto format = presenter.FrameFormat();
        const auto pass = CreateWrappedRenderPass(*device, format, VK_IMAGE_LAYOUT_UNDEFINED);
        for (const bool threaded : {false, true}) {
            if (threaded) {
                presenter.EnablePresentThread();
                presenter.EnablePresentThread();
            }
            REQUIRE(presenter.UsesPresentThread() == threaded);
            auto* frame = presenter.TryGetRenderFrame();
            REQUIRE(frame != nullptr);
            presenter.RecreateFrame(frame, 64, 64, format, format, *pass, false,
                                    threaded ? &allocator : nullptr);
            scheduler.Record([&](vk::CommandBuffer cmd) {
                BeginRenderPass(cmd, *pass, *frame->framebuffer, {64, 64});
                cmd.EndRenderPass();
            });
            scheduler.Finish(*frame->render_ready);
            CopySubmission::submit = dld.vkQueueSubmit;
            CopySubmission::thread = {};
            SCOPE_EXIT {
                dld.vkQueueSubmit = CopySubmission::submit;
            };
            dld.vkQueueSubmit = CopySubmission::Observe;
            presenter.PresentSubmitted(frame);
            presenter.DrainForResize();
            CHECK(CopySubmission::thread != std::thread::id{});
            CHECK((CopySubmission::thread != std::this_thread::get_id()) == threaded);
            CHECK(CopySubmission::waited == *frame->render_ready);
            CHECK(CopySubmission::signalled == *frame->present_done);
            CHECK(frame->present_done.GetStatus() == VK_SUCCESS);
            CHECK(presenter.FreeFrames() == capacity);
        }
    }
}
