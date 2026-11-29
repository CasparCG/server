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

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>

namespace caspar::core {

// Timing published by the output that carries a channel's picture, so that other outputs of the
// same channel (for example an audio card) can align themselves with the picture as it actually
// leaves the machine, rather than with their own buffering.
//
// One instance is shared by every consumer of a channel through channel_info. Only one output
// publishes, through an output_timeline_publisher. Readers check video_delay_updates to tell
// whether anything is publishing.
struct output_timeline
{
    // Delay from the moment the most recently scheduled frame was handed to the output to the
    // moment it is displayed, in nanoseconds of the steady clock.
    std::atomic<double>        video_delay_ns{0.0};
    std::atomic<std::uint64_t> video_delay_updates{0};

    // Frames the publishing output reported as displayed late or dropped.
    std::atomic<std::uint64_t> late_frames{0};
    std::atomic<std::uint64_t> dropped_frames{0};

  private:
    friend class output_timeline_publisher;

    static constexpr std::uint64_t no_publisher = 0;
    std::atomic<std::uint64_t>     publisher_{no_publisher};
};

// An output's right to publish to a channel's output_timeline.
//
// Each instance has its own token, so a release only clears a claim that instance still holds.
// The claim is taken on first use rather than on construction: when an output replaces another
// on the same channel, the old one may be destroyed later on another thread, and the new one
// then takes over on the first frame after the old one has released. The destructor releases,
// which also covers an owner whose constructor throws after this member was built.
class output_timeline_publisher
{
  public:
    explicit output_timeline_publisher(std::shared_ptr<output_timeline> timeline)
        : timeline_(std::move(timeline))
        , token_(next_token())
    {
    }

    ~output_timeline_publisher()
    {
        if (timeline_) {
            auto expected = token_;
            timeline_->publisher_.compare_exchange_strong(expected, output_timeline::no_publisher);
        }
    }

    output_timeline_publisher(const output_timeline_publisher&)            = delete;
    output_timeline_publisher& operator=(const output_timeline_publisher&) = delete;

    // Returns the timeline if this instance publishes to it, claiming it first when nothing else
    // does; otherwise nullptr.
    output_timeline* acquire()
    {
        if (!timeline_) {
            return nullptr;
        }
        auto expected = output_timeline::no_publisher;
        if (timeline_->publisher_.compare_exchange_strong(expected, token_) || expected == token_) {
            return timeline_.get();
        }
        return nullptr;
    }

  private:
    static std::uint64_t next_token()
    {
        static std::atomic<std::uint64_t> next{output_timeline::no_publisher + 1};
        return next.fetch_add(1);
    }

    const std::shared_ptr<output_timeline> timeline_;
    const std::uint64_t                    token_;
};

// The steady-clock timestamp used for handover times, in nanoseconds.
inline std::int64_t output_timeline_now_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Handover-to-display delay of one frame: the time it has already spent queued since handover,
// plus how far ahead of the card's current playback position its display slot is. display_time
// and stream_time are in the card's own time base (time_scale units per second).
inline double handover_to_display_ns(std::int64_t now_ns,
                                     std::int64_t handed_over_ns,
                                     std::int64_t display_time,
                                     std::int64_t stream_time,
                                     std::int64_t time_scale)
{
    const auto queued_ns = static_cast<double>(now_ns - handed_over_ns);
    const auto ahead_ns  = static_cast<double>(display_time - stream_time) * 1e9 / static_cast<double>(time_scale);
    return queued_ns + ahead_ns;
}

} // namespace caspar::core
