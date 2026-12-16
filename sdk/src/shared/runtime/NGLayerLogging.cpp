/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "NGLayerLogging.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#elif defined(__ANDROID__)
#include <android/log.h>
#endif

namespace
{
    std::atomic<int>  g_logLevel{static_cast<int>(NGLayerLogLevel::Info)};
    std::atomic<bool> g_logTimestamps{false};
    const auto        g_logStart = std::chrono::steady_clock::now();

    NGLayerLogLevel ClampLogLevel(int level)
    {
        if (level < static_cast<int>(NGLayerLogLevel::Error))
        {
            return NGLayerLogLevel::Error;
        }
        if (level > static_cast<int>(NGLayerLogLevel::Off))
        {
            return NGLayerLogLevel::Off;
        }
        return static_cast<NGLayerLogLevel>(level);
    }

    const char* LevelName(NGLayerLogLevel level)
    {
        switch (level)
        {
        case NGLayerLogLevel::Error:
            return "E";
        case NGLayerLogLevel::Warning:
            return "W";
        case NGLayerLogLevel::Info:
            return "I";
        case NGLayerLogLevel::Verbose:
            return "V";
        case NGLayerLogLevel::Trace:
            return "T";
        case NGLayerLogLevel::Off:
            return "O";
        }
        return "?";
    }

#if defined(__ANDROID__)
    android_LogPriority AndroidPriority(NGLayerLogLevel level)
    {
        switch (level)
        {
        case NGLayerLogLevel::Error:
            return ANDROID_LOG_ERROR;
        case NGLayerLogLevel::Warning:
            return ANDROID_LOG_WARN;
        case NGLayerLogLevel::Info:
            return ANDROID_LOG_INFO;
        case NGLayerLogLevel::Verbose:
            return ANDROID_LOG_DEBUG;
        case NGLayerLogLevel::Trace:
            return ANDROID_LOG_VERBOSE;
        case NGLayerLogLevel::Off:
            return ANDROID_LOG_SILENT;
        }
        return ANDROID_LOG_DEFAULT;
    }
#endif
}  // namespace

void NGLayerSetLogLevel(int level)
{
    g_logLevel.store(static_cast<int>(ClampLogLevel(level)), std::memory_order_release);
}

void NGLayerSetLogTimestamps(bool enabled)
{
    g_logTimestamps.store(enabled, std::memory_order_release);
}

void NGLayerLog(NGLayerLogLevel level, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    NGLayerLogV(level, format, arguments);
    va_end(arguments);
}

void NGLayerLogV(NGLayerLogLevel level, const char* format, va_list arguments)
{
    const NGLayerLogLevel configuredLevel = ClampLogLevel(g_logLevel.load(std::memory_order_acquire));
    if (configuredLevel == NGLayerLogLevel::Off || static_cast<int>(level) > static_cast<int>(configuredLevel) || level == NGLayerLogLevel::Off)
    {
        return;
    }

    char      message[2048];
    const int messageLength = std::vsnprintf(message, sizeof(message), format, arguments);
    if (messageLength < 0)
    {
        return;
    }

    char output[2304];
#if defined(__ANDROID__)
    const bool includeTimestamp = false;
#else
    const bool includeTimestamp = g_logTimestamps.load(std::memory_order_acquire);
#endif
    if (includeTimestamp)
    {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_logStart);
        std::snprintf(output, sizeof(output), "[%lldms][NG][%s] %s", static_cast<long long>(elapsed.count()), LevelName(level), message);
    }
    else
    {
        std::snprintf(output, sizeof(output), "[NG][%s] %s", LevelName(level), message);
    }

#if defined(__ANDROID__)
    __android_log_print(AndroidPriority(level), "NGLAYER", "%s", output);
#elif defined(_WIN32)
    OutputDebugStringA(output);
    OutputDebugStringA("\n");
    std::fprintf(stderr, "%s\n", output);
    std::fflush(stderr);
#else
    std::fprintf(stderr, "%s\n", output);
    std::fflush(stderr);
#endif
}
