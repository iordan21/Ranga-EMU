#ifndef RANGA_RETRO_VULKAN_VIDEO_HPP
#define RANGA_RETRO_VULKAN_VIDEO_HPP

#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>

#include "libretro.h"

struct retro_hw_render_interface_vulkan;
struct retro_hw_render_context_negotiation_interface_vulkan;

// Ranga Retro's Vulkan path: the frontend side of libretro's Vulkan interface. It makes the instance, device and
// swapchain on the game window (letting the core choose them through the negotiation interface when it offers one),
// hands the core the queue it draws with, and presents each image the core sets by blitting it into the swapchain.
// Presenting through Vulkan is also what lets ReShade's Vulkan layer, and so DLSS 5, reach native games.
namespace RetroVulkan {

using LogFunction = void (*)(const char* format, ...);

// Whether this PC has a graphics card with Vulkan 1.1 or later (not a processor pretending to be one), for a choice of
// Vulkan made by Ranga and not by the player. RANGA_RETRO_SEM_VULKAN=1 says no and =2 has Create fail, for tests.
bool Available();

// coreWidth x coreHeight, when given: the core is told about a hidden window's surface of that size instead of the game
// window's, for a core that draws its picture to the size of the surface it was given rather than to its frame's
// (Dolphin: at 3x on a 1280x960 window it filled only 1280x960 of its 1920x1584 frame, and the rest showed smeared).
bool Create(HWND window, const retro_hw_render_context_negotiation_interface_vulkan* negotiation, LogFunction log, unsigned coreWidth = 0,
            unsigned coreHeight = 0);
const retro_hw_render_interface_vulkan* Interface();
// Before retro_run: moves to the next sync index and waits until the GPU is done with it.
void BeginFrame();
// After retro_run: shows the image the core set, frameWidth x frameHeight of it, with the aspect ratio.
void Present(HWND window, unsigned frameWidth, unsigned frameHeight, float aspect);
// After retro_run with the window minimized, when there is nothing to show on: the core's commands and semaphores still
// go to the GPU, which the core waits on.
void Skip();
void Resize();
// RANGA_RETRO_STATS: images the core set since the last call, and how many of them were a different image.
void TakeStats(int& sets, int& changes);
void Destroy(const retro_hw_render_context_negotiation_interface_vulkan* negotiation);

}

#endif
