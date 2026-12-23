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
 */

#include "screen_consumer_vk.h"

#include "consumer_screen_vk_fragment.h"
#include "consumer_screen_vk_vertex.h"

#include <SFML/Window.hpp>

#include <accelerator/vulkan/util/barrier.h>
#include <accelerator/vulkan/util/device.h>
#include <accelerator/vulkan/util/texture.h>
#include <accelerator/vulkan/util/transfer.h>
#include <accelerator/vulkan/util/vulkan_queue.h>

#include <common/diagnostics/graph.h>
#include <common/except.h>
#include <common/future.h>
#include <common/log.h>
#include <common/param.h>
#include <common/timer.h>
#include <common/timespan.h>
#include <common/utf.h>

#include <core/consumer/channel_info.h>
#include <core/consumer/frame_consumer.h>
#include <core/frame/frame.h>
#include <core/frame/pixel_format.h>
#include <core/video_format.h>

#include <boost/algorithm/string.hpp>
#include <boost/property_tree/ptree.hpp>

#include <tbb/concurrent_queue.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <thread>
#include <vector>

#ifdef WIN32
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif

namespace caspar { namespace screen {

enum class stretch
{
    none,
    uniform,
    fill,
    uniform_to_fill
};

struct vulkan_configuration
{
    enum class aspect_ratio
    {
        aspect_4_3 = 0,
        aspect_16_9,
        aspect_invalid,
    };

    enum class colour_spaces
    {
        RGB               = 0,
        datavideo_full    = 1,
        datavideo_limited = 2
    };

    int            screen_index  = 0;
    int            screen_x      = 0;
    int            screen_y      = 0;
    int            screen_width  = 0;
    int            screen_height = 0;
    stretch        stretch_mode  = stretch::fill;
    aspect_ratio   aspect        = aspect_ratio::aspect_invalid;
    colour_spaces  colour_space  = colour_spaces::RGB;
    bool           windowed      = true;
    bool           vsync         = false;
    bool           interactive   = true;
    bool           borderless    = false;
    bool           always_on_top = false;
    bool           gpu_texture   = true;
    bool           key_only      = false;
    bool           sbs_key       = false;
    timespan       delay;
    std::wstring   name;
};

struct screen_push_constants
{
    int key_only     = 0;
    int colour_space = 0;
    int window_width = 0;
};

class vulkan_screen_consumer
{
    std::shared_ptr<accelerator::vulkan::device> device_;
    vulkan_configuration                         config_;
    core::video_format_desc                      format_desc_;
    int                                          channel_index_;

    int screen_x_       = 0;
    int screen_y_       = 0;
    int screen_width_   = 0;
    int screen_height_  = 0;
    int square_width_   = 0;
    int square_height_  = 0;

    sf::Window window_;

    vk::SurfaceKHR               surface_;
    vk::SwapchainKHR             swapchain_;
    vk::Format                   swapchain_format_ = vk::Format::eUndefined;
    vk::Extent2D                 swapchain_extent_{};
    std::vector<vk::Image>       swapchain_images_;
    std::vector<vk::ImageView>   swapchain_views_;
    vk::RenderPass               render_pass_;
    std::vector<vk::Framebuffer> framebuffers_;
    vk::DescriptorSetLayout      set_layout_;
    vk::PipelineLayout           pipeline_layout_;
    vk::Pipeline                 pipeline_;
    vk::DescriptorPool           descriptor_pool_;
    vk::DescriptorSet            descriptor_set_;
    vk::Sampler                  sampler_;
    vk::CommandPool              command_pool_;
    vk::CommandBuffer            command_buffer_;
    vk::Semaphore                image_available_;
    std::vector<vk::Semaphore>   render_finished_;
    vk::Fence                    in_flight_;

    tbb::concurrent_bounded_queue<core::const_frame>     frame_buffer_;
    core::const_frame                                    in_flight_frame_;
    std::shared_ptr<accelerator::vulkan::texture>        host_texture_;
    std::atomic<bool>                                is_running_{true};
    std::thread                                      thread_;
    spl::shared_ptr<diagnostics::graph>              graph_;
    caspar::timer                                    tick_timer_;

  public:
    vulkan_screen_consumer(std::shared_ptr<accelerator::vulkan::device> device,
                           vulkan_configuration                         config,
                           const core::video_format_desc&               format_desc,
                           int                                          channel_index)
        : device_(std::move(device))
        , config_(std::move(config))
        , format_desc_(format_desc)
        , channel_index_(channel_index)
        , square_width_(format_desc.square_width)
        , square_height_(format_desc.square_height)
    {
        if (format_desc_.format == core::video_format::ntsc &&
            config_.aspect == vulkan_configuration::aspect_ratio::aspect_4_3) {
        } else if (config_.aspect == vulkan_configuration::aspect_ratio::aspect_16_9) {
            square_width_ = format_desc.height * 16 / 9;
        } else if (config_.aspect == vulkan_configuration::aspect_ratio::aspect_4_3) {
            square_width_ = format_desc.height * 4 / 3;
        }

        auto delay_frames = config_.delay.in_frames(format_desc_.fps);
        delay_frames      = std::clamp<int>(delay_frames, 0, format_desc_.fps);
        CASPAR_LOG(info) << print() << " Latency: " << delay_frames << " frames";
        frame_buffer_.set_capacity(delay_frames + std::max(1, format_desc_.field_count));
        while (delay_frames--) {
            frame_buffer_.push(core::const_frame{});
        }

        graph_->set_color("tick-time", diagnostics::color(0.0f, 0.6f, 0.9f));
        graph_->set_text(print());
        diagnostics::register_graph(graph_);

        thread_ = std::thread([this] { run(); });
    }

