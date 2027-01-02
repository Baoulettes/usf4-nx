// Thorhax intro (thorhax_intro.h): the startup video, played while the game boots behind it.
//
// HOW
//   Start holds the SDK's output and returns; the game boots meanwhile (unseen, unheard, controllers untouched). The
//   video is MPEG-1 (thorhax_intro.mpg, decoded by pl_mpeg) and the sound raw 48 kHz stereo PCM (thorhax_intro.pcm),
//   both linked into the executable; make_intro.sh makes them from the source video. A decode thread on core 1 keeps a
//   few frames ahead in a small queue. The player thread (core 2) shows the frame due at the audio clock (samples
//   audout has played), converting it to RGBA into a Vulkan buffer copied to its own swapchain; a frame that is already late
//   is dropped rather than shown late. Afterwards the swapchain and audout are closed and the output is released:
//   the game's window gets its Vulkan swapchain and its audio output opens the device.

#include "thorhax_intro.h"

#if defined(__SWITCH__)

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include <rex/logging.h>
#include <rex/ui/vulkan/device.h>

#include <switch.h>

#include "pl_mpeg.h"

// The SDK's output hold (windowed_app_context_switch.h).
extern "C" void RexSwitchHoldOutput(void);
extern "C" void RexSwitchReleaseOutput(void);

// The video and its sound, linked in (THORHAX_INTRO_DIR comes from thorhax_intro.cmake; this file is built without
// LTO so the symbols defined here stay visible to the linker).
__asm__(
    ".pushsection .rodata.thorhax_intro, \"a\"\n"
    ".balign 16\n"
    ".global thorhax_intro_video\n"
    "thorhax_intro_video:\n"
    ".incbin \"" THORHAX_INTRO_DIR "/thorhax_intro.mpg\"\n"
    ".global thorhax_intro_video_end\n"
    "thorhax_intro_video_end:\n"
    ".balign 16\n"
    ".global thorhax_intro_audio\n"
    "thorhax_intro_audio:\n"
    ".incbin \"" THORHAX_INTRO_DIR "/thorhax_intro.pcm\"\n"
    ".global thorhax_intro_audio_end\n"
    "thorhax_intro_audio_end:\n"
    ".popsection\n");

extern "C" const uint8_t thorhax_intro_video[];
extern "C" const uint8_t thorhax_intro_video_end[];
extern "C" const uint8_t thorhax_intro_audio[];
extern "C" const uint8_t thorhax_intro_audio_end[];

namespace thorhax::intro {

namespace {

constexpr double kUnskippableSeconds = 3.0;
// Held together, at any time.
constexpr u64 kSecretSkip = HidNpadButton_Minus | HidNpadButton_Plus;
constexpr u64 kSkipButtons = HidNpadButton_A | HidNpadButton_B | HidNpadButton_X | HidNpadButton_Y |
                             HidNpadButton_Plus | HidNpadButton_Minus | HidNpadButton_L | HidNpadButton_R |
                             HidNpadButton_ZL | HidNpadButton_ZR;
// The framebuffer is the size of the default window; the system scales it to the docked output.
constexpr u32 kWidth = 1280;
constexpr u32 kHeight = 720;
// Decoded frames kept ahead of the display: room for the slower intra frames.
constexpr uint32_t kSlots = 6;
// Above the game's threads (0x3B), so its loading does not make the video stutter.
constexpr int kDecodeCore = 1;
constexpr int kPlayerCore = 2;
constexpr int kThreadPriority = 0x2C;
constexpr u32 kSampleRate = 48000;
constexpr u32 kBytesPerSample = 4;  // s16 stereo
// Four 100 ms audout buffers, refilled as they come back.
constexpr u32 kAudioBufferSamples = 4800;
constexpr u32 kAudioBufferBytes = kAudioBufferSamples * kBytesPerSample;
constexpr u32 kAudioBufferAlloc = (kAudioBufferBytes + 0xFFF) & ~0xFFFu;
constexpr size_t kAudioBufferCount = 4;
// Never longer than this, whatever the clocks say.
constexpr u64 kMaxSeconds = 20;

struct Slot {
  std::unique_ptr<uint8_t[]> y, cb, cr;
  plm_frame_t frame{};
};

struct Decoder {
  plm_t* plm = nullptr;
  Slot slots[kSlots];
  std::atomic<uint32_t> written{0};
  std::atomic<uint32_t> read{0};
  std::atomic<bool> ended{false};
  std::atomic<bool> stop{false};
  u64 max_decode_ticks = 0;
  u64 total_decode_ticks = 0;
  Thread thread{};
};

void CopyPlane(plm_plane_t& to, uint8_t* storage, const plm_plane_t& from) {
  to = from;
  to.data = storage;
  std::memcpy(storage, from.data, size_t(from.width) * from.height);
}

void DecodeMain(void* arg) {
  auto& d = *static_cast<Decoder*>(arg);
  for (uint32_t n = 0;; ++n) {
    while (n - d.read.load(std::memory_order_acquire) >= kSlots) {
      if (d.stop.load(std::memory_order_relaxed)) {
        break;
      }
      svcSleepThread(1'000'000);
    }
    if (d.stop.load(std::memory_order_relaxed)) {
      break;
    }
    const u64 start = armGetSystemTick();
    plm_frame_t* frame = plm_decode_video(d.plm);
    if (!frame) {
      break;
    }
    Slot& slot = d.slots[n % kSlots];
    slot.frame = *frame;
    CopyPlane(slot.frame.y, slot.y.get(), frame->y);
    CopyPlane(slot.frame.cb, slot.cb.get(), frame->cb);
    CopyPlane(slot.frame.cr, slot.cr.get(), frame->cr);
    const u64 ticks = armGetSystemTick() - start;
    d.max_decode_ticks = std::max(d.max_decode_ticks, ticks);
    d.total_decode_ticks += ticks;
    d.written.store(n + 1, std::memory_order_release);
  }
  d.ended.store(true, std::memory_order_release);
}

struct Audio {
  bool open = false;
  AudioOutBuffer buffers[kAudioBufferCount]{};
  void* memory[kAudioBufferCount]{};
  size_t next_byte = 0;
  u64 played_base = 0;

