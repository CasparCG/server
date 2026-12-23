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
#include "output.h"

#include "channel_info.h"
#include "frame_consumer.h"

#include "../frame/frame.h"
#include "../frame/pixel_format.h"

#include <common/bit_depth.h>
#include <common/diagnostics/graph.h>
#include <common/except.h>
#include <common/memory.h>

#include <chrono>
#include <map>
#include <optional>
#include <shared_mutex>
#include <thread>
#include <utility>
#include <vector>

namespace caspar { namespace core {

using time_point_t = decltype(std::chrono::high_resolution_clock::now());

struct output::impl
{
    monitor::state                      state_;
    spl::shared_ptr<diagnostics::graph> graph_;
    const channel_info                  channel_info_;
    video_format_desc                   format_desc_;

    std::mutex                                     consumers_mutex_;
    std::shared_mutex                              delivery_mutex_;
    std::map<int, spl::shared_ptr<frame_consumer>> consumers_;

    std::optional<time_point_t> time_;

    std::map<int, spl::shared_ptr<frame_consumer>>     active_consumers_;
    std::vector<std::pair<int, std::future<bool>>>     pending_futures_;
    bool                                               frame_open_ = false;

  public:
    impl(const spl::shared_ptr<diagnostics::graph>& graph,
         const video_format_desc&                   format_desc,
         const core::channel_info&                  channel_info)
        : graph_(graph)
        , channel_info_(channel_info)
        , format_desc_(format_desc)
    {
    }

    void add(int index, spl::shared_ptr<frame_consumer> consumer)
    {
        std::unique_lock<std::shared_mutex> delivery_lock(delivery_mutex_);
        remove_locked(index);

        consumer->initialize(format_desc_, channel_info_, index);

        std::lock_guard<std::mutex> lock(consumers_mutex_);
        consumers_.emplace(index, std::move(consumer));
    }

    void add(const spl::shared_ptr<frame_consumer>& consumer) { add(consumer->index(), consumer); }

    bool remove_locked(int index)
    {
        std::lock_guard<std::mutex> lock(consumers_mutex_);
        auto                        count = consumers_.erase(index);
        return count > 0;
    }

    bool remove(int index)
    {
        std::unique_lock<std::shared_mutex> delivery_lock(delivery_mutex_);
        return remove_locked(index);
    }

    bool remove(const spl::shared_ptr<frame_consumer>& consumer) { return remove(consumer->index()); }

    std::future<bool> call(int index, const std::vector<std::wstring>& params)
    {
        std::lock_guard<std::mutex> lock(consumers_mutex_);
        auto                        it = consumers_.find(index);
        if (it != consumers_.end()) {
            try {
                return it->second->call(params);
            } catch (...) {
                CASPAR_LOG_CURRENT_EXCEPTION();
            }
        } else {
            CASPAR_LOG(warning) << print() << L" No consumer found for index " << index << L".";
        }
        return caspar::make_ready_future(false);
    }

    size_t consumer_count()
    {
        std::lock_guard<std::mutex> lock(consumers_mutex_);
        return consumers_.size();
    }

    bool needs_host_frame()
    {
        std::lock_guard<std::mutex> lock(consumers_mutex_);
        for (auto& [index, consumer] : consumers_) {
            if (consumer->needs_host_frame())
                return true;
        }
        return false;
    }

    bool host_consumer_needs_sync()
    {
        std::lock_guard<std::mutex> lock(consumers_mutex_);
        for (auto& [index, consumer] : consumers_) {
            if (consumer->needs_host_frame() && consumer->has_synchronization_clock())
                return true;
        }
        return false;
    }

    static bool has_host_pixels(const const_frame& frame)
    {
        return frame && !frame.pixel_format_desc().planes.empty() && frame.image_data(0).data();
    }