    ~vulkan_screen_consumer()
    {
        is_running_ = false;
        frame_buffer_.abort();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    std::future<bool> send(core::video_field, const core::const_frame& frame)
    {
        int tries = 0;
        while (tries++ < 8 && is_running_) {
            if (frame_buffer_.try_push(frame)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (tries >= 8) {
            graph_->set_tag(diagnostics::tag_severity::WARNING, "dropped-frame");
        }
        return make_ready_future(is_running_.load());
    }

    std::wstring print() const
    {
        return (config_.name.empty() ? L"screen" : config_.name) + L" [" + std::to_wstring(channel_index_) + L"|" +
               format_desc_.name + L"]";
    }

  private:
    vk::Device vk_device() const { return device_->getVkDevice(); }

    void run()
    {
        try {
            create_window();
            create_surface();
            create_swapchain();
            create_pipeline();
            create_sync();

            if (config_.gpu_texture) {
                CASPAR_LOG(info) << print() << L" Using Vulkan GPU texture for rendering.";
            } else {
                CASPAR_LOG(info) << print() << L" Using frame copied to host for rendering.";
            }
            if (config_.colour_space == vulkan_configuration::colour_spaces::datavideo_full ||
                config_.colour_space == vulkan_configuration::colour_spaces::datavideo_limited) {
                CASPAR_LOG(info) << print() << L" Enabled colours conversion for DataVideo TC-100/TC-200 "
                                 << (config_.colour_space == vulkan_configuration::colour_spaces::datavideo_full
                                         ? L"(Full Range)."
                                         : L"(Limited Range).");
            }

            while (is_running_) {
                tick();
            }
        } catch (tbb::user_abort&) {
        } catch (...) {
            CASPAR_LOG_CURRENT_EXCEPTION();
            is_running_ = false;
        }

        destroy_vulkan();
        host_texture_.reset();
        in_flight_frame_ = core::const_frame();
        window_.close();
    }

    bool poll_window()
    {
#if SFML_VERSION_MAJOR >= 3
        while (const auto event = window_.pollEvent()) {
            if (event->is<sf::Event::Closed>()) {
                is_running_ = false;
                return false;
            }
        }
#else
        sf::Event event;
        while (window_.pollEvent(event)) {
            if (event.type == sf::Event::Closed) {
                is_running_ = false;
                return false;
            }
        }
#endif
        return true;
    }

    void wait_device_idle(bool queue_already_locked)
    {
        if (queue_already_locked) {
            vk_device().waitIdle();
            return;
        }
        auto lock = device_->queue()->scoped_lock();
        vk_device().waitIdle();
    }

    void destroy_present_semaphores()
    {
        for (auto semaphore : render_finished_) {
            if (semaphore) {
                vk_device().destroySemaphore(semaphore);
            }
        }
        render_finished_.clear();
    }

    void create_window()
    {
#ifdef WIN32
        DISPLAY_DEVICE d_device = {sizeof(d_device), 0};
        std::vector<DISPLAY_DEVICE> display_devices;
        for (int n = 0; EnumDisplayDevices(nullptr, n, &d_device, 0); ++n) {
            display_devices.push_back(d_device);
        }
        if (config_.screen_index < static_cast<int>(display_devices.size())) {
            DEVMODE devmode = {};
            if (EnumDisplaySettings(display_devices[config_.screen_index].DeviceName, ENUM_CURRENT_SETTINGS, &devmode)) {
                screen_x_      = devmode.dmPosition.x;
                screen_y_      = devmode.dmPosition.y;
                screen_width_  = static_cast<int>(devmode.dmPelsWidth);
                screen_height_ = static_cast<int>(devmode.dmPelsHeight);
            }
        }
#endif
        if (config_.windowed) {
            screen_x_ += config_.screen_x;
            screen_y_ += config_.screen_y;

            if (config_.screen_width > 0 && config_.screen_height > 0) {
                screen_width_  = config_.screen_width;
                screen_height_ = config_.screen_height;
            } else if (config_.screen_width > 0) {
                screen_width_  = config_.screen_width;
                screen_height_ = square_height_ * config_.screen_width / square_width_;
            } else if (config_.screen_height > 0) {
                screen_height_ = config_.screen_height;
                screen_width_  = square_width_ * config_.screen_height / square_height_;
            } else {
                screen_width_  = square_width_;
                screen_height_ = square_height_;
            }
        } else if (screen_width_ == 0) {
            screen_width_  = square_width_;
            screen_height_ = square_height_;
        }

        const int window_width = config_.sbs_key ? screen_width_ * 2 : screen_width_;

#if SFML_VERSION_MAJOR >= 3
        sf::VideoMode mode{sf::Vector2u(static_cast<unsigned>(window_width), static_cast<unsigned>(screen_height_))};
        auto          state = config_.windowed || config_.borderless ? sf::State::Windowed : sf::State::Fullscreen;
        auto          style = config_.borderless ? sf::Style::None : sf::Style::Default;
        window_.create(mode, u8(print()), style, state);
#else
        const auto style = config_.borderless ? sf::Style::None
                           : config_.windowed ? sf::Style::Resize | sf::Style::Close
                                              : sf::Style::Fullscreen;
        window_.create(sf::VideoMode(window_width, screen_height_), u8(print()), style, sf::ContextSettings(0, 0, 0));
#endif
        window_.setPosition(sf::Vector2i(screen_x_, screen_y_));
        window_.setMouseCursorVisible(config_.interactive);
        window_.setActive(false);

#ifdef WIN32
        if (config_.always_on_top) {
            SetWindowPos(window_.getSystemHandle(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
#endif
    }

    void create_surface()
    {
#ifdef WIN32
        vk::Win32SurfaceCreateInfoKHR info{};
        info.hinstance = GetModuleHandle(nullptr);
        info.hwnd      = window_.getSystemHandle();
        surface_       = device_->instance().createWin32SurfaceKHR(info);
#else
        throw std::runtime_error("Vulkan screen consumer is only implemented on Windows");
#endif
        auto present = device_->physical_device().getSurfaceSupportKHR(device_->queue()->family_index(), surface_);
        if (!present) {
            CASPAR_THROW_EXCEPTION(not_supported() << msg_info("Vulkan queue cannot present to the screen window."));
        }
    }

    void create_swapchain()
    {
        auto physical = device_->physical_device();
        auto caps     = physical.getSurfaceCapabilitiesKHR(surface_);
        auto formats  = physical.getSurfaceFormatsKHR(surface_);
        auto modes    = physical.getSurfacePresentModesKHR(surface_);

        swapchain_format_ = formats.front().format;
        auto color_space  = formats.front().colorSpace;
        for (auto& format : formats) {
            if (format.format == vk::Format::eB8G8R8A8Unorm || format.format == vk::Format::eR8G8B8A8Unorm) {
                swapchain_format_ = format.format;
                color_space       = format.colorSpace;
                break;
            }
        }

        swapchain_extent_ = caps.currentExtent;
        if (swapchain_extent_.width == UINT32_MAX) {
            auto size               = window_.getSize();
            swapchain_extent_.width = size.x;
            swapchain_extent_.height = size.y;
        }

        uint32_t image_count = caps.minImageCount + 1;
        if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
            image_count = caps.maxImageCount;
        }

        vk::PresentModeKHR present_mode = vk::PresentModeKHR::eFifo;
        if (!config_.vsync) {
            for (auto mode : modes) {
                if (mode == vk::PresentModeKHR::eMailbox) {
                    present_mode = mode;
                    break;
                }
                if (mode == vk::PresentModeKHR::eImmediate) {
                    present_mode = mode;
                }
            }
        }

        vk::SwapchainCreateInfoKHR info{};
        info.surface          = surface_;
        info.minImageCount    = image_count;
        info.imageFormat      = swapchain_format_;
        info.imageColorSpace  = color_space;
        info.imageExtent      = swapchain_extent_;
        info.imageArrayLayers = 1;
        info.imageUsage       = vk::ImageUsageFlagBits::eColorAttachment;
        info.imageSharingMode = vk::SharingMode::eExclusive;
        info.preTransform     = caps.currentTransform;
        info.compositeAlpha   = vk::CompositeAlphaFlagBitsKHR::eOpaque;
        info.presentMode      = present_mode;
        info.clipped          = true;

        swapchain_        = vk_device().createSwapchainKHR(info);
        swapchain_images_ = vk_device().getSwapchainImagesKHR(swapchain_);

        destroy_present_semaphores();
        render_finished_.reserve(swapchain_images_.size());
        for (size_t n = 0; n < swapchain_images_.size(); ++n) {
            render_finished_.push_back(vk_device().createSemaphore({}));
        }

        swapchain_views_.clear();
        for (auto image : swapchain_images_) {
            vk::ImageViewCreateInfo view{};
            view.image                           = image;
            view.viewType                        = vk::ImageViewType::e2D;
            view.format                          = swapchain_format_;
            view.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
            view.subresourceRange.levelCount     = 1;
            view.subresourceRange.layerCount     = 1;
            swapchain_views_.push_back(vk_device().createImageView(view));
        }
    }

    vk::ShaderModule create_shader(const unsigned char* bytes, size_t size)
    {
        vk::ShaderModuleCreateInfo info{};
        info.codeSize = size > 0 ? size - 1 : 0;
        info.pCode    = reinterpret_cast<const uint32_t*>(bytes);
        return vk_device().createShaderModule(info);
    }

    void create_pipeline()
    {
        vk::AttachmentDescription color{};
        color.format         = swapchain_format_;
        color.samples        = vk::SampleCountFlagBits::e1;
        color.loadOp         = vk::AttachmentLoadOp::eClear;
        color.storeOp        = vk::AttachmentStoreOp::eStore;
        color.stencilLoadOp  = vk::AttachmentLoadOp::eDontCare;
        color.stencilStoreOp = vk::AttachmentStoreOp::eDontCare;
        color.initialLayout  = vk::ImageLayout::eUndefined;
        color.finalLayout    = vk::ImageLayout::ePresentSrcKHR;

        vk::AttachmentReference color_ref{0, vk::ImageLayout::eColorAttachmentOptimal};
        vk::SubpassDescription  subpass{};
        subpass.pipelineBindPoint    = vk::PipelineBindPoint::eGraphics;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments    = &color_ref;

        vk::RenderPassCreateInfo rp{};
        rp.attachmentCount = 1;
        rp.pAttachments    = &color;
        rp.subpassCount    = 1;
        rp.pSubpasses      = &subpass;
        render_pass_       = vk_device().createRenderPass(rp);

        framebuffers_.clear();
        for (auto view : swapchain_views_) {
            vk::FramebufferCreateInfo fb{};
            fb.renderPass      = render_pass_;
            fb.attachmentCount = 1;
            fb.pAttachments    = &view;
            fb.width           = swapchain_extent_.width;
            fb.height          = swapchain_extent_.height;
            fb.layers          = 1;
            framebuffers_.push_back(vk_device().createFramebuffer(fb));
        }

        vk::DescriptorSetLayoutBinding binding{};
        binding.binding         = 0;
        binding.descriptorType  = vk::DescriptorType::eCombinedImageSampler;
        binding.descriptorCount = 1;
        binding.stageFlags      = vk::ShaderStageFlagBits::eFragment;
        vk::DescriptorSetLayoutCreateInfo set_info{};
        set_info.bindingCount = 1;
        set_info.pBindings    = &binding;
        set_layout_           = vk_device().createDescriptorSetLayout(set_info);

        vk::PushConstantRange push_range{};
        push_range.stageFlags = vk::ShaderStageFlagBits::eFragment;
        push_range.offset     = 0;
        push_range.size       = sizeof(screen_push_constants);

        vk::PipelineLayoutCreateInfo layout_info{};
        layout_info.setLayoutCount         = 1;
        layout_info.pSetLayouts            = &set_layout_;
        layout_info.pushConstantRangeCount = 1;
        layout_info.pPushConstantRanges    = &push_range;
        pipeline_layout_                   = vk_device().createPipelineLayout(layout_info);

        auto vert = create_shader(screen_vk_vertex, sizeof(screen_vk_vertex));
        auto frag = create_shader(screen_vk_fragment, sizeof(screen_vk_fragment));

        vk::PipelineShaderStageCreateInfo stages[2]{};
        stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
        stages[0].module = vert;
        stages[0].pName  = "main";
        stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
        stages[1].module = frag;
        stages[1].pName  = "main";

        vk::PipelineVertexInputStateCreateInfo vertex_input{};
        vk::PipelineInputAssemblyStateCreateInfo input_assembly{};
        input_assembly.topology = vk::PrimitiveTopology::eTriangleList;

        vk::Viewport viewport{0.0f,
                              0.0f,
                              static_cast<float>(swapchain_extent_.width),
                              static_cast<float>(swapchain_extent_.height),
                              0.0f,
                              1.0f};
        vk::Rect2D scissor{{0, 0}, swapchain_extent_};
        vk::PipelineViewportStateCreateInfo viewport_state{};
        viewport_state.viewportCount = 1;
        viewport_state.pViewports    = &viewport;
        viewport_state.scissorCount  = 1;
        viewport_state.pScissors     = &scissor;

        vk::DynamicState dynamic_states[] = {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        vk::PipelineDynamicStateCreateInfo dynamic_state{};
        dynamic_state.dynamicStateCount = 2;
        dynamic_state.pDynamicStates    = dynamic_states;

        vk::PipelineRasterizationStateCreateInfo raster{};
        raster.polygonMode = vk::PolygonMode::eFill;
        raster.cullMode    = vk::CullModeFlagBits::eNone;
        raster.frontFace   = vk::FrontFace::eCounterClockwise;
        raster.lineWidth   = 1.0f;

        vk::PipelineMultisampleStateCreateInfo multisample{};
        multisample.rasterizationSamples = vk::SampleCountFlagBits::e1;

        vk::PipelineColorBlendAttachmentState blend_attachment{};
        blend_attachment.colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        vk::PipelineColorBlendStateCreateInfo blend{};
        blend.attachmentCount = 1;
        blend.pAttachments    = &blend_attachment;

        vk::GraphicsPipelineCreateInfo pipeline_info{};
        pipeline_info.stageCount          = 2;
        pipeline_info.pStages             = stages;
        pipeline_info.pVertexInputState   = &vertex_input;
        pipeline_info.pInputAssemblyState = &input_assembly;
        pipeline_info.pViewportState      = &viewport_state;
        pipeline_info.pRasterizationState = &raster;
        pipeline_info.pMultisampleState   = &multisample;
        pipeline_info.pColorBlendState    = &blend;
        pipeline_info.pDynamicState       = &dynamic_state;
        pipeline_info.layout              = pipeline_layout_;
        pipeline_info.renderPass          = render_pass_;
        pipeline_                         = vk_device().createGraphicsPipeline(nullptr, pipeline_info).value;

        vk_device().destroyShaderModule(vert);
        vk_device().destroyShaderModule(frag);

        const bool nearest =
            config_.colour_space == vulkan_configuration::colour_spaces::datavideo_full ||
            config_.colour_space == vulkan_configuration::colour_spaces::datavideo_limited;
        vk::SamplerCreateInfo sampler_info{};
        sampler_info.magFilter    = nearest ? vk::Filter::eNearest : vk::Filter::eLinear;
        sampler_info.minFilter    = nearest ? vk::Filter::eNearest : vk::Filter::eLinear;
        sampler_info.addressModeU = vk::SamplerAddressMode::eClampToEdge;
        sampler_info.addressModeV = vk::SamplerAddressMode::eClampToEdge;
        sampler_info.addressModeW = vk::SamplerAddressMode::eClampToEdge;
        sampler_                  = vk_device().createSampler(sampler_info);

        vk::DescriptorPoolSize pool_size{vk::DescriptorType::eCombinedImageSampler, 1};
        vk::DescriptorPoolCreateInfo pool_info{};
        pool_info.maxSets       = 1;
        pool_info.poolSizeCount = 1;
        pool_info.pPoolSizes    = &pool_size;
        descriptor_pool_        = vk_device().createDescriptorPool(pool_info);

        vk::DescriptorSetAllocateInfo alloc{};
        alloc.descriptorPool     = descriptor_pool_;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts        = &set_layout_;
        descriptor_set_          = vk_device().allocateDescriptorSets(alloc).front();

        vk::CommandPoolCreateInfo cmd_pool{};
        cmd_pool.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
        cmd_pool.queueFamilyIndex = device_->queue()->family_index();
        command_pool_             = vk_device().createCommandPool(cmd_pool);
        vk::CommandBufferAllocateInfo cmd_alloc{};
        cmd_alloc.commandPool        = command_pool_;
        cmd_alloc.level              = vk::CommandBufferLevel::ePrimary;
        cmd_alloc.commandBufferCount = 1;
        command_buffer_              = vk_device().allocateCommandBuffers(cmd_alloc).front();
    }

    void create_sync()
    {
        image_available_ = vk_device().createSemaphore({});
        vk::FenceCreateInfo fence_info{};
        fence_info.flags = vk::FenceCreateFlagBits::eSignaled;
        in_flight_       = vk_device().createFence(fence_info);
    }

    std::pair<float, float> target_ratio() const
    {
        const float content_width =
            static_cast<float>(config_.sbs_key ? square_width_ * 2 : square_width_);
        const float window_width  = static_cast<float>(std::max(1u, swapchain_extent_.width));
        const float window_height = static_cast<float>(std::max(1u, swapchain_extent_.height));

        if (config_.stretch_mode == stretch::fill) {
            return {1.0f, 1.0f};
        }
        if (config_.stretch_mode == stretch::uniform) {
            float aspect = content_width / static_cast<float>(std::max(1, square_height_));
            float width  = std::min(1.0f, window_height * aspect / window_width);
            float height = (window_width * width) / (window_height * aspect);
            return {width, height};
        }
        if (config_.stretch_mode == stretch::uniform_to_fill) {
            float wr    = content_width / window_width;
            float hr    = static_cast<float>(square_height_) / window_height;
            float r_inv = 1.0f / std::min(wr, hr);
            return {wr * r_inv, hr * r_inv};
        }

        return {content_width / window_width, static_cast<float>(square_height_) / window_height};
    }

    void draw_region(float ndc_left, float ndc_right, float ratio_y, bool key_only)
    {
        const float window_width  = static_cast<float>(swapchain_extent_.width);
        const float window_height = static_cast<float>(swapchain_extent_.height);
        vk::Viewport viewport{(ndc_left + 1.0f) * 0.5f * window_width,
                              (1.0f - ratio_y) * 0.5f * window_height,
                              (ndc_right - ndc_left) * 0.5f * window_width,
                              ratio_y * window_height,
                              0.0f,
                              1.0f};
        if (viewport.width <= 0.0f || viewport.height <= 0.0f) {
            return;
        }

        screen_push_constants push{};
        push.key_only     = key_only ? 1 : 0;
        push.colour_space = static_cast<int>(config_.colour_space);
        push.window_width = static_cast<int>(swapchain_extent_.width);

        vk::Rect2D scissor{{0, 0}, swapchain_extent_};
        command_buffer_.setViewport(0, viewport);
        command_buffer_.setScissor(0, scissor);
        command_buffer_.pushConstants(
            pipeline_layout_, vk::ShaderStageFlagBits::eFragment, 0, sizeof(push), &push);
        command_buffer_.draw(3, 1, 0, 0);
    }

    std::shared_ptr<accelerator::vulkan::texture> resolve_texture(const core::const_frame& frame)
    {
        if (config_.gpu_texture) {
            return std::dynamic_pointer_cast<accelerator::vulkan::texture>(frame.texture());
        }

        const auto& pixels = frame.image_data(0);
        const auto& desc   = frame.pixel_format_desc();
        if (!pixels.data() || desc.planes.empty()) {
            return nullptr;
        }

        const auto& plane = desc.planes.front();
        host_texture_ =
            device_->transfer().copy_async(pixels, plane.width, plane.height, plane.stride, plane.depth).get();
        return host_texture_;
    }

    void tick()
    {
        if (!poll_window()) {
            return;
        }

        core::const_frame frame;
        while (!frame_buffer_.try_pop(frame) && is_running_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            if (!poll_window()) {
                return;
            }
        }
        if (!frame || !is_running_) {
            return;
        }

        auto window_size = window_.getSize();
        if (window_size.x == 0 || window_size.y == 0) {
            return;
        }
        if (window_size.x != swapchain_extent_.width || window_size.y != swapchain_extent_.height) {
            recreate_swapchain(false);
        }

        auto wait_result = static_cast<VkResult>(vk_device().waitForFences(in_flight_, true, UINT64_MAX));
        if (wait_result != VK_SUCCESS) {
            return;
        }
        in_flight_frame_ = frame;
        host_texture_.reset();

        auto texture = resolve_texture(frame);

        uint32_t image_index    = 0;
        auto     acquire_result = vk_device().acquireNextImageKHR(
            swapchain_, UINT64_MAX, image_available_, nullptr, &image_index);
        if (acquire_result == vk::Result::eErrorOutOfDateKHR) {
            recreate_swapchain(false);
            return;
        }
        if (acquire_result != vk::Result::eSuccess && acquire_result != vk::Result::eSuboptimalKHR) {
            return;
        }
        if (image_index >= render_finished_.size()) {
            recreate_swapchain(false);
            return;
        }
        vk_device().resetFences(in_flight_);

        if (texture) {
            vk::DescriptorImageInfo image_info{};
            image_info.sampler     = sampler_;
            image_info.imageView   = texture->view();
            image_info.imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            vk::WriteDescriptorSet write{};
            write.dstSet          = descriptor_set_;
            write.dstBinding      = 0;
            write.descriptorCount = 1;
            write.descriptorType  = vk::DescriptorType::eCombinedImageSampler;
            write.pImageInfo      = &image_info;
            vk_device().updateDescriptorSets(write, nullptr);
        }

        command_buffer_.reset();
        command_buffer_.begin(vk::CommandBufferBeginInfo{vk::CommandBufferUsageFlagBits::eOneTimeSubmit});

        vk::ClearValue clear{vk::ClearColorValue(std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f})};
        vk::RenderPassBeginInfo begin{};
        begin.renderPass        = render_pass_;
        begin.framebuffer       = framebuffers_[image_index];
        begin.renderArea.extent = swapchain_extent_;
        begin.clearValueCount   = 1;
        begin.pClearValues      = &clear;
        command_buffer_.beginRenderPass(begin, vk::SubpassContents::eInline);
        if (texture) {
            command_buffer_.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline_);
            command_buffer_.bindDescriptorSets(
                vk::PipelineBindPoint::eGraphics, pipeline_layout_, 0, descriptor_set_, nullptr);
            auto ratio = target_ratio();
            if (config_.sbs_key) {
                draw_region(-ratio.first, 0.0f, ratio.second, false);
                draw_region(0.0f, ratio.first, ratio.second, true);
            } else {
                draw_region(-ratio.first, ratio.first, ratio.second, config_.key_only);
            }
        }
        command_buffer_.endRenderPass();
        command_buffer_.end();

        vk::PipelineStageFlags wait_stage     = vk::PipelineStageFlagBits::eColorAttachmentOutput;
        vk::Semaphore          present_signal = render_finished_[image_index];
        vk::SubmitInfo         submit{};
        submit.waitSemaphoreCount   = 1;
        submit.pWaitSemaphores      = &image_available_;
        submit.pWaitDstStageMask    = &wait_stage;
        submit.commandBufferCount   = 1;
        submit.pCommandBuffers      = &command_buffer_;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores    = &present_signal;

        {
            auto lock = device_->queue()->scoped_lock();
            device_->queue()->vk_queue().submit(submit, in_flight_);

            vk::PresentInfoKHR present{};
            present.waitSemaphoreCount = 1;
            present.pWaitSemaphores    = &present_signal;
            present.swapchainCount     = 1;
            present.pSwapchains        = &swapchain_;
            present.pImageIndices      = &image_index;
            auto present_result        = device_->queue()->vk_queue().presentKHR(&present);
            if (present_result == vk::Result::eErrorOutOfDateKHR || present_result == vk::Result::eSuboptimalKHR) {
                recreate_swapchain(true);
                return;
            }
        }

        graph_->set_value("tick-time", tick_timer_.elapsed() * format_desc_.fps * 0.5);
        tick_timer_.restart();
    }

    void recreate_swapchain(bool queue_already_locked)
    {
        wait_device_idle(queue_already_locked);
        for (auto fb : framebuffers_) {
            vk_device().destroyFramebuffer(fb);
        }
        framebuffers_.clear();
        for (auto view : swapchain_views_) {
            vk_device().destroyImageView(view);
        }
        swapchain_views_.clear();
        destroy_present_semaphores();
        if (swapchain_) {
            vk_device().destroySwapchainKHR(swapchain_);
            swapchain_ = nullptr;
        }
        create_swapchain();
        for (auto view : swapchain_views_) {
            vk::FramebufferCreateInfo fb{};
            fb.renderPass      = render_pass_;
            fb.attachmentCount = 1;
            fb.pAttachments    = &view;
            fb.width           = swapchain_extent_.width;
            fb.height          = swapchain_extent_.height;
            fb.layers          = 1;
            framebuffers_.push_back(vk_device().createFramebuffer(fb));
        }
    }

    void destroy_vulkan()
    {
        if (!device_) {
            return;
        }
        wait_device_idle(false);
        if (in_flight_)
            vk_device().destroyFence(in_flight_);
        destroy_present_semaphores();
        if (image_available_)
            vk_device().destroySemaphore(image_available_);
        if (command_pool_)
            vk_device().destroyCommandPool(command_pool_);
        if (descriptor_pool_)
            vk_device().destroyDescriptorPool(descriptor_pool_);
        if (sampler_)
            vk_device().destroySampler(sampler_);
        if (pipeline_)
            vk_device().destroyPipeline(pipeline_);
        if (pipeline_layout_)
            vk_device().destroyPipelineLayout(pipeline_layout_);
        if (set_layout_)
            vk_device().destroyDescriptorSetLayout(set_layout_);
        for (auto fb : framebuffers_)
            vk_device().destroyFramebuffer(fb);
        if (render_pass_)
            vk_device().destroyRenderPass(render_pass_);
        for (auto view : swapchain_views_)
            vk_device().destroyImageView(view);
        if (swapchain_)
            vk_device().destroySwapchainKHR(swapchain_);
        if (surface_)
            device_->instance().destroySurfaceKHR(surface_);
    }
};

struct vulkan_screen_proxy : public core::frame_consumer
{
    vulkan_configuration                                      config_;
    std::shared_ptr<accelerator::vulkan::device>              device_;
    std::unique_ptr<vulkan_screen_consumer>                   consumer_;

  public:
    vulkan_screen_proxy(std::shared_ptr<accelerator::vulkan::device> device, vulkan_configuration config)
        : config_(std::move(config))
        , device_(std::move(device))
    {
    }

    void initialize(const core::video_format_desc& format_desc, const core::channel_info& channel_info, int) override
    {
        consumer_ = std::make_unique<vulkan_screen_consumer>(device_, config_, format_desc, channel_info.index);
    }

    std::future<bool> send(core::video_field field, core::const_frame frame) override
    {
        return consumer_->send(field, frame);
    }

    std::wstring print() const override { return consumer_ ? consumer_->print() : L"[screen_consumer]"; }
    std::wstring name() const override { return L"screen"; }
    bool         has_synchronization_clock() const override { return false; }
    bool         needs_host_frame() const override { return !config_.gpu_texture; }
    int          index() const override { return 600 + (config_.key_only ? 10 : 0) + config_.screen_index; }

    core::monitor::state state() const override
    {
        core::monitor::state state;
        state["screen/name"]          = config_.name;
        state["screen/index"]         = config_.screen_index;
        state["screen/key_only"]      = config_.key_only;
        state["screen/always_on_top"] = config_.always_on_top;
        return state;
    }
};

static void apply_option_conflicts(vulkan_configuration& config)
{
    if (config.sbs_key && config.key_only) {
        CASPAR_LOG(warning) << L" Key-only not supported with configuration of side-by-side fill and key. Ignored.";
        config.key_only = false;
    }

    if ((config.colour_space == vulkan_configuration::colour_spaces::datavideo_full ||
         config.colour_space == vulkan_configuration::colour_spaces::datavideo_limited) &&
        config.sbs_key) {
        CASPAR_LOG(warning) << L" Side-by-side fill and key not supported for DataVideo TC100/TC200. Ignored.";
        config.sbs_key = false;
    }

    if ((config.colour_space == vulkan_configuration::colour_spaces::datavideo_full ||
         config.colour_space == vulkan_configuration::colour_spaces::datavideo_limited) &&
        config.key_only) {
        CASPAR_LOG(warning) << L" Key only not supported for DataVideo TC100/TC200. Ignored.";
        config.key_only = false;
    }
}

static vulkan_configuration parse_params(const std::vector<std::wstring>& params)
{
    vulkan_configuration config;
    if (params.size() > 1) {
        try {
            config.screen_index = std::stoi(params.at(1));
        } catch (...) {
        }
    }
    config.windowed    = !contains_param(L"FULLSCREEN", params);
    config.gpu_texture = !contains_param(L"CPU", params);
    if (contains_param(L"GPU", params)) {
        config.gpu_texture = true;
    }
    config.key_only    = contains_param(L"KEY_ONLY", params);
    config.sbs_key     = contains_param(L"SBS_KEY", params);
    config.interactive = !contains_param(L"NON_INTERACTIVE", params);
    config.borderless  = contains_param(L"BORDERLESS", params);
    if (contains_param(L"NAME", params))
        config.name = get_param(L"NAME", params);
    if (contains_param(L"X", params))
        config.screen_x = get_param(L"X", params, 0);
    if (contains_param(L"Y", params))
        config.screen_y = get_param(L"Y", params, 0);
    if (contains_param(L"WIDTH", params))
        config.screen_width = get_param(L"WIDTH", params, 0);
    if (contains_param(L"HEIGHT", params))
        config.screen_height = get_param(L"HEIGHT", params, 0);
    if (contains_param(L"DELAY", params)) {
        config.delay = timespan{u8(get_param(L"DELAY", params, L""))};
    }
    apply_option_conflicts(config);
    return config;
}

spl::shared_ptr<core::frame_consumer>
create_vulkan_consumer(const std::shared_ptr<accelerator::vulkan::device>& device,
                       const std::vector<std::wstring>&                    params,
                       const core::video_format_repository&,
                       const std::vector<spl::shared_ptr<core::video_channel>>&,
                       const core::channel_info&)
{
    if (params.empty() || !boost::iequals(params.at(0), L"SCREEN")) {
        return core::frame_consumer::empty();
    }
    return spl::make_shared<vulkan_screen_proxy>(device, parse_params(params));
}

spl::shared_ptr<core::frame_consumer>
create_preconfigured_vulkan_consumer(const std::shared_ptr<accelerator::vulkan::device>& device,
                                     const boost::property_tree::wptree&                 ptree,
                                     const core::video_format_repository&,
                                     const std::vector<spl::shared_ptr<core::video_channel>>&,
                                     const core::channel_info&)
{
    vulkan_configuration config;
    config.name          = ptree.get(L"name", config.name);
    config.screen_index  = ptree.get(L"device", config.screen_index + 1) - 1;
    config.screen_x      = ptree.get(L"x", config.screen_x);
    config.screen_y      = ptree.get(L"y", config.screen_y);
    config.screen_width  = ptree.get(L"width", config.screen_width);
    config.screen_height = ptree.get(L"height", config.screen_height);
    config.windowed      = ptree.get(L"windowed", config.windowed);
    config.key_only      = ptree.get(L"key-only", config.key_only);
    config.sbs_key       = ptree.get(L"sbs-key", config.sbs_key);
    config.vsync         = ptree.get(L"vsync", config.vsync);
    config.interactive   = ptree.get(L"interactive", config.interactive);
    config.borderless    = ptree.get(L"borderless", config.borderless);
    config.always_on_top = ptree.get(L"always-on-top", config.always_on_top);
    config.gpu_texture   = ptree.get(L"gpu-texture", config.gpu_texture);

    auto colour_space_value = ptree.get(L"colour-space", L"RGB");
    config.colour_space     = vulkan_configuration::colour_spaces::RGB;
    if (colour_space_value == L"datavideo-full")
        config.colour_space = vulkan_configuration::colour_spaces::datavideo_full;
    else if (colour_space_value == L"datavideo-limited")
        config.colour_space = vulkan_configuration::colour_spaces::datavideo_limited;

    auto stretch_str = ptree.get(L"stretch", L"fill");
    if (stretch_str == L"none") {
        config.stretch_mode = stretch::none;
    } else if (stretch_str == L"uniform") {
        config.stretch_mode = stretch::uniform;
    } else if (stretch_str == L"uniform_to_fill") {
        config.stretch_mode = stretch::uniform_to_fill;
    }

    auto aspect_str = ptree.get(L"aspect-ratio", L"default");
    if (aspect_str == L"16:9") {
        config.aspect = vulkan_configuration::aspect_ratio::aspect_16_9;
    } else if (aspect_str == L"4:3") {
        config.aspect = vulkan_configuration::aspect_ratio::aspect_4_3;
    }

    config.delay = timespan{u8(ptree.get(L"delay", L"0"))};
    apply_option_conflicts(config);
    return spl::make_shared<vulkan_screen_proxy>(device, config);
}

}} // namespace caspar::screen
