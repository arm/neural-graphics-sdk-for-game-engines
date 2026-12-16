/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>

namespace FramePacing
{
    inline bool isNewerPresentId(uint32_t candidate, uint32_t previous)
    {
        const uint32_t distance = candidate - previous;
        return distance != 0 && distance < 0x80000000u;
    }

    template <typename Timing>
    uint32_t nextTimingIndex(const Timing* timings, uint32_t count, const bool* consumed, uint32_t previousId, uint64_t previousTime, uint64_t epoch)
    {
        uint32_t next = count;
        for (uint32_t i = 0; i < count; ++i)
        {
            if (!consumed[i] && timings[i].actualPresentTime > 0 && timings[i].actualPresentTime >= epoch &&
                (previousTime == 0 || (isNewerPresentId(timings[i].presentID, previousId) && timings[i].actualPresentTime >= previousTime)) &&
                (next == count || timings[i].actualPresentTime < timings[next].actualPresentTime ||
                 (timings[i].actualPresentTime == timings[next].actualPresentTime && isNewerPresentId(timings[next].presentID, timings[i].presentID))))
                next = i;
        }
        return next;
    }

    inline bool matchesOutputRefresh(uint32_t targetHz, uint64_t refreshPeriod)
    {
        return targetHz && refreshPeriod && std::round(1000000000.0 / static_cast<double>(refreshPeriod)) == targetHz;
    }

    inline uint64_t phaseFollowingInterval(uint32_t targetHz, uint64_t refreshPeriod)
    {
        constexpr uint64_t twoRefreshSlots = 2;
        if (matchesOutputRefresh(targetHz, refreshPeriod))
            return refreshPeriod;
        if (refreshPeriod <= (std::numeric_limits<uint64_t>::max)() / twoRefreshSlots && matchesOutputRefresh(targetHz, refreshPeriod * twoRefreshSlots))
            return refreshPeriod * twoRefreshSlots;
        return 0;
    }

    inline uint64_t outputInterval(uint64_t sourcePeriod, uint32_t outputCount, uint32_t targetHz, uint64_t refreshPeriod)
    {
        if (matchesOutputRefresh(targetHz, refreshPeriod))
            return refreshPeriod;
        const uint64_t target = targetHz ? 1000000000ULL / targetHz : sourcePeriod / (outputCount ? outputCount : 1);
        return (std::max)(target, refreshPeriod);
    }

    inline uint64_t followPresentationPhase(
        uint64_t& phaseAnchor, uint64_t& ideal, uint64_t actualAnchor, uint64_t refresh, uint64_t interval, uint64_t now, int64_t& correction)
    {
        correction = 0;
        if (!actualAnchor || !refresh || !interval || actualAnchor > now || !ideal || !phaseAnchor)
        {
            phaseAnchor = actualAnchor <= now ? actualAnchor : 0;
            return actualAnchor;
        }

        // Move the grid and ideal together so a feedback phase change cannot cross an ideal slot boundary.
        const uint64_t remainder =
            actualAnchor >= phaseAnchor ? (actualAnchor - phaseAnchor) % refresh : (refresh - (phaseAnchor - actualAnchor) % refresh) % refresh;
        const bool     forward   = remainder <= refresh / 2;
        const uint64_t magnitude = (std::min)(forward ? remainder : refresh - remainder, (std::min)(uint64_t{250000}, refresh / 8));
        if (!magnitude)
            return phaseAnchor;

        const uint64_t maximum = (std::numeric_limits<uint64_t>::max)();
        if ((forward && (ideal > maximum - magnitude || phaseAnchor > maximum - magnitude)) || (!forward && (ideal <= magnitude || phaseAnchor <= magnitude)))
        {
            phaseAnchor = actualAnchor;
            return actualAnchor;
        }

        const uint64_t adjustedIdeal     = forward ? ideal + magnitude : ideal - magnitude;
        const bool     originalRecovered = now > ideal && now - ideal > interval;
        const bool     adjustedRecovered = now > adjustedIdeal && now - adjustedIdeal > interval;
        if (originalRecovered || adjustedRecovered)
        {
            phaseAnchor = actualAnchor;
            return actualAnchor;
        }

        ideal       = adjustedIdeal;
        phaseAnchor = forward ? phaseAnchor + magnitude : phaseAnchor - magnitude;
        correction  = forward ? static_cast<int64_t>(magnitude) : -static_cast<int64_t>(magnitude);
        return phaseAnchor;
    }

    inline uint64_t saturatingAdd(uint64_t lhs, uint64_t rhs)
    {
        constexpr uint64_t maxValue = (std::numeric_limits<uint64_t>::max)();
        return lhs > maxValue - rhs ? maxValue : lhs + rhs;
    }

    inline uint64_t snapToRefreshGrid(uint64_t timeNs, uint64_t anchor, uint64_t refresh)
    {
        if (!anchor || !refresh)
            return timeNs;
        if (timeNs >= anchor)
        {
            const uint64_t rem = (timeNs - anchor) % refresh;
            return rem ? saturatingAdd(timeNs, refresh - rem) : timeNs;
        }
        return saturatingAdd(timeNs, (anchor - timeNs) % refresh);
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): Match the (interval, anchor, refresh, lead) parameter order of advancePresentationDeadline.
    inline uint64_t presentationDeadline(uint64_t basePresentNs, uint64_t interval, uint64_t anchor, uint64_t refresh, uint64_t lead)
    {
        const uint64_t effectiveLead = (std::min)(lead, interval / 2);
        const uint64_t target        = snapToRefreshGrid(saturatingAdd(basePresentNs, interval), anchor, refresh);
        return target > effectiveLead ? target - effectiveLead : 0;
    }

