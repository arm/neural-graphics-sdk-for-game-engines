/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "format.h"

#include <ffx_surface_format_utils.h>

#include <algorithm>
#include <limits>

namespace arm::capture
{
    FormatInfo GetFormatInfo(uint32_t format)
    {
        return {ffx::internal::getSurfaceFormatBytesPerPixel(static_cast<FfxSurfaceFormat>(format))};
    }

    uint32_t GetFormatBytesPerPixel(uint32_t format)
    {
        return GetFormatInfo(format).bytesPerPixel;
    }

    bool TryGetPackedImageSize(uint32_t format, uint32_t width, uint32_t height, uint64_t& size)
    {
        const uint32_t bytesPerPixel = GetFormatBytesPerPixel(format);
        if (bytesPerPixel == 0 || width == 0 || height == 0 || width > kMaxRawImageBytes / bytesPerPixel)
            return false;

        const uint64_t rowSize = static_cast<uint64_t>(width) * bytesPerPixel;
        if (height > kMaxRawImageBytes / rowSize)
            return false;

        size = rowSize * height;
        return true;
    }

    constexpr uint32_t kMinCaptureCopyOffsetAlignment = 4;

    uint64_t GetResourceCopyAlignment(const FfxResource& resource)
    {
        if (resource.description.type == FFX_RESOURCE_TYPE_BUFFER)
            return kMinCaptureCopyOffsetAlignment;

        const uint32_t bytesPerPixel = GetFormatBytesPerPixel(static_cast<uint32_t>(resource.description.format));
        return bytesPerPixel == 0 ? 0 : std::max(bytesPerPixel, kMinCaptureCopyOffsetAlignment);
    }

    bool AddResourceBytes(const FfxResource& resource, uint64_t& total)
    {
        if (!resource.resource)
            return false;

        uint64_t bytes = resource.description.size;
        if (resource.description.type != FFX_RESOURCE_TYPE_BUFFER)
        {
            const uint32_t bytesPerPixel = GetFormatBytesPerPixel(static_cast<uint32_t>(resource.description.format));
            if (bytesPerPixel == 0 || resource.description.width == 0 || resource.description.height == 0)
            {
                return false;
            }
            const uint32_t channels = resource.description.type == FFX_RESOURCE_TYPE_TENSOR ? std::max(1u, resource.description.channel) : 1u;
            if (resource.description.width > std::numeric_limits<uint64_t>::max() / resource.description.height ||
                static_cast<uint64_t>(resource.description.width) * resource.description.height > std::numeric_limits<uint64_t>::max() / channels ||
                static_cast<uint64_t>(resource.description.width) * resource.description.height * channels >
                    std::numeric_limits<uint64_t>::max() / bytesPerPixel)
            {
                return false;
            }
            bytes = static_cast<uint64_t>(resource.description.width) * resource.description.height * channels * bytesPerPixel;
        }

        if (bytes == 0 || bytes > std::numeric_limits<uint64_t>::max() - total)
            return false;
        total += bytes;
        return true;
    }

}  // namespace arm::capture