  static size_t TotalBytes() { return size_t(thorhax_intro_audio_end - thorhax_intro_audio); }

  // Fills a buffer with the next part of the sound and queues it; false when there is none left.
  bool Queue(AudioOutBuffer& buffer) {
    const size_t bytes = std::min<size_t>(kAudioBufferBytes, TotalBytes() - next_byte);
    if (bytes == 0) {
      return false;
    }
    std::memcpy(buffer.buffer, thorhax_intro_audio + next_byte, bytes);
    next_byte += bytes;
    buffer.next = nullptr;
    buffer.data_size = bytes;
    buffer.data_offset = 0;
    return R_SUCCEEDED(audoutAppendAudioOutBuffer(&buffer));
  }

  void Open() {
    Result rc = audoutInitialize();
    if (R_FAILED(rc)) {
      REXLOG_WARN("intro: audoutInitialize failed: 0x{:08X} (the video plays without sound)", rc);
      return;
    }
    rc = audoutStartAudioOut();
    if (R_FAILED(rc)) {
      REXLOG_WARN("intro: audoutStartAudioOut failed: 0x{:08X} (the video plays without sound)", rc);
      audoutExit();
      return;
    }
    open = true;
    if (R_FAILED(audoutGetAudioOutPlayedSampleCount(&played_base))) {
      played_base = 0;
    }
    for (size_t i = 0; i < kAudioBufferCount; ++i) {
      memory[i] = std::aligned_alloc(0x1000, kAudioBufferAlloc);
      buffers[i].buffer = memory[i];
      buffers[i].buffer_size = kAudioBufferAlloc;
      Queue(buffers[i]);
    }
  }

  void Pump() {
    if (!open) {
      return;
    }
    AudioOutBuffer* released = nullptr;
    u32 count = 0;
    while (R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&released, &count)) && count > 0 && released) {
      Queue(*released);
    }
  }

  // Seconds of sound played, or a negative value when the device cannot say.
  double PlayedSeconds() const {
    u64 played = 0;
    if (!open || R_FAILED(audoutGetAudioOutPlayedSampleCount(&played))) {
      return -1.0;
    }
    return double(played - played_base) / kSampleRate;
  }

  // Without a played-sample count, all of it queued is as close as it gets.
  bool Done() const {
    const double played = PlayedSeconds();
    return !open || (played < 0.0 ? next_byte >= TotalBytes()
                                  : played >= double(TotalBytes() / kBytesPerSample) / kSampleRate);
  }

  void Close() {
    if (!open) {
      return;
    }
    audoutStopAudioOut();
    bool flushed = false;
    audoutFlushAudioOutBuffers(&flushed);
    audoutExit();
    for (void* p : memory) {
      std::free(p);
    }
    open = false;
  }
};

