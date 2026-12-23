/*
 * Copyright 2025
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * CasparCG is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with CasparCG. If not, see <http://www.gnu.org/licenses/>.
 *
 * Author: Niklas Andersson, niklas@niklaspandersson.se
 */

#pragma once

#include <vulkan/vulkan.hpp>

namespace caspar { namespace accelerator { namespace vulkan {

// Record a single-subresource image layout transition (color, mip 0, layer 0)
// with explicit src/dst access + stage masks. Shared by the transfer paths
// (upload/readback) and the renderer's attachment initialization.
inline void transitionImageLayout(const vk::Image&        image,
                                  vk::ImageLayout         oldLayout,
                                  vk::AccessFlags2        srcAccessMask,
                                  vk::PipelineStageFlags2 srcStage,
                                  vk::ImageLayout         newLayout,
                                  vk::AccessFlags2        dstAccessMask,
                                  vk::PipelineStageFlags2 dstStage,
                                  vk::CommandBuffer       cmdBuffer)
{
    auto range = vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1);

    vk::ImageMemoryBarrier2 barrier{};
    barrier.oldLayout = oldLayout, barrier.newLayout = newLayout, barrier.srcQueueFamilyIndex = vk::QueueFamilyIgnored,
    barrier.dstQueueFamilyIndex = vk::QueueFamilyIgnored, barrier.image = image, barrier.subresourceRange = range;

    barrier.srcAccessMask = srcAccessMask;
    barrier.srcStageMask  = srcStage;

    barrier.dstAccessMask = dstAccessMask;
    barrier.dstStageMask  = dstStage;

    vk::DependencyInfo dep_info;
    dep_info.setImageMemoryBarriers(barrier);

    cmdBuffer.pipelineBarrier2(dep_info);
}

inline void layout_sync(vk::ImageLayout layout, vk::AccessFlags2& access, vk::PipelineStageFlags2& stage)
{
    switch (layout) {
        case vk::ImageLayout::eUndefined:
            access = vk::AccessFlagBits2::eNone;
            stage  = vk::PipelineStageFlagBits2::eTopOfPipe;
            break;
        case vk::ImageLayout::eRenderingLocalRead:
            access = vk::AccessFlagBits2::eColorAttachmentWrite | vk::AccessFlagBits2::eInputAttachmentRead;
            stage  = vk::PipelineStageFlagBits2::eColorAttachmentOutput | vk::PipelineStageFlagBits2::eFragmentShader;
            break;
        case vk::ImageLayout::eShaderReadOnlyOptimal:
            access = vk::AccessFlagBits2::eShaderRead;
            stage  = vk::PipelineStageFlagBits2::eFragmentShader;
            break;
        case vk::ImageLayout::eTransferSrcOptimal:
            access = vk::AccessFlagBits2::eTransferRead;
            stage  = vk::PipelineStageFlagBits2::eTransfer;
            break;
        case vk::ImageLayout::eTransferDstOptimal:
            access = vk::AccessFlagBits2::eTransferWrite;
            stage  = vk::PipelineStageFlagBits2::eTransfer;
            break;
        default:
            access = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
            stage  = vk::PipelineStageFlagBits2::eAllCommands;
            break;
    }
}

}}} // namespace caspar::accelerator::vulkan