    inline uint64_t advancePresentationDeadline(
        uint64_t& ideal, uint64_t now, uint64_t interval, uint64_t anchor, uint64_t refresh, uint64_t lead, uint64_t* plannedTargetOut = nullptr)
    {
        const uint64_t effectiveLead = (std::min)(lead, interval / 2);
        if (!ideal || now > saturatingAdd(ideal, interval))
            ideal = (anchor && refresh) ? snapToRefreshGrid(saturatingAdd(now, 1), anchor, refresh) : now;
        else
            ideal = saturatingAdd(ideal, interval);
        const uint64_t target = snapToRefreshGrid(ideal, anchor, refresh);
        if (plannedTargetOut)
            *plannedTargetOut = target;
        return target > effectiveLead ? target - effectiveLead : 0;
    }

    inline void reconcileGeneratedPresentSlot(uint64_t& ideal, uint64_t plannedTargetNs, uint64_t genGpuDoneNs, uint64_t anchor, uint64_t refresh)
    {
        if (!plannedTargetNs || genGpuDoneNs <= plannedTargetNs)
            return;
        const uint64_t actualTargetNs = snapToRefreshGrid(genGpuDoneNs, anchor, refresh);
        const uint64_t slipNs         = actualTargetNs - plannedTargetNs;
        ideal                         = ideal ? saturatingAdd(ideal, slipNs) : actualTargetNs;
    }

    inline uint64_t semaphoreWakeupMarginNs(uint64_t refresh)
    {
        return refresh ? (std::min)(uint64_t{1000000ULL}, refresh / 8) : uint64_t{1000000ULL};
    }

    inline bool shouldUseDesiredPresentTime(uint32_t mode, bool isFifo, uint64_t anchor, uint64_t refresh, uint64_t interval)
    {
        constexpr uint64_t kMinHalfRefreshLeadPeriodNs = 6000000ULL;
        return mode == 1 && isFifo && anchor != 0 && refresh >= kMinHalfRefreshLeadPeriodNs && interval > refresh + (refresh / 20);
    }

    inline uint64_t desiredPresentTimeForSlot(bool useDesiredPresentTime, uint64_t plannedTargetNs, uint64_t refresh)
    {
        return (useDesiredPresentTime && plannedTargetNs > refresh / 2) ? (plannedTargetNs - refresh / 2) : 0;
    }

    inline bool shouldHoldPresentUntilP1(uint64_t interval)
    {
        // On <=60 Hz output (interval >= 15 ms, with margin for ~60.x Hz panels), hold vkQueuePresentKHR
        // until P1 is presented to avoid queuing an extra frame of input latency. Above ~66 Hz (e.g. 90/120 Hz),
        // release immediately so the game CPU thread keeps full async overlap without dropping source frames.
        return interval >= 15000000ULL;
    }

    inline uint64_t advanceRelativePresentationDeadline(uint64_t& ideal, uint64_t previousPresentNs, uint64_t interval, uint64_t lead)
    {
        if (!ideal)
            ideal = previousPresentNs;
        uint64_t deadline = presentationDeadline(ideal, interval, 0, 0, lead);
        // Keep small delays from accumulating, but leave at least half an interval after a late present.
        if (deadline < previousPresentNs + interval / 2)
        {
            ideal    = previousPresentNs;
            deadline = presentationDeadline(ideal, interval, 0, 0, lead);
        }
        ideal += interval;
        return deadline;
    }

    template <uint32_t Capacity>
    class TimingHistory
    {
    public:
        void record(uint32_t id, uint64_t interval)
        {
            position_ += interval;
            entries_[id % Capacity] = {id, position_, interval != 0};
        }

        bool lookup(uint32_t id, uint64_t& position) const
        {
            const auto& entry = entries_[id % Capacity];
            if (!entry.valid || entry.id != id)
                return false;
            position = entry.position;
            return true;
        }

    private:
        struct Entry
        {
            uint32_t id;
            uint64_t position;
            bool     valid;
        };
        Entry    entries_[Capacity]{};
        uint64_t position_ = 0;
    };

    // Only pending work may be replaced. In-flight entries remain owned by the consumer.
    template <typename T>
    class Mailbox
    {
    public:
        T take()
        {
            std::lock_guard<std::mutex> lock(mutex_);
            T                           entry = entry_;
            entry_                            = {};
            available_.notify_one();
            return entry;
        }

        T put(const T& entry, std::chrono::nanoseconds pendingWait)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (pendingWait.count() > 0 && entry_.numFramesToPresent)
                available_.wait_for(lock, pendingWait, [this] { return entry_.numFramesToPresent == 0; });
            T replaced = entry_;
            entry_     = entry;
            return replaced;
        }

    private:
        std::mutex              mutex_;
        std::condition_variable available_;
        T                       entry_{};
    };
}  // namespace FramePacing
