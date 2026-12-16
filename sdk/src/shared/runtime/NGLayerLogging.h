/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstdarg>

// Shared by the SDK and layer; keep the existing names and log format for compatibility.
enum class NGLayerLogLevel : int
{
    Error = 0,
    Warning,
    Info,
    Verbose,
    Trace,
    Off,
};

void NGLayerSetLogLevel(int level);
void NGLayerSetLogTimestamps(bool enabled);
void NGLayerLog(NGLayerLogLevel level, const char* format, ...);
void NGLayerLogV(NGLayerLogLevel level, const char* format, va_list arguments);
