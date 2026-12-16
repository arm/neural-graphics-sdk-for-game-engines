/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstddef>
#include <cstring>

template <std::size_t Capacity>
inline void ffxCopyBoundedString(char (&destination)[Capacity], const char* source) noexcept
{
    static_assert(Capacity > 0, "Destination buffer capacity must be non-zero.");
    std::size_t length = 0;
    if (source != nullptr)
    {
        while (length + 1 < Capacity && source[length] != '\0')
        {
            ++length;
        }
        if (length > 0)
        {
            std::memcpy(destination, source, length);
        }
    }
    std::memset(destination + length, 0, Capacity - length);
}
