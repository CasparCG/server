/*
 * Copyright (c) 2011 Sveriges Television AB <info@casparcg.com>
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
 * Author: Robert Nagy, ronag89@gmail.com
 */

#include "screen.h"

#include "consumer/screen_consumer.h"

#include <accelerator/accelerator.h>
#include <core/consumer/frame_consumer.h>

#include <boost/property_tree/ptree.hpp>
#include <vector>

#ifdef ENABLE_VULKAN
#include "consumer/screen_consumer_vk.h"
#include <accelerator/vulkan/util/device.h>
#endif

namespace caspar { namespace screen {

namespace {
std::shared_ptr<accelerator::accelerator_device> g_device;
}

void set_accelerator_device(std::shared_ptr<accelerator::accelerator_device> device) { g_device = std::move(device); }

void init(const core::module_dependencies& dependencies)
{
#ifdef ENABLE_VULKAN
    auto vk_device = std::dynamic_pointer_cast<accelerator::vulkan::device>(g_device);
    if (vk_device) {
        dependencies.consumer_registry->register_consumer_factory(
            L"Screen Consumer",
            [vk_device](const std::vector<std::wstring>&                         params,
                        const core::video_format_repository&                     format_repository,
                        const std::vector<spl::shared_ptr<core::video_channel>>& channels,
                        const core::channel_info&                                channel_info) {
                return create_vulkan_consumer(vk_device, params, format_repository, channels, channel_info);
            });
        dependencies.consumer_registry->register_preconfigured_consumer_factory(
            L"screen",
            [vk_device](const boost::property_tree::wptree&                      ptree,
                        const core::video_format_repository&                     format_repository,
                        const std::vector<spl::shared_ptr<core::video_channel>>& channels,
                        const core::channel_info&                                channel_info) {
                return create_preconfigured_vulkan_consumer(vk_device, ptree, format_repository, channels, channel_info);
            });
        return;
    }
#endif
    dependencies.consumer_registry->register_consumer_factory(L"Screen Consumer", create_consumer);
    dependencies.consumer_registry->register_preconfigured_consumer_factory(L"screen", create_preconfigured_consumer);
}

}} // namespace caspar::screen
