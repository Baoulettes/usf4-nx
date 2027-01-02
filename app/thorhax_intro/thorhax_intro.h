// Thorhax intro: the short video every Thorhax port shows at startup (Switch only; elsewhere it does nothing).
// Self-contained so it can be copied into another port: this folder plus one call (see README.md).

#pragma once

namespace rex::ui::vulkan {
class VulkanDevice;
}

namespace thorhax::intro {

// Starts the intro on its own threads and returns at once, so the game boots while it plays. It draws with the game's
// Vulkan device into its own swapchain on the default window, holding the SDK's output until it ends. Call it on the
// main thread once the device exists and before the game's window is opened.
void Start(rex::ui::vulkan::VulkanDevice* device);

}  // namespace thorhax::intro
