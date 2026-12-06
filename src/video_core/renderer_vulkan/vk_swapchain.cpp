// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <limits>
#include <vector>

#include "common/display_hdr.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/game_fps.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "common/thread.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_hitch_diagnostic.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/vulkan_common/vk_enum_string_helper.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "vulkan/vulkan_core.h"

namespace Vulkan {

namespace {

VkSurfaceFormatKHR ChooseSwapSurfaceFormat(vk::Span<VkSurfaceFormatKHR> formats,
                                         VkFormat requested_format,
                                         VkColorSpaceKHR requested_color_space) {
    if (requested_format == VK_FORMAT_R16G16B16A16_SFLOAT ||
        requested_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
        requested_color_space != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        // A swapchain may only use a pair the surface lists
        // (VUID-VkSwapchainCreateInfoKHR-imageFormat-01273).
        const bool listed = std::ranges::any_of(formats, [&](const VkSurfaceFormatKHR& format) {
            return format.format == requested_format &&
                   format.colorSpace == requested_color_space;
        });
        if (listed) {
            return {
                .format = requested_format,
                .colorSpace = requested_color_space,
            };
        }
        LOG_ERROR(Render_Vulkan, "The surface has no {} {} format, presenting SDR",
                  string_VkFormat(requested_format), string_VkColorSpaceKHR(requested_color_space));
    }
    if (formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED) {
        VkSurfaceFormatKHR format;
        format.format = VK_FORMAT_B8G8R8A8_UNORM;
        format.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        return format;
    }
    const auto& found = std::find_if(formats.begin(), formats.end(), [](const auto& format) {
        return format.format == VK_FORMAT_B8G8R8A8_UNORM &&
               format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    });
    if (found != formats.end()) {
        return *found;
    }
    const auto sdr = std::find_if(formats.begin(), formats.end(), [](const auto& format) {
        return format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    });
    return sdr != formats.end() ? *sdr : formats[0];
}

static VkPresentModeKHR ChooseSwapPresentMode(bool has_imm, bool has_mailbox,
                                              bool has_fifo_relaxed) {
    // Mailbox doesn't lock the application like FIFO (vsync)
    // FIFO present mode locks the framerate to the monitor's refresh rate
    Settings::VSyncMode setting = [has_imm, has_mailbox]() {
        // Choose Mailbox or Immediate if unlocked and those modes are supported
        const auto mode = Settings::values.vsync_mode.GetValue();
        // The explicit game-patch target owns frame pacing. FIFO would cap high targets at the
        // monitor's refresh rate even though the patched game uses a smaller simulation step.
        if (Settings::GetActiveGameFps(Settings::GetCurrentProgramID()) > 60) {
            return has_mailbox ? Settings::VSyncMode::Mailbox : Settings::VSyncMode::Immediate;
        }
        if (Settings::values.frame_gen.GetValue()) {
            return mode == Settings::VSyncMode::FifoRelaxed ? mode : Settings::VSyncMode::Fifo;
        }
        if (Settings::values.use_speed_limit.GetValue() &&
            Settings::values.current_speed_mode.GetValue() != Settings::SpeedMode::Turbo) {
            return mode;
        }
        switch (mode) {
        case Settings::VSyncMode::Fifo:
        case Settings::VSyncMode::FifoRelaxed:
            if (has_mailbox) {
                return Settings::VSyncMode::Mailbox;
            } else if (has_imm) {
                return Settings::VSyncMode::Immediate;
            }
            [[fallthrough]];
        default:
            return mode;
        }
    }();
    if (setting == Settings::VSyncMode::Immediate && !has_imm) {
        setting = Settings::VSyncMode::Mailbox;
    }
    if ((setting == Settings::VSyncMode::Mailbox && !has_mailbox) ||
        (setting == Settings::VSyncMode::FifoRelaxed && !has_fifo_relaxed)) {
        setting = Settings::VSyncMode::Fifo;
    }

    switch (setting) {
    case Settings::VSyncMode::Immediate:
        return VK_PRESENT_MODE_IMMEDIATE_KHR;
    case Settings::VSyncMode::Mailbox:
        return VK_PRESENT_MODE_MAILBOX_KHR;
    case Settings::VSyncMode::Fifo:
        return VK_PRESENT_MODE_FIFO_KHR;
    case Settings::VSyncMode::FifoRelaxed:
        return VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    default:
        return VK_PRESENT_MODE_FIFO_KHR;
    }
}

VkExtent2D ChooseSwapExtent(const VkSurfaceCapabilitiesKHR& capabilities, u32 width, u32 height) {
    constexpr auto undefined_size{(std::numeric_limits<u32>::max)()};
    if (capabilities.currentExtent.width != undefined_size) {
        return capabilities.currentExtent;
    }
    VkExtent2D extent;
    extent.width = (std::max)(capabilities.minImageExtent.width,
                            (std::min)(capabilities.maxImageExtent.width, width));
    extent.height = (std::max)(capabilities.minImageExtent.height,
                             (std::min)(capabilities.maxImageExtent.height, height));
    return extent;
}

VkCompositeAlphaFlagBitsKHR ChooseAlphaFlags(const VkSurfaceCapabilitiesKHR& capabilities) {
    if (capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    } else if (capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
        return VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    } else {
        LOG_ERROR(Render_Vulkan, "Unknown composite alpha flags value {:#x}",
                  capabilities.supportedCompositeAlpha);
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    }
}

} // Anonymous namespace

bool IsHdrSurfaceFormat(const VkSurfaceFormatKHR& format) {
    return (format.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
            format.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) ||
           (format.format == VK_FORMAT_R16G16B16A16_SFLOAT &&
            format.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT);
}

std::optional<VkSurfaceFormatKHR> ChooseHdrSurfaceFormat(
    std::span<const VkSurfaceFormatKHR> formats, Settings::HdrSwapchain preferred) {
    constexpr VkSurfaceFormatKHR hdr10{VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                       VK_COLOR_SPACE_HDR10_ST2084_EXT};
    constexpr VkSurfaceFormatKHR scrgb{VK_FORMAT_R16G16B16A16_SFLOAT,
                                       VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT};
    const auto listed = [&](const VkSurfaceFormatKHR& wanted) {
        return std::ranges::any_of(formats, [&](const VkSurfaceFormatKHR& format) {
            return format.format == wanted.format && format.colorSpace == wanted.colorSpace;
        });
    };
    const auto& first = preferred == Settings::HdrSwapchain::Scrgb ? scrgb : hdr10;
    const auto& second = preferred == Settings::HdrSwapchain::Scrgb ? hdr10 : scrgb;
    if (listed(first)) {
        return first;
    }
    if (listed(second)) {
        return second;
    }
    return std::nullopt;
}

Swapchain::Swapchain(
    VkSurfaceKHR_T* surface_,
    const Device& device_,
    Scheduler& scheduler_,
    u32 width_,
    u32 height_,
    VkSurfaceFormatKHR requested)
    : surface(surface_)
    , device{device_}
    , scheduler{scheduler_}
{
    // A surface without an extent yet (a minimized window) defers creation to the first frame.
    void(Create(surface, width_, height_, requested.format, requested.colorSpace));
    watchdog = std::jthread([this](std::stop_token token) { WatchWaits(token); });
}

Swapchain::~Swapchain() {
    Common::DisplayHdrMonitor::Instance().SetPresentingHdr(false);
}

bool Swapchain::Create(
    VkSurfaceKHR_T* surface_,
    u32 width_,
    u32 height_,
    VkFormat requested_format_,
    VkColorSpaceKHR requested_color_space_)
{
    is_outdated = false;
    // Keep recreation pending until creation succeeds, including zero-extent surfaces.
    is_suboptimal = true;
    width = width_;
    height = height_;
    surface = surface_;
    requested_format = requested_format_;
    requested_color_space = requested_color_space_;

    // The guest is told HDR only while an HDR swapchain exists: not after a lost surface or a
    // failed creation.
    auto& monitor = Common::DisplayHdrMonitor::Instance();
    try {
        const auto physical_device = device.GetPhysical();
        const auto capabilities{
            physical_device.GetSurfaceCapabilitiesKHR(VkSurfaceKHR(surface))};
        if (capabilities.maxImageExtent.width == 0 || capabilities.maxImageExtent.height == 0) {
            monitor.SetPresentingHdr(false);
            return false;
        }

        // Submitted work may still wait on the old acquire/present semaphores; destroying them
        // under it loses the device on MoltenVK (window moved to a display with a different
        // scale).
        if (swapchain) {
            const WaitScope waiting{*this, "device idle before recreating the swapchain", 0,
                                    scheduler.CurrentTick()};
            std::scoped_lock lock{scheduler.submit_mutex};
            const VkResult result = device.GetLogical().WaitIdle();
            if (result == VK_ERROR_DEVICE_LOST) {
                device.ReportLoss();
            }
            vk::Check(result);
        }
        Destroy();

        try {
            CreateSwapchain(capabilities);
        } catch (const vk::Exception& exception) {
            // An HDR swapchain needs more memory than an SDR one: present SDR rather than stop.
            // The request stays HDR, so this counts as a fallback below.
            const VkResult result = exception.GetResult();
            if (requested_color_space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR ||
                (result != VK_ERROR_OUT_OF_DEVICE_MEMORY &&
                 result != VK_ERROR_OUT_OF_HOST_MEMORY)) {
                throw;
            }
            LOG_WARNING(Render_Vulkan, "The HDR swapchain could not be created ({}), presenting SDR",
                        exception.what());
            Destroy();
            SCOPE_EXIT {
                requested_format = requested_format_;
                requested_color_space = requested_color_space_;
            };
            requested_format = VK_FORMAT_B8G8R8A8_UNORM;
            requested_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            CreateSwapchain(capabilities);
        }
        CreateSemaphores();
    } catch (...) {
        monitor.SetPresentingHdr(false);
        throw;
    }
    monitor.SetPresentingHdr(IsHdrSurfaceFormat(surface_format));
    if (!FrameFitsSwapchain(requested_color_space, surface_format.colorSpace)) {
        hdr_fallback_count.fetch_add(1, std::memory_order_release);
    }
    creation_count.fetch_add(1, std::memory_order_release);
    is_suboptimal = false;

    resource_ticks.clear();
    resource_ticks.resize(image_count);
    return true;
}

bool Swapchain::AcquireNextImage(bool may_flush, u32 game_frame_presents) {
    const auto began = std::chrono::steady_clock::now();
    VkResult result;
    {
        HitchTrace::Scope trace{HitchTrace::Event::AcquireImage, frame_index};
        result = device.GetLogical().AcquireNextImageKHR(
            *swapchain, ACQUIRE_TIMEOUT_NS, *present_semaphores[frame_index],
            VK_NULL_HANDLE, &image_index);
    }
    switch (ClassifyAcquire(result)) {
    case AcquireAction::Present:
        is_suboptimal |= result == VK_SUBOPTIMAL_KHR;
        break;
    case AcquireAction::Recreate:
        is_outdated = true;
        ReportRecovery(result, "vkAcquireNextImageKHR", std::chrono::steady_clock::now() - began);
        return true;
    case AcquireAction::Throw:
        ReportRecovery(result, "vkAcquireNextImageKHR", std::chrono::steady_clock::now() - began);
        if (result == VK_ERROR_DEVICE_LOST) {
            device.ReportLoss();
        }
        throw vk::Exception(result);
    }

    const WaitScope waiting{*this, "scheduler wait for the image's last use", image_index,
                            resource_ticks[image_index]};
    const auto wait_with_frame_pacing = [this, may_flush, game_frame_presents] {
        if (Settings::GetActiveGameFps(Settings::GetCurrentProgramID()) != 0) {
            scheduler.Wait(resource_ticks[image_index], 0.0, may_flush);
            return;
        }
        switch (Settings::values.frame_pacing_mode.GetValue()) {
        case Settings::FramePacingMode::Target_Auto:
            scheduler.Wait(resource_ticks[image_index], 0.0, may_flush);
            break;
        case Settings::FramePacingMode::Target_30:
            scheduler.Wait(resource_ticks[image_index], 30.0, may_flush, game_frame_presents);
            break;
        case Settings::FramePacingMode::Target_60:
            scheduler.Wait(resource_ticks[image_index], 60.0, may_flush, game_frame_presents);
            break;
        case Settings::FramePacingMode::Target_90:
            scheduler.Wait(resource_ticks[image_index], 90.0, may_flush, game_frame_presents);
            break;
        case Settings::FramePacingMode::Target_120:
            scheduler.Wait(resource_ticks[image_index], 120.0, may_flush, game_frame_presents);
            break;
        }
    };

    wait_with_frame_pacing();

    resource_ticks[image_index] = scheduler.CurrentTick();

    // A suboptimal acquire still acquired an image and signals its semaphore: present it, and let
    // NeedsRecreation() recreate at the next frame.
    return false;
}

void Swapchain::Present(VkSemaphore render_semaphore) {
    const auto present_queue{device.GetPresentQueue()};
    const VkPresentInfoKHR present_info{
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .pNext = nullptr,
        .waitSemaphoreCount = render_semaphore ? 1U : 0U,
        .pWaitSemaphores = &render_semaphore,
        .swapchainCount = 1,
        .pSwapchains = swapchain.address(),
        .pImageIndices = &image_index,
        .pResults = nullptr,
    };
    const WaitScope waiting{*this, "vkQueuePresentKHR", image_index, scheduler.CurrentTick()};
    std::unique_lock lock{scheduler.submit_mutex, std::defer_lock};
    {
        HitchTrace::Scope trace{HitchTrace::Event::QueuePresentMutex, image_index};
        lock.lock();
    }
    bool accepted = false;
    const auto began = std::chrono::steady_clock::now();
    VkResult result;
    {
        HitchTrace::Scope trace{HitchTrace::Event::QueuePresent, image_index};
        result = present_queue.Present(present_info);
    }
    switch (result) {
    case VK_SUCCESS:
        accepted = true;
        break;
    case VK_SUBOPTIMAL_KHR:
        LOG_DEBUG(Render_Vulkan, "Suboptimal swapchain");
        accepted = true;
        break;
    case VK_ERROR_OUT_OF_DATE_KHR:
        is_outdated = true;
        ReportRecovery(result, "vkQueuePresentKHR", std::chrono::steady_clock::now() - began);
        break;
    case VK_ERROR_SURFACE_LOST_KHR:
        ReportRecovery(result, "vkQueuePresentKHR", std::chrono::steady_clock::now() - began);
        vk::Check(result);
        break;
    case VK_ERROR_DEVICE_LOST:
        device.ReportLoss();
        vk::Check(result);
        break;
    default:
        LOG_CRITICAL(Render_Vulkan, "Failed to present with error {}", string_VkResult(result));
        break;
    }
    if (accepted) {
        if (const auto recovered = recovery.Succeed(std::chrono::steady_clock::now())) {
            LOG_WARNING(Render_Vulkan,
                        "Present recovered after {} ms and {} failed attempt(s), first failure {}",
                        recovered->duration.count(), recovered->failures,
                        string_VkResult(recovered->first_result));
        }
    }
    ++frame_index;
    if (frame_index >= image_count) {
        frame_index = 0;
    }
}

void Swapchain::BeginWait(const char* what, u64 index, u64 tick) {
    wait_watch.Begin(what, index, tick, std::chrono::steady_clock::now());
}

void Swapchain::EndWait() {
    if (const auto ended = wait_watch.End(std::chrono::steady_clock::now())) {
        LOG_WARNING(Render_Vulkan, "Present path wait ended: {} took {} ms (image index {}, tick {})",
                    ended->what, ended->elapsed.count(), ended->index, ended->tick);
    }
}

void Swapchain::WatchWaits(std::stop_token token) {
    Common::SetCurrentThreadName("VulkanPresentWatch");
    std::unique_lock lock{watchdog_mutex};
    while (!token.stop_requested()) {
        watchdog_cv.wait_for(lock, token, std::chrono::milliseconds{250}, [] { return false; });
        if (token.stop_requested()) {
            break;
        }
        const auto stalled =
            wait_watch.Poll(std::chrono::steady_clock::now(), WAIT_STALL_THRESHOLD);
        if (!stalled) {
            continue;
        }
        LOG_WARNING(Render_Vulkan,
                    "Present path wait stalled: {} for over {} ms (image index {}, waiting for "
                    "tick {}, current tick {}, GPU tick {})",
                    stalled->what, stalled->elapsed.count(), stalled->index, stalled->tick,
                    scheduler.CurrentTick(), scheduler.KnownGpuTick());
    }
}

bool Swapchain::SurfaceExtentChanged() const {
    if (!swapchain) {
        return false;
    }
    const auto capabilities = device.GetPhysical().GetSurfaceCapabilitiesKHR(VkSurfaceKHR(surface));
    return Vulkan::SurfaceExtentChanged(capabilities.currentExtent, extent);
}

void Swapchain::ReportRecovery(VkResult result, std::string_view what,
                               std::chrono::steady_clock::duration took) {
    if (!recovery.Fail(result, std::chrono::steady_clock::now())) {
        return;
    }
    LOG_WARNING(Render_Vulkan,
                "Present path stalled: {} returned {} after {} ms (swapchain {}x{} {}), "
                "recreating the swapchain",
                what, string_VkResult(result),
                std::chrono::duration_cast<std::chrono::milliseconds>(took).count(), extent.width,
                extent.height, string_VkFormat(surface_format.format));
}

void Swapchain::CreateSwapchain(const VkSurfaceCapabilitiesKHR& capabilities) {
    const auto physical_device{device.GetPhysical()};
    const auto formats{physical_device.GetSurfaceFormatsKHR(VkSurfaceKHR(surface))};
    const auto present_modes = physical_device.GetSurfacePresentModesKHR(VkSurfaceKHR(surface));

    // Keep the SDR choice available even while the active swapchain is HDR.
    sdr_image_format = ChooseSwapSurfaceFormat(formats, VK_FORMAT_B8G8R8A8_UNORM,
                                              VK_COLOR_SPACE_SRGB_NONLINEAR_KHR).format;

    has_mailbox = std::find(present_modes.begin(), present_modes.end(), VK_PRESENT_MODE_MAILBOX_KHR)
                  != present_modes.end();
    has_imm = std::find(present_modes.begin(), present_modes.end(),
                        VK_PRESENT_MODE_IMMEDIATE_KHR) != present_modes.end();
    has_fifo_relaxed = std::find(present_modes.begin(), present_modes.end(),
                                 VK_PRESENT_MODE_FIFO_RELAXED_KHR) != present_modes.end();

    const VkCompositeAlphaFlagBitsKHR alpha_flags{ChooseAlphaFlags(capabilities)};
    surface_format = ChooseSwapSurfaceFormat(formats, requested_format, requested_color_space);
    present_mode = ChooseSwapPresentMode(has_imm, has_mailbox, has_fifo_relaxed);

    u32 requested_image_count{capabilities.minImageCount + 1};
    // Ensure Triple buffering if possible.
    if (capabilities.maxImageCount > 0) {
        if (requested_image_count > capabilities.maxImageCount) {
            requested_image_count = capabilities.maxImageCount;
        } else {
            requested_image_count =
                (std::max)(requested_image_count, (std::min)(3U, capabilities.maxImageCount));
        }
    } else {
        requested_image_count = (std::max)(requested_image_count, 3U);
    }
    VkSwapchainCreateInfoKHR swapchain_ci{
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .pNext = nullptr,
        .flags = 0,
        .surface = VkSurfaceKHR(surface),
        .minImageCount = requested_image_count,
        .imageFormat = surface_format.format,
        .imageColorSpace = surface_format.colorSpace,
        .imageExtent = {},
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .preTransform = capabilities.currentTransform,
        .compositeAlpha = alpha_flags,
        .presentMode = present_mode,
        .clipped = VK_FALSE,
        .oldSwapchain = VkSwapchainKHR{},
    };
    const u32 graphics_family{device.GetGraphicsFamily()};
    const u32 present_family{device.GetPresentFamily()};
    const std::array<u32, 2> queue_indices{graphics_family, present_family};
    if (graphics_family != present_family) {
        swapchain_ci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        swapchain_ci.queueFamilyIndexCount = static_cast<u32>(queue_indices.size());
        swapchain_ci.pQueueFamilyIndices = queue_indices.data();
    }
    // According to Vulkan spec, when using VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR,
    // the base format (imageFormat) MUST be included in pViewFormats
    const std::array view_formats{
        swapchain_ci.imageFormat,  // Base format MUST be first
        VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_B8G8R8A8_SRGB,
    };
    VkImageFormatListCreateInfo format_list{
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR,
        .pNext = nullptr,
        .viewFormatCount = static_cast<u32>(view_formats.size()),
        .pViewFormats = view_formats.data(),
    };
    if (device.IsKhrSwapchainMutableFormatEnabled() &&
        surface_format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        format_list.pNext = std::exchange(swapchain_ci.pNext, &format_list);
        swapchain_ci.flags |= VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
    }
    // Request the size again to reduce the possibility of a TOCTOU race condition.
    const auto updated_capabilities = physical_device.GetSurfaceCapabilitiesKHR(VkSurfaceKHR(surface));
    swapchain_ci.imageExtent = ChooseSwapExtent(updated_capabilities, width, height);
    // Don't add code within this and the swapchain creation.
    swapchain = device.GetLogical().CreateSwapchainKHR(swapchain_ci);

    extent = swapchain_ci.imageExtent;

    images = swapchain.GetImages();
    image_count = static_cast<u32>(images.size());
    image_view_format = VK_FORMAT_B8G8R8A8_UNORM;
    if (surface_format.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        image_view_format = surface_format.format;
    }
}

void Swapchain::CreateSemaphores() {
    present_semaphores.resize(image_count);
    std::ranges::generate(present_semaphores,
                          [this] { return device.GetLogical().CreateSemaphore(); });
    render_semaphores.resize(image_count);
    std::ranges::generate(render_semaphores,
                          [this] { return device.GetLogical().CreateSemaphore(); });
}

void Swapchain::Destroy() {
    frame_index = 0;
    present_semaphores.clear();
    render_semaphores.clear();
    swapchain.reset();
}

void Swapchain::SetHdrMetadata(u16 peak_luminance, u16 reference_white) const {
    if (!device.IsExtHdrMetadataEnabled() ||
        surface_format.colorSpace != VK_COLOR_SPACE_HDR10_ST2084_EXT) {
        return;
    }
    // The game tone maps to the peak it was told about, so that is the brightest the stream
    // gets. Mastering primaries are BT.2020 with a D65 white (the colour space's own). The frame
    // average is not known, so MaxFALL is its upper bound, the peak: Mesa passes a MaxFALL of 0
    // (unknown) on to the Wayland compositor, and Weston answers that with a fatal protocol
    // error.
    const VkHdrMetadataEXT metadata{
        .sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT,
        .pNext = nullptr,
        .displayPrimaryRed = {0.708f, 0.292f},
        .displayPrimaryGreen = {0.170f, 0.797f},
        .displayPrimaryBlue = {0.131f, 0.046f},
        .whitePoint = {0.3127f, 0.3290f},
        .maxLuminance = static_cast<float>(peak_luminance),
        .minLuminance = 0.0f,
        .maxContentLightLevel = static_cast<float>(peak_luminance),
        .maxFrameAverageLightLevel = static_cast<float>(peak_luminance),
    };
    device.GetLogical().SetHdrMetadataEXT(*swapchain, metadata);
    LOG_INFO(Render_Vulkan,
             "HDR10 metadata: BT.2020 primaries, D65 white, max luminance {} nits, MaxCLL {} nits, "
             "MaxFALL {} nits (reference white {} nits)",
             metadata.maxLuminance, metadata.maxContentLightLevel,
             metadata.maxFrameAverageLightLevel, reference_white);
}

bool Swapchain::NeedsPresentModeUpdate() const {
    const auto requested_mode = ChooseSwapPresentMode(has_imm, has_mailbox, has_fifo_relaxed);
    return present_mode != requested_mode;
}

} // namespace Vulkan
