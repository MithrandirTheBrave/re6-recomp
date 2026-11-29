#pragma once
// Pre-rotation: the swapchain's images in the panel's own orientation, the picture turned onto them by us.
//
// A phone's or a Legion Y700's panel is portrait and Android shows the game turned. With a swapchain in the window's
// orientation (preTransform identity) the compositor does the turning, and it cannot hand a turned RGBA layer to the
// display hardware: SurfaceFlinger composes the game with the GPU, every frame, a pass over the whole screen that
// comes out of the game's own GPU time (measured with the picture left sideways, 2026-11-28, a Y700 in a GPU-bound
// place: 84 -> 86 fps). So the swapchain is made in the panel's orientation (preTransform = currentTransform) and each
// path that puts the picture on it turns it in the pass it already makes: the scaling blit is a draw here (a blit
// cannot turn), FSR's and the filters' last copy too, and the HUD turns its bitmaps on the CPU.
// Not with the frame generator or the capture switches (their paths aren't turned), nor with <data>/no_prerotate.

#include "nnsdk/nvn/vk.h"

namespace nvn::present_rotate {

// build_swapchain: 0, 90 or 270 degrees, and the window's size (the picture's orientation)
void set(int degrees, VkExtent2D window);
int degrees();
bool available();  // the device can (VK_KHR_push_descriptor)

// A rectangle of the window, on the swapchain image
VkRect2D turned(VkRect2D r);

// Draws the part `crop` of a sampled image of `size` onto `at` (in the window) of a swapchain image, turned; the rest
// of the image is cleared to black. The image is in TRANSFER_DST_OPTIMAL before and after. False: nothing was done.
bool draw(VkCommandBuffer cmd, VkImageView source, VkExtent2D size, VkRect2D crop, bool linear, VkImage target,
          VkFormat format, VkRect2D at);

// The swapchain is going away: its views and framebuffers too
void forget_targets();

// The top left w x h of a bitmap (`stride` pixels a row) turned the same way: h x w, into `out`, written in order
void turn_pixels(const uint32_t* in, uint32_t stride, uint32_t w, uint32_t h, uint32_t* out);

}  // namespace nvn::present_rotate
