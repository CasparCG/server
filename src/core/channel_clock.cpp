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

#include "channel_clock.h"

#include <common/log.h>

#include <algorithm>
#include <chrono>
#include <utility>

namespace caspar::core {

channel_clock::channel_clock(int index)
    : index_(index)
{
}

void channel_clock::tick(const boost::rational<int>& rate)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        rate_ = rate;
        ++ticks_;
    }
    cond_.notify_all();
}

void channel_clock::stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
    }
    cond_.notify_all();
}

clock_follower::clock_follower(int index, std::shared_ptr<channel_clock> leader)
    : index_(index)
    , leader_(std::move(leader))
{
}

bool clock_follower::wait(const boost::rational<int>& rate)
{
    std::unique_lock<std::mutex> lock(leader_->mutex_);

    if (leader_->stopped_)
        return false;

    // The rate of the leader is not known until its first tick
    const auto ratio   = leader_->ticks_ == 0 ? boost::rational<int>(1) : leader_->rate_ / rate;
    const auto changed = ratio != ratio_;
    if (changed) {
        ratio_    = ratio;
        position_ = 0;
    }
    if (ratio.denominator() != 1) {
        lock.unlock(); // the leader must never have to wait for the logging
        if (changed)
            CASPAR_LOG(warning) << print() << L" unable to clock different framerates. Using its own timer.";
        return false;
    }

    const auto step    = static_cast<std::uint64_t>(ratio.numerator());
    const auto current = leader_->ticks_ - leader_->ticks_ % step;

    if (stalled_) {
        // The leader can run fast at first, to catch up. Rejoin once it has kept a normal pace for five frames
        ++stall_frames_;
        idle_frames_ = leader_->ticks_ == last_ticks_ ? idle_frames_ + 1 : 0;
        last_ticks_  = leader_->ticks_;
        if (idle_frames_ > 2) { // it has stopped again, so start counting from here
            stalled_ticks_ = leader_->ticks_;
            stall_frames_  = 0;
        }
        if (stall_frames_ < 5)
            return false;
        const auto advanced = leader_->ticks_ - stalled_ticks_;
        stalled_ticks_      = leader_->ticks_;
        stall_frames_       = 0;
        if (advanced < 3 * step || advanced > 7 * step)
            return false;
    }

    const auto rejoined = stalled_;
    const auto limit    = std::max<std::uint64_t>(step, boost::rational_cast<int>(leader_->rate_)); // at least a second
    const auto jumped   = !stalled_ && position_ != 0 && leader_->ticks_ > position_ + limit;
    if (rejoined || jumped || position_ == 0) {
        // At the same framerate, a route from the leader can hold a spare frame. Start a tick early to use it up
        position_ = std::max(current, 2 * step) - step;
        stalled_  = false;
    }

    const auto timeout = std::chrono::milliseconds(std::max(200, boost::rational_cast<int>(5000 / rate)));
    while (leader_->ticks_ < position_) {
        const auto seen = leader_->ticks_;
        if (!leader_->cond_.wait_for(lock, timeout, [&] { return leader_->ticks_ != seen || leader_->stopped_; })) {
            stalled_       = true;
            stalled_ticks_ = seen;
            stall_frames_  = 0;
            last_ticks_    = seen;
            idle_frames_   = 2; // so counting starts at its next tick
            lock.unlock();
            CASPAR_LOG(warning) << print() << L" the clock has stalled. Using its own timer.";
            return false;
        }
        if (leader_->stopped_)
            return false;
        // If the leader changed framerate then position_ no longer applies. The next call finds a new one
        if (leader_->rate_ / rate != ratio)
            return (leader_->rate_ / rate).denominator() == 1;
    }
    position_ += step;
    lock.unlock();

    if (rejoined)
        CASPAR_LOG(info) << print() << L" following the clock again.";
    if (jumped)
        CASPAR_LOG(warning) << print() << L" more than a second behind the clock. Skipping to its current tick.";
    return true;
}

void clock_follower::reset()
{
    position_ = 0;
    stalled_  = false;
}

std::wstring clock_follower::print() const
{
    return L"clock[" + std::to_wstring(index_) + L" following " + std::to_wstring(leader_->index_) + L"]";
}

} // namespace caspar::core
