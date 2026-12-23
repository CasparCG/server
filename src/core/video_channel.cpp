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

#include "StdAfx.h"

#include "common/os/thread.h"
#include "video_channel.h"

#include "video_format.h"

#include "consumer/channel_info.h"
#include "consumer/output.h"
#include "frame/draw_frame.h"
#include "frame/frame.h"
#include "frame/frame_factory.h"
#include "mixer/mixer.h"
#include "producer/stage.h"

#include <common/diagnostics/graph.h>
#include <common/executor.h>
#include <common/future.h>
#include <common/timer.h>

#include <core/diagnostics/call_context.h>
#include <core/mixer/image/image_mixer.h>

#include <condition_variable>
#include <future>
#include <mutex>
#include <queue>
#include <string>
#include <unordered_map>
#include <utility>

namespace caspar { namespace core {

bool operator<(const route_id& a, const route_id& b) { return a.mode + (a.index << 2) < b.mode + (b.index << 2); }

struct video_channel::impl final
{
    monitor::state     state_;
    mutable std::mutex state_mutex_;

    const channel_info channel_info_;

    const spl::shared_ptr<caspar::diagnostics::graph> graph_ = [](int index) {
        core::diagnostics::scoped_call_context save;
        core::diagnostics::call_context::for_thread().video_channel = index;
        return spl::make_shared<caspar::diagnostics::graph>();
    }(channel_info_.index);

    caspar::core::output         output_;
    spl::shared_ptr<image_mixer> image_mixer_;
    caspar::core::mixer          mixer_;
    std::shared_ptr<core::stage> stage_;

    uint64_t frame_counter_ = 0;

    struct host_job
    {
        const_frame                            frame;
        const_frame                            frame2;
        std::future<array<const std::uint8_t>> host;
        std::future<array<const std::uint8_t>> host2;
    };

    std::mutex              host_mutex_;
    std::condition_variable host_cond_;
    std::queue<host_job>    host_queue_;
    std::queue<host_job>    host_discard_;
    std::atomic<bool>       host_abort_{false};
    int                     host_pending_ = 0;
    std::thread             host_thread_;
    std::thread             host_cleanup_thread_;

    std::function<void(core::monitor::state)> tick_;

    std::map<route_id, std::weak_ptr<core::route>> routes_;
    std::mutex                                     routes_mutex_;

    std::atomic<bool> abort_request_{false};
    std::thread       thread_;

    std::function<void(int, const layer_frame&)> routesCb = [&](int layer, const layer_frame& layer_frame) {
        std::lock_guard<std::mutex> lock(routes_mutex_);
        for (auto& r : routes_) {
            // if this layer is the source for this route, push the frame to the route producers
            if (layer == r.first.index) {
                auto route = r.second.lock();
                if (!route)
                    continue;

                if (r.first.index == -1) {
                    route->signal(layer_frame.foreground1, layer_frame.foreground2);
                } else if (r.first.mode == route_mode::background ||
                           (r.first.mode == route_mode::next && layer_frame.has_background)) {
                    route->signal(draw_frame::pop(layer_frame.background1), draw_frame::pop(layer_frame.background2));
                } else {
                    route->signal(draw_frame::pop(layer_frame.foreground1), draw_frame::pop(layer_frame.foreground2));
                }
            }
        }
    };