// Draws the frames with the game's Vulkan device: CPU RGBA buffer -> swapchain image (no shaders). Its own surface
// and swapchain on the default window, which the game leaves free while the output is held.
struct Screen {
  rex::ui::vulkan::VulkanDevice* dev = nullptr;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  static constexpr uint32_t kMaxImages = 8;
  VkImage images[kMaxImages]{};
  VkSemaphore done[kMaxImages]{};
  uint32_t count = 0;
  VkSemaphore acquired = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cb = VK_NULL_HANDLE;
  VkBuffer buffer = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  uint8_t* pixels = nullptr;

  bool Open(rex::ui::vulkan::VulkanDevice* device) {
    dev = device;
    const auto& ifn = dev->vulkan_instance()->functions();
    const auto& dfn = dev->functions();
    const VkInstance instance = dev->vulkan_instance()->instance();
    const VkPhysicalDevice physical = dev->physical_device();
    const VkDevice vk = dev->device();
    const uint32_t family = dev->queue_family_graphics_compute();

    VkViSurfaceCreateInfoNN surface_info{VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN};
    surface_info.window = nwindowGetDefault();
    if (ifn.vkCreateViSurfaceNN(instance, &surface_info, nullptr, &surface) != VK_SUCCESS) return false;
    VkBool32 supported = VK_FALSE;
    VkSurfaceCapabilitiesKHR caps{};
    if (ifn.vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface, &supported) != VK_SUCCESS || !supported ||
        ifn.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps) != VK_SUCCESS ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
      return false;
    }

    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface;
    info.minImageCount = std::max(2u, caps.minImageCount);
    info.imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
    info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent = {kWidth, kHeight};
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                              ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                              : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    if (dfn.vkCreateSwapchainKHR(vk, &info, nullptr, &swapchain) != VK_SUCCESS) return false;
    count = kMaxImages;
    if (dfn.vkGetSwapchainImagesKHR(vk, swapchain, &count, images) != VK_SUCCESS) return false;

    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = VkDeviceSize(kWidth) * kHeight * 4;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (dfn.vkCreateBuffer(vk, &buffer_info, nullptr, &buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements need{};
    dfn.vkGetBufferMemoryRequirements(vk, buffer, &need);
    VkPhysicalDeviceMemoryProperties props{};
    ifn.vkGetPhysicalDeviceMemoryProperties(physical, &props);
    constexpr VkMemoryPropertyFlags kWanted =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (type < props.memoryTypeCount &&
           (!(need.memoryTypeBits & (1u << type)) || (props.memoryTypes[type].propertyFlags & kWanted) != kWanted)) {
      ++type;
    }
    if (type == props.memoryTypeCount) return false;
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = need.size;
    alloc.memoryTypeIndex = type;
    void* mapped = nullptr;
    if (dfn.vkAllocateMemory(vk, &alloc, nullptr, &memory) != VK_SUCCESS ||
        dfn.vkBindBufferMemory(vk, buffer, memory, 0) != VK_SUCCESS ||
        dfn.vkMapMemory(vk, memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
      return false;
    }
    pixels = static_cast<uint8_t*>(mapped);
    // Opaque alpha once: pl_mpeg's RGBA conversion leaves the alpha bytes alone.
    std::fill_n(reinterpret_cast<uint32_t*>(pixels), size_t(kWidth) * kHeight, 0xFF000000u);

    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = family;
    if (dfn.vkCreateCommandPool(vk, &pool_info, nullptr, &pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cb_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cb_info.commandPool = pool;
    cb_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cb_info.commandBufferCount = 1;
    if (dfn.vkAllocateCommandBuffers(vk, &cb_info, &cb) != VK_SUCCESS) return false;
    VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (dfn.vkCreateSemaphore(vk, &semaphore_info, nullptr, &acquired) != VK_SUCCESS) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (dfn.vkCreateSemaphore(vk, &semaphore_info, nullptr, &done[i]) != VK_SUCCESS) return false;
    }
    VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    return dfn.vkCreateFence(vk, &fence_info, nullptr, &fence) == VK_SUCCESS;
  }

  // Waits until the previous copy has finished: the buffer is free to write again.
  bool Wait() {
    return dev->functions().vkWaitForFences(dev->device(), 1, &fence, VK_TRUE, 1'000'000'000) == VK_SUCCESS;
  }

  // Presents what is in the buffer.
  bool Present() {
    const auto& dfn = dev->functions();
    uint32_t index = 0;
    const VkResult got = dfn.vkAcquireNextImageKHR(dev->device(), swapchain, 1'000'000'000, acquired,
                                                   VK_NULL_HANDLE, &index);
    if (got != VK_SUCCESS && got != VK_SUBOPTIMAL_KHR) return false;

    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (dfn.vkBeginCommandBuffer(cb, &begin) != VK_SUCCESS) return false;
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = images[index];
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    dfn.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &barrier);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {kWidth, kHeight, 1};
    dfn.vkCmdCopyBufferToImage(cb, buffer, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    dfn.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &barrier);
    if (dfn.vkEndCommandBuffer(cb) != VK_SUCCESS) return false;

    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &acquired;
    submit.pWaitDstStageMask = &stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cb;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &done[index];
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &done[index];
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain;
    present.pImageIndices = &index;

    dfn.vkResetFences(dev->device(), 1, &fence);
    // The queue is shared with the booting game.
    const auto queue = dev->AcquireQueue(dev->queue_family_graphics_compute(), 0);
    if (dfn.vkQueueSubmit(queue.queue(), 1, &submit, fence) != VK_SUCCESS) return false;
    const VkResult shown = dfn.vkQueuePresentKHR(queue.queue(), &present);
    return shown == VK_SUCCESS || shown == VK_SUBOPTIMAL_KHR;
  }

  void Close() {
    if (!dev) return;
    const auto& dfn = dev->functions();
    const VkDevice vk = dev->device();
    {
      const auto queue = dev->AcquireQueue(dev->queue_family_graphics_compute(), 0);
      // Not in the SDK's function table. It also covers the last present.
      const auto wait_idle = reinterpret_cast<PFN_vkQueueWaitIdle>(
          dev->vulkan_instance()->functions().vkGetDeviceProcAddr(vk, "vkQueueWaitIdle"));
      if (wait_idle) wait_idle(queue.queue());
    }
    // Every vkDestroy* accepts a null handle.
    dfn.vkDestroyFence(vk, fence, nullptr);
    dfn.vkDestroySemaphore(vk, acquired, nullptr);
    for (VkSemaphore semaphore : done) dfn.vkDestroySemaphore(vk, semaphore, nullptr);
    dfn.vkDestroyCommandPool(vk, pool, nullptr);
    dfn.vkDestroyBuffer(vk, buffer, nullptr);
    dfn.vkFreeMemory(vk, memory, nullptr);
    if (swapchain) dfn.vkDestroySwapchainKHR(vk, swapchain, nullptr);
    if (surface) {
      dev->vulkan_instance()->functions().vkDestroySurfaceKHR(dev->vulkan_instance()->instance(), surface, nullptr);
    }
    dev = nullptr;
  }
};

// The intro's own thread: everything from opening the framebuffer to giving the output back.
void PlayerMain(void* arg) {
  auto* device = static_cast<rex::ui::vulkan::VulkanDevice*>(arg);
  const u64 started = armGetSystemTick();
  auto seconds_since = [](u64 tick) { return double(armTicksToNs(armGetSystemTick() - tick)) / 1e9; };

  auto decoder = std::make_unique<Decoder>();
  decoder->plm = plm_create_with_memory(const_cast<uint8_t*>(thorhax_intro_video),
                                        size_t(thorhax_intro_video_end - thorhax_intro_video), 0);
  if (!decoder->plm) {
    REXLOG_WARN("intro: the video could not be opened");
    RexSwitchReleaseOutput();
    return;
  }
  plm_set_audio_enabled(decoder->plm, 0);
  const int width = plm_get_width(decoder->plm);
  const int height = plm_get_height(decoder->plm);
  const double fps = plm_get_framerate(decoder->plm);
  if (width != int(kWidth) || height != int(kHeight) || fps <= 0.0) {
    REXLOG_WARN("intro: the video is {}x{} at {} fps, not {}x{}", width, height, fps, kWidth, kHeight);
    plm_destroy(decoder->plm);
    RexSwitchReleaseOutput();
    return;
  }
  const size_t luma = size_t((width + 15) & ~15) * ((height + 15) & ~15);
  for (Slot& slot : decoder->slots) {
    slot.y = std::make_unique<uint8_t[]>(luma);
    slot.cb = std::make_unique<uint8_t[]>(luma / 4);
    slot.cr = std::make_unique<uint8_t[]>(luma / 4);
  }

  Screen screen;
  if (!screen.Open(device)) {
    REXLOG_WARN("intro: no Vulkan swapchain");
    screen.Close();
    plm_destroy(decoder->plm);
    RexSwitchReleaseOutput();
    return;
  }

  hidInitialize();
  padConfigureInput(8, HidNpadStyleSet_NpadStandard);
  PadState pad{};
  padInitializeAny(&pad);

  Result rc = threadCreate(&decoder->thread, DecodeMain, decoder.get(), nullptr, 0x20000, kThreadPriority, kDecodeCore);
  if (R_SUCCEEDED(rc)) {
    rc = threadStart(&decoder->thread);
    if (R_FAILED(rc)) {
      threadClose(&decoder->thread);
    }
  }
  if (R_FAILED(rc)) {
    REXLOG_WARN("intro: no decode thread: 0x{:08X}", rc);
    screen.Close();
    plm_destroy(decoder->plm);
    RexSwitchReleaseOutput();
    return;
  }
  // A full queue before the sound starts.
  while (decoder->written.load(std::memory_order_acquire) < kSlots &&
         !decoder->ended.load(std::memory_order_acquire)) {
    svcSleepThread(2'000'000);
  }

  Audio audio;
  audio.Open();
  const u64 playback_started = armGetSystemTick();
  auto clock = [&]() {
    const double played = audio.PlayedSeconds();
    return played >= 0.0 ? played : seconds_since(playback_started);
  };

  uint32_t shown = 0;
  uint32_t dropped = 0;
  const char* ending = "ended";
  double ended_at = 0.0;
  for (;;) {
    padUpdate(&pad);
    const double now = clock();
    ended_at = now;
    if ((padGetButtons(&pad) & kSecretSkip) == kSecretSkip) {
      ending = "skipped with - and +";
      break;
    }
    if (now >= kUnskippableSeconds && (padGetButtonsDown(&pad) & kSkipButtons)) {
      ending = "skipped";
      break;
    }
    audio.Pump();

    // The newest decoded frame that is due. In the background (HOME, sleep) nothing is shown; the system suspends
    // the process soon after anyway.
    const uint32_t next = decoder->read.load(std::memory_order_relaxed);
    const uint32_t ready = decoder->written.load(std::memory_order_acquire);
    const auto due = uint32_t(now * fps);
    if (next < ready && next <= due && appletGetFocusState() == AppletFocusState_InFocus) {
      const uint32_t pick = std::min(due, ready - 1);
      dropped += pick - next;
      if (!screen.Wait()) {
        ending = "stopped: the GPU did not answer";
        break;
      }
      plm_frame_to_rgba(&decoder->slots[pick % kSlots].frame, screen.pixels, int(kWidth * 4));
      if (!screen.Present()) {
        ending = "stopped: present failed";
        break;
      }
      ++shown;
      decoder->read.store(pick + 1, std::memory_order_release);
      continue;
    }
    if (decoder->ended.load(std::memory_order_acquire) && next == ready && audio.Done()) {
      break;
    }
    if (seconds_since(started) > double(kMaxSeconds)) {
      ending = "stopped by the time limit";
      break;
    }
    svcSleepThread(2'000'000);
  }

  decoder->stop.store(true, std::memory_order_relaxed);
  threadWaitForExit(&decoder->thread);
  threadClose(&decoder->thread);
  audio.Close();
  screen.Close();
  plm_destroy(decoder->plm);
  // The game's swapchain and audio from here on.
  RexSwitchReleaseOutput();

  const uint32_t decoded = decoder->written.load(std::memory_order_acquire);
  REXLOG_INFO("intro: {} of {} frames shown ({} late), decode {:.1f} ms average / {:.1f} ms slowest; {} at {:.1f} s "
              "({:.1f} s after the start)",
              shown, decoded, dropped,
              decoded ? double(armTicksToNs(decoder->total_decode_ticks / decoded)) / 1e6 : 0.0,
              double(armTicksToNs(decoder->max_decode_ticks)) / 1e6, ending, ended_at, seconds_since(started));
}

Thread g_player{};

}  // namespace

void Start(rex::ui::vulkan::VulkanDevice* device) {
  // Before anything can open the window or the audio device.
  RexSwitchHoldOutput();
  Result rc = threadCreate(&g_player, PlayerMain, device, nullptr, 0x20000, kThreadPriority, kPlayerCore);
  if (R_SUCCEEDED(rc)) {
    rc = threadStart(&g_player);
  }
  if (R_FAILED(rc)) {
    REXLOG_WARN("intro: no player thread: 0x{:08X}", rc);
    RexSwitchReleaseOutput();
  }
}

}  // namespace thorhax::intro

#else

namespace thorhax::intro {

void Start(rex::ui::vulkan::VulkanDevice*) {}

}  // namespace thorhax::intro

#endif
