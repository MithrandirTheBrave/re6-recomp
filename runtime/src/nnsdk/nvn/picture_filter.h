#pragma once
// The picture filters at present (shaders/picture_filter.comp), from the settings menu's Graphics & Audio > Filters, live:
//  - ps1_filter: the PS1 look (a ~240-line grid of big pixels, 15-bit colour with an ordered dither, a CRT's saturation);
//    ps1_scanlines: dark lines between the 240;
//  - vhs_filter: the picture as a tape of it on a TV (shaders/picture_vhs.comp): about 480 lines, soft luma with a halo
//    beside edges, smeared chroma, tape noise and lines that wobble. It takes the PS1 look's place while both are on;
//  - the colour filter: color_hue (-180..180 degrees), color_saturation, color_temperature, color_tint, color_contrast,
//    color_brightness (-100..100 each), numbers in mhr.ini.
// With any of them on, the game's picture goes through one compute pass to the window (FSR is left out meanwhile).

#include "nnsdk/nvn/vk.h"

namespace nvn::picture_filter {

// Any filter on (the settings, read again once a second)
bool active();

// Like fsr::record: src (a sampled view in GENERAL of src_extent), its part viewport from 0,0, into dst (a swapchain image
// in TRANSFER_DST_OPTIMAL) at dst_offset, dst_extent big. false if it can't (the caller blits as before).
bool record(VkCommandBuffer cmd, VkImageView src, VkExtent2D src_extent, VkExtent2D viewport, VkImage dst,
            VkFormat dst_format, VkExtent2D dst_extent, VkOffset2D dst_offset);

void release_if_resized(VkExtent2D output);

}  // namespace nvn::picture_filter