  public:
    impl(int                                       index,
         const core::video_format_desc&            format_desc,
         color_space                               default_color_space,
         std::unique_ptr<image_mixer>              image_mixer,
         std::function<void(core::monitor::state)> tick)
        : channel_info_(index, image_mixer->depth(), default_color_space)
        , output_(graph_, format_desc, channel_info_)
        , image_mixer_(std::move(image_mixer))
        , mixer_(index, graph_, image_mixer_)
        , stage_(std::make_shared<core::stage>(index, graph_, format_desc))
        , tick_(std::move(tick))
    {
        graph_->set_color("produce-time", caspar::diagnostics::color(0.0f, 1.0f, 0.0f));
        graph_->set_color("mix-time", caspar::diagnostics::color(1.0f, 0.0f, 0.9f, 0.8f));
        graph_->set_color("consume-time", caspar::diagnostics::color(1.0f, 0.4f, 0.0f, 0.8f));
        graph_->set_color("frame-time", caspar::diagnostics::color(1.0f, 0.4f, 0.4f, 0.8f));
        graph_->set_color("osc-time", caspar::diagnostics::color(0.3f, 0.4f, 0.0f, 0.8f));
        graph_->set_text(print());
        caspar::diagnostics::register_graph(graph_);

        host_cleanup_thread_ = std::thread([this] {
            set_thread_name(L"channel-host-clean-" + std::to_wstring(channel_info_.index));
            while (true) {
                host_job job;
                {
                    std::unique_lock<std::mutex> lock(host_mutex_);
                    host_cond_.wait(lock, [&] { return host_abort_ || !host_discard_.empty(); });
                    if (host_discard_.empty()) {
                        break;
                    }
                    job = std::move(host_discard_.front());
                    host_discard_.pop();
                }
                host_cond_.notify_all();

                try {
                    job.host.get();
                    job.host2.get();
                } catch (...) {
                    CASPAR_LOG_CURRENT_EXCEPTION();
                }
            }
        });

        host_thread_ = std::thread([this] {
            set_thread_name(L"channel-host-" + std::to_wstring(channel_info_.index));
            while (true) {
                host_job job;
                {
                    std::unique_lock<std::mutex> lock(host_mutex_);
                    host_cond_.wait(lock, [&] { return host_abort_ || !host_queue_.empty(); });
                    if (host_queue_.empty()) {
                        break;
                    }
                    job = std::move(host_queue_.front());
                    host_queue_.pop();
                }
                host_cond_.notify_all();

                try {
                    auto frame  = mixer::attach_host_bytes(std::move(job.frame), job.host.get());
                    auto frame2 = mixer::attach_host_bytes(std::move(job.frame2), job.host2.get());
                    output_.deliver_host_frames(frame, frame2);
                } catch (...) {
                    CASPAR_LOG_CURRENT_EXCEPTION();
                }

                {
                    std::lock_guard<std::mutex> lock(host_mutex_);
                    --host_pending_;
                }
                host_cond_.notify_all();
            }
        });

        CASPAR_LOG(info) << print() << " Successfully Initialized.";

        thread_ = std::thread([this] {
            set_thread_realtime_priority();
            set_thread_name(L"channel-" + std::to_wstring(channel_info_.index));

            while (!abort_request_) {
                try {
                    graph_->set_text(print());

                    frame_counter_ += 1;

                    caspar::timer frame_timer;

                    // Determine all layers that need a frame from the background producer
                    std::vector<int> background_routes = {};
                    {
                        std::lock_guard<std::mutex> lock(routes_mutex_);

                        for (auto& r : routes_) {
                            // Ensure pointer is still valid
                            if (!r.second.lock())
                                continue;

                            if (r.first.mode != route_mode::foreground) {
                                background_routes.push_back(r.first.index);
                            }
                        }
                    }

                    // Produce
                    caspar::timer produce_timer;
                    auto          stage_frames = (*stage_)(frame_counter_, background_routes, routesCb);
                    graph_->set_value("produce-time", produce_timer.elapsed() * stage_frames.format_desc.hz * 0.5);

                    // This is a little race prone, but at worst a new consumer will start with a frame of black
                    bool has_consumers   = output_.consumer_count() > 0;
                    bool need_host_frame = output_.needs_host_frame();

                    // Mix
                    caspar::timer mix_timer;
                    auto          mixed_frame  = has_consumers ? mixer_(stage_frames.frames,
                                                              stage_frames.format_desc,
                                                              stage_frames.nb_samples,
                                                              need_host_frame)
                                                               : const_frame{};
                    auto          mixed_frame2 = has_consumers && stage_frames.format_desc.field_count == 2
                                                     ? mixer_(stage_frames.frames2,
                                                     stage_frames.format_desc,
                                                     stage_frames.nb_samples,
                                                     need_host_frame)
                                                     : const_frame{};
                    graph_->set_value("mix-time", mix_timer.elapsed() * stage_frames.format_desc.hz * 0.5);

                    // Consume
                    caspar::timer consume_timer;
                    // Screen and system-audio get the current frame immediately.
                    const bool frame_accepted =
                        output_.begin_frame(mixed_frame, mixed_frame2, stage_frames.format_desc);
                    if (mixed_frame || mixed_frame2) {
                        host_job job;
                        job.frame  = mixed_frame;
                        job.frame2 = mixed_frame2;
                        job.host   = mixed_frame ? mixer_.take_host_future()
                                                 : make_ready_future(array<const std::uint8_t>());
                        job.host2  = mixed_frame2 ? mixer_.take_host_future()
                                                  : make_ready_future(array<const std::uint8_t>());
                        constexpr std::size_t max_host_jobs = 4;
                        auto discard_job = [&](host_job discarded) {
                            std::unique_lock<std::mutex> lock(host_mutex_);
                            host_cond_.wait(lock, [&] {
                                return host_abort_ || host_discard_.size() < max_host_jobs;
                            });
                            host_discard_.push(std::move(discarded));
                            lock.unlock();
                            host_cond_.notify_all();
                        };

                        if (frame_accepted && mixed_frame && need_host_frame) {
                            const bool wait_for_host = output_.host_consumer_needs_sync();
                            if (wait_for_host) {
                                std::unique_lock<std::mutex> lock(host_mutex_);
                                host_cond_.wait(lock, [&] {
                                    return host_abort_ || host_queue_.size() < max_host_jobs;
                                });
                                host_queue_.push(std::move(job));
                                ++host_pending_;
                                lock.unlock();
                                host_cond_.notify_all();
                                lock.lock();
                                host_cond_.wait(lock, [&] { return host_pending_ == 0; });
                            } else {
                                host_job dropped;
                                bool     drop = false;
                                {
                                    std::unique_lock<std::mutex> lock(host_mutex_);
                                    if (host_queue_.size() >= max_host_jobs) {
                                        dropped = std::move(host_queue_.front());
                                        host_queue_.pop();
                                        --host_pending_;
                                        drop = true;
                                    }
                                    host_queue_.push(std::move(job));
                                    ++host_pending_;
                                }
                                if (drop) {
                                    CASPAR_LOG(warning) << print() << " Dropped a delayed host frame.";
                                    discard_job(std::move(dropped));
                                }
                                host_cond_.notify_all();
                            }
                        } else {
                            discard_job(std::move(job));
                        }
                    }
                    output_.finish_frame();
                    graph_->set_value("consume-time", consume_timer.elapsed() * stage_frames.format_desc.hz * 0.5);

                    graph_->set_value("frame-time", frame_timer.elapsed() * stage_frames.format_desc.hz * 0.5);

                    monitor::state state = {};
                    state["stage"]       = stage_->state();
                    state["mixer"]       = mixer_.state();
                    state["output"]      = output_.state();
                    state["framerate"]   = {stage_frames.format_desc.framerate.numerator() *
                                                stage_frames.format_desc.field_count,
                                            stage_frames.format_desc.framerate.denominator()};
                    state["format"]      = stage_frames.format_desc.name;
                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        state_ = state;
                    }

                    caspar::timer osc_timer;
                    tick_(state);
                    graph_->set_value("osc-time", osc_timer.elapsed() * stage_frames.format_desc.hz * 0.5);
                } catch (...) {
                    CASPAR_LOG_CURRENT_EXCEPTION();
                }
            }
        });
    }