    void deliver_host_frames(const const_frame& input_frame1, const const_frame& input_frame2)
    {
        std::shared_lock<std::shared_mutex> delivery_lock(delivery_mutex_);

        if (!has_host_pixels(input_frame1)) {
            return;
        }

        std::map<int, spl::shared_ptr<frame_consumer>> consumers;
        {
            std::lock_guard<std::mutex> lock(consumers_mutex_);
            consumers = consumers_;
        }

        auto send_field = [&](core::video_field field, const core::const_frame& frame) {
            std::vector<std::pair<int, std::future<bool>>> futures;
            for (auto it = consumers.begin(); it != consumers.end();) {
                if (!it->second->needs_host_frame()) {
                    ++it;
                    continue;
                }
                try {
                    futures.emplace_back(it->first, it->second->send(field, frame));
                    ++it;
                } catch (...) {
                    CASPAR_LOG_CURRENT_EXCEPTION();
                    auto index = it->first;
                    it         = consumers.erase(it);
                    std::lock_guard<std::mutex> lock(consumers_mutex_);
                    consumers_.erase(index);
                }
            }
            for (auto& pending : futures) {
                try {
                    if (!pending.second.get()) {
                        consumers.erase(pending.first);
                        std::lock_guard<std::mutex> lock(consumers_mutex_);
                        consumers_.erase(pending.first);
                    }
                } catch (...) {
                    CASPAR_LOG_CURRENT_EXCEPTION();
                    consumers.erase(pending.first);
                    std::lock_guard<std::mutex> lock(consumers_mutex_);
                    consumers_.erase(pending.first);
                }
            }
        };

        if (format_desc_.field_count == 2) {
            if (!has_host_pixels(input_frame2)) {
                return;
            }
            send_field(core::video_field::a, input_frame1);
            send_field(core::video_field::b, input_frame2);
        } else {
            send_field(core::video_field::progressive, input_frame1);
        }
    }

    bool prepare_frame(const const_frame& input_frame1, const const_frame& input_frame2, const core::video_format_desc& format_desc)
    {
        if (format_desc_ != format_desc) {
            std::lock_guard<std::mutex> lock(consumers_mutex_);
            for (auto it = consumers_.begin(); it != consumers_.end();) {
                try {
                    it->second->initialize(format_desc, channel_info_, it->first);
                    ++it;
                } catch (...) {
                    CASPAR_LOG_CURRENT_EXCEPTION();
                    it = consumers_.erase(it);
                }
            }
            format_desc_ = format_desc;
            time_        = {};
            return false;
        }

        // If no frame is provided, this should only happen when the channel has no consumers.
        // Take a shortcut and perform the sleep to let the channel tick correctly.
        if (!input_frame1) {
            if (!time_) {
                time_ = std::chrono::high_resolution_clock::now();
            } else {
                std::this_thread::sleep_until(*time_);
            }
            time_ = *time_ + std::chrono::microseconds(static_cast<int>(1e6 / format_desc_.hz));

            // The state is otherwise only rebuilt below, so without this the last removed consumer
            // would keep being reported in INFO / OSC.
            state_ = {};
            return false;
        }

        const auto bytesPerComponent1 =
            input_frame1.pixel_format_desc().planes.at(0).depth == common::bit_depth::bit8 ? 1 : 2;
        if (input_frame1.size() != format_desc_.size * bytesPerComponent1) {
            CASPAR_LOG(warning) << print() << L" Invalid input frame size.";
            return false;
        }

        if (input_frame2) {
            const auto bytesPerComponent2 =
                input_frame2.pixel_format_desc().planes.at(0).depth == common::bit_depth::bit8 ? 1 : 2;

            if (input_frame2.size() != format_desc_.size * bytesPerComponent2) {
                CASPAR_LOG(warning) << print() << L" Invalid input frame size.";
                return false;
            }
        }

        return true;
    }

    void send_to_consumers(core::video_field field, const core::const_frame& frame, bool host_phase)
    {
        for (auto it = active_consumers_.begin(); it != active_consumers_.end();) {
            const bool needs_host = it->second->needs_host_frame();
            if (needs_host != host_phase) {
                ++it;
                continue;
            }
            if (host_phase && !has_host_pixels(frame)) {
                ++it;
                continue;
            }
            try {
                pending_futures_.emplace_back(it->first, it->second->send(field, frame));
                ++it;
            } catch (...) {
                CASPAR_LOG_CURRENT_EXCEPTION();
                auto index = it->first;
                it         = active_consumers_.erase(it);

                std::lock_guard<std::mutex> lock(consumers_mutex_);
                consumers_.erase(index);
            }
        }
    }

    void wait_pending_sends()
    {
        for (auto& p : pending_futures_) {
            try {
                if (!p.second.get()) {
                    active_consumers_.erase(p.first);

                    std::lock_guard<std::mutex> lock(consumers_mutex_);
                    consumers_.erase(p.first);
                }
            } catch (...) {
                CASPAR_LOG_CURRENT_EXCEPTION();
                active_consumers_.erase(p.first);

                std::lock_guard<std::mutex> lock(consumers_mutex_);
                consumers_.erase(p.first);
            }
        }
        pending_futures_.clear();
    }

    void send_frames(const const_frame& input_frame1, const const_frame& input_frame2, bool host_phase)
    {
        if (format_desc_.field_count == 2) {
            send_to_consumers(core::video_field::a, input_frame1, host_phase);
            wait_pending_sends();
            send_to_consumers(core::video_field::b, input_frame2, host_phase);
            wait_pending_sends();
        } else {
            send_to_consumers(core::video_field::progressive, input_frame1, host_phase);
        }
    }

