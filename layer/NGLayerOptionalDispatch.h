/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstring>

template <typename Function>
Function NGLayerWrapOptionalSubmit2(const char* name, Function downstream, Function coreWrapper, Function khrWrapper)
{
    if (!downstream)
        return nullptr;
    if (std::strcmp(name, "vkQueueSubmit2") == 0)
        return coreWrapper;
    if (std::strcmp(name, "vkQueueSubmit2KHR") == 0)
        return khrWrapper;
    return downstream;
}