    ~impl()
    {
        CASPAR_LOG(info) << print() << " Uninitializing.";
        abort_request_ = true;
        thread_.join();
        {
            std::lock_guard<std::mutex> lock(host_mutex_);
            host_abort_ = true;
        }
        host_cond_.notify_all();
        if (host_thread_.joinable()) {
            host_thread_.join();
        }
        if (host_cleanup_thread_.joinable()) {
            host_cleanup_thread_.join();
        }
    }

    std::shared_ptr<core::route> route(int index = -1, route_mode mode = route_mode::foreground)
    {
        std::lock_guard<std::mutex> lock(routes_mutex_);

        route_id id = {};
        id.index    = index;
        id.mode     = mode;

        auto route = routes_[id].lock();
        if (!route) {
            route              = std::make_shared<core::route>();
            route->format_desc = stage_->video_format_desc(); // TODO this needs updating whenever the videomode changes
            route->name        = std::to_wstring(channel_info_.index);
            if (index != -1) {
                route->name += L"/" + std::to_wstring(index);
            }
            if (mode == route_mode::background) {
                route->name += L"/background";
            } else if (mode == route_mode::next) {
                route->name += L"/next";
            }
            routes_[id] = route;
        }

        return route;
    }

    std::wstring print() const
    {
        return L"video_channel[" + std::to_wstring(channel_info_.index) + L"|" + stage_->video_format_desc().name +
               L"]";
    }

    int index() const { return channel_info_.index; }

    channel_info get_consumer_channel_info() const { return channel_info_; }
};

video_channel::video_channel(int                                       index,
                             const core::video_format_desc&            format_desc,
                             color_space                               default_color_space,
                             std::unique_ptr<image_mixer>              image_mixer,
                             std::function<void(core::monitor::state)> tick)
    : impl_(new impl(index, format_desc, default_color_space, std::move(image_mixer), std::move(tick)))
{
}
video_channel::~video_channel() {}
const std::shared_ptr<core::stage>& video_channel::stage() const { return impl_->stage_; }
std::shared_ptr<core::stage>&       video_channel::stage() { return impl_->stage_; }
const mixer&                        video_channel::mixer() const { return impl_->mixer_; }
mixer&                              video_channel::mixer() { return impl_->mixer_; }
const output&                       video_channel::output() const { return impl_->output_; }
output&                             video_channel::output() { return impl_->output_; }
spl::shared_ptr<frame_factory>      video_channel::frame_factory() { return impl_->image_mixer_; }
int                                 video_channel::index() const { return impl_->index(); }
channel_info         video_channel::get_consumer_channel_info() const { return impl_->get_consumer_channel_info(); };
core::monitor::state video_channel::state() const
{
    std::lock_guard<std::mutex> lock(impl_->state_mutex_);
    return impl_->state_;
}

std::shared_ptr<route> video_channel::route(int index, route_mode mode) { return impl_->route(index, mode); }

}} // namespace caspar::core
