#pragma once
// Threaded recording of the executor's command buffer: the Vulkan driver's own work for each vkCmd* (a quarter of the
// NvnSubmit thread in RE6's heavy scenes: Turnip's vkCmdDrawIndexed, binds, barriers) moves to a thread of its own.
//
// After the device is made (install), the vkCmd* function pointers (volk's globals, and VkContext's indirect-count
// ones) are ours. A call on the command buffer the executor is recording (start .. finish) is copied, with its
// arrays, into a queue; a replay thread makes the real calls, in order, on the other big core. A call on any other
// command buffer (presenting, FSR, the filters, the frame generator, pipeline warm-up) goes to the driver at once.
// finish waits for the replay to catch up before the executor ends and submits the command buffer: the GPU gets
// exactly what it got before. <data>/no_threaded_record (read at each command buffer's start): the old way.

#include "nnsdk/nvn/vk.h"

namespace nvn::vk_defer {

// Once, after vkCreateDevice and the VkContext's own pointers (vk.cpp)
void install(VkContext& c);

// The executor's begin(), right after vkBeginCommandBuffer: from now on calls on cmd are queued (if it's on)
void start(VkCommandBuffer cmd);

// The executor's finish(), right before vkEndCommandBuffer: waits until every queued call has been made
void finish();

}  // namespace nvn::vk_defer
