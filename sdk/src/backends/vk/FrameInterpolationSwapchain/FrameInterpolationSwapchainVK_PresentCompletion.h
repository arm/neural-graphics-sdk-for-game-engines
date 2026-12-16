/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstdint>

template <typename Semaphores, typename Semaphore>
uint64_t AddSkippedPresentCompletion(
    Semaphores& waits, Semaphores& signals, Semaphore presentSemaphore, Semaphore replacementSemaphore, uint64_t previousCompletion)
{
    // The previous present may still be running on a different queue. Do not
    // signal a newer timeline value (or retire its UI) before it has completed.
    if (previousCompletion != 0)
        waits.add(presentSemaphore, previousCompletion);

    const uint64_t completion = previousCompletion + 1;
    signals.add(replacementSemaphore, completion);
    signals.add(presentSemaphore, completion);
    return completion;
}
