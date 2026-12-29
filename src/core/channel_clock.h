/*
 * Copyright 2026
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
 * Author: Jon Franklin
 */

#pragma once

#include <boost/rational.hpp>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace caspar::core {

// Counts the ticks of a channel, so that other channels can follow it
class channel_clock final
{
  public:
    explicit channel_clock(int index);

    void tick(const boost::rational<int>& rate);

    // The channel is being destroyed
    void stop();

  private:
    friend class clock_follower;

    const int               index_;
    std::mutex              mutex_;
    std::condition_variable cond_;
    boost::rational<int>    rate_;
    std::uint64_t           ticks_   = 0;
    bool                    stopped_ = false;
};

// Ticks a channel from the clock of another channel. Only for use by the thread of the following channel
class clock_follower final
{
  public:
    clock_follower(int index, std::shared_ptr<channel_clock> leader);

    // Wait for the next tick of the leader. Returns false if the channel should use its own timer for this tick
    bool wait(const boost::rational<int>& rate);

    // Something else has been ticking the channel, so line up with the leader again
    void reset();

  private:
    std::wstring print() const;

    const int                            index_;
    const std::shared_ptr<channel_clock> leader_;
    boost::rational<int>                 ratio_;             // ticks of the leader per tick of this channel
    std::uint64_t                        position_      = 0; // tick of the leader to run on next, 0 if not yet known
    std::uint64_t                        stalled_ticks_ = 0;
    int                                  stall_frames_  = 0; // own frames since the pace of the leader was checked
    std::uint64_t                        last_ticks_    = 0;
    int                                  idle_frames_   = 0; // own frames in a row without a tick of the leader
    bool                                 stalled_       = false;
};

} // namespace caspar::core