    bool begin_frame(const const_frame&             input_frame1,
                     const const_frame&             input_frame2,
                     const core::video_format_desc& format_desc)
    {
        pending_futures_.clear();
        active_consumers_.clear();
        frame_open_ = false;

        bool format_changed = false;
        {
            std::shared_lock<std::shared_mutex> shared_lock(delivery_mutex_);
            format_changed = format_desc_ != format_desc;
            if (!format_changed) {
                if (!prepare_frame(input_frame1, input_frame2, format_desc)) {
                    return false;
                }

                {
                    std::lock_guard<std::mutex> lock(consumers_mutex_);
                    active_consumers_ = consumers_;
                }

                send_frames(input_frame1, input_frame2, false);
                frame_open_ = true;
                return true;
            }
        }

        std::unique_lock<std::shared_mutex> exclusive_lock(delivery_mutex_);
        prepare_frame(input_frame1, input_frame2, format_desc);
        return false;
    }

    void send_host_frames(const const_frame& input_frame1, const const_frame& input_frame2)
    {
        std::shared_lock<std::shared_mutex> delivery_lock(delivery_mutex_);
        if (!frame_open_ || !has_host_pixels(input_frame1)) {
            return;
        }

        send_frames(input_frame1, input_frame2, true);
    }

    void finish_frame()
    {
        if (!frame_open_) {
            return;
        }

        wait_pending_sends();

        monitor::state state;
        bool           needs_sync = true;
        {
            std::lock_guard<std::mutex> lock(consumers_mutex_);
            for (auto& p : active_consumers_) {
                auto current = consumers_.find(p.first);
                if (current == consumers_.end() || current->second != p.second) {
                    continue;
                }
                state["port"][p.first]             = p.second->state();
                state["port"][p.first]["consumer"] = p.second->name();
                if (p.second->has_synchronization_clock()) {
                    needs_sync = false;
                }
            }
        }
        state_ = std::move(state);

        if (needs_sync) {
            if (!time_) {
                time_ = std::chrono::high_resolution_clock::now();
            } else {
                std::this_thread::sleep_until(*time_);
            }
            time_ = *time_ + std::chrono::microseconds(static_cast<int>(1e6 / format_desc_.hz));
        } else {
            time_.reset();
        }

        active_consumers_.clear();
        frame_open_ = false;
    }

    void operator()(const const_frame&             input_frame1,
                    const const_frame&             input_frame2,
                    const core::video_format_desc& format_desc)
    {
        begin_frame(input_frame1, input_frame2, format_desc);
        send_host_frames(input_frame1, input_frame2);
        finish_frame();
    }

    std::wstring print() const { return L"output[" + std::to_wstring(channel_info_.index) + L"]"; }
};

output::output(const spl::shared_ptr<diagnostics::graph>& graph,
               const video_format_desc&                   format_desc,
               const core::channel_info&                  channel_info)
    : impl_(new impl(graph, format_desc, channel_info))
{
}
output::~output() {}
void output::add(int index, const spl::shared_ptr<frame_consumer>& consumer) { impl_->add(index, consumer); }
void output::add(const spl::shared_ptr<frame_consumer>& consumer) { impl_->add(consumer); }
bool output::remove(int index) { return impl_->remove(index); }
bool output::remove(const spl::shared_ptr<frame_consumer>& consumer) { return impl_->remove(consumer); }
std::future<bool> output::call(int index, const std::vector<std::wstring>& params)
{
    return impl_->call(index, params);
}
size_t output::consumer_count() const { return impl_->consumer_count(); }
bool   output::needs_host_frame() const { return impl_->needs_host_frame(); }
bool   output::host_consumer_needs_sync() const { return impl_->host_consumer_needs_sync(); }
void   output::operator()(const const_frame& frame, const const_frame& frame2, const video_format_desc& format_desc)
{
    (*impl_)(frame, frame2, format_desc);
}
bool output::begin_frame(const const_frame& frame, const const_frame& frame2, const video_format_desc& format_desc)
{
    return impl_->begin_frame(frame, frame2, format_desc);
}
void output::send_host_frames(const const_frame& frame, const const_frame& frame2)
{
    impl_->send_host_frames(frame, frame2);
}
void output::deliver_host_frames(const const_frame& frame, const const_frame& frame2)
{
    impl_->deliver_host_frames(frame, frame2);
}
void                 output::finish_frame() { impl_->finish_frame(); }
core::monitor::state output::state() const { return impl_->state_; }
}} // namespace caspar::core
