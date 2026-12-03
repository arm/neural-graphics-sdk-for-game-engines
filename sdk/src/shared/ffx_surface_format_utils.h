/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <FidelityFX/host/ffx_types.h>

#include <array>
#include <stdint.h>

namespace ffx::internal
{
    inline uint32_t getSurfaceFormatBytesPerPixel(FfxSurfaceFormat format)
    {
        switch (format)
        {
        case FFX_SURFACE_FORMAT_R32G32B32A32_TYPELESS:
        case FFX_SURFACE_FORMAT_R32G32B32A32_UINT:
        case FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT:
            return 16;
        case FFX_SURFACE_FORMAT_R32G32B32_FLOAT:
            return 12;
        case FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT:
        case FFX_SURFACE_FORMAT_R16G16B16A16_TYPELESS:
        case FFX_SURFACE_FORMAT_R32G32_FLOAT:
        case FFX_SURFACE_FORMAT_R32G32_TYPELESS:
            return 8;
        case FFX_SURFACE_FORMAT_R11G11B10_FLOAT:
        case FFX_SURFACE_FORMAT_R10G10B10A2_UNORM:
        case FFX_SURFACE_FORMAT_B10G10R10A2_UNORM:
        case FFX_SURFACE_FORMAT_R10G10B10A2_TYPELESS:
        case FFX_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP:
        case FFX_SURFACE_FORMAT_R8G8B8A8_TYPELESS:
        case FFX_SURFACE_FORMAT_R8G8B8A8_UNORM:
        case FFX_SURFACE_FORMAT_R8G8B8A8_SNORM:
        case FFX_SURFACE_FORMAT_R8G8B8A8_SRGB:
        case FFX_SURFACE_FORMAT_B8G8R8A8_TYPELESS:
        case FFX_SURFACE_FORMAT_B8G8R8A8_UNORM:
        case FFX_SURFACE_FORMAT_B8G8R8A8_SRGB:
        case FFX_SURFACE_FORMAT_R32_UINT:
        case FFX_SURFACE_FORMAT_R32_FLOAT:
        case FFX_SURFACE_FORMAT_R32_TYPELESS:
        case FFX_SURFACE_FORMAT_R16G16_FLOAT:
        case FFX_SURFACE_FORMAT_R16G16_UINT:
        case FFX_SURFACE_FORMAT_R16G16_SINT:
        case FFX_SURFACE_FORMAT_R16G16_TYPELESS:
            return 4;
        case FFX_SURFACE_FORMAT_R16_FLOAT:
        case FFX_SURFACE_FORMAT_R16_UINT:
        case FFX_SURFACE_FORMAT_R16_UNORM:
        case FFX_SURFACE_FORMAT_R16_SNORM:
        case FFX_SURFACE_FORMAT_R16_TYPELESS:
        case FFX_SURFACE_FORMAT_R8G8_UNORM:
        case FFX_SURFACE_FORMAT_R8G8_UINT:
        case FFX_SURFACE_FORMAT_R8G8_SINT:
        case FFX_SURFACE_FORMAT_R8G8_TYPELESS:
            return 2;
        case FFX_SURFACE_FORMAT_R8_UINT:
        case FFX_SURFACE_FORMAT_R8_SINT:
        case FFX_SURFACE_FORMAT_R8_UNORM:
        case FFX_SURFACE_FORMAT_R8_SNORM:
        case FFX_SURFACE_FORMAT_R8_TYPELESS:
            return 1;
        case FFX_SURFACE_FORMAT_UNKNOWN:
        default:
            return 0;
        }
    }

    // Maps semantic RGBA channels to the CPUCore packed 10/10/10/2 components.
    inline bool tryGetPacked10RgbaChannelOrder(FfxSurfaceFormat format, std::array<uint32_t, 4>& channelOrder)
    {
        switch (format)
        {
        case FFX_SURFACE_FORMAT_R10G10B10A2_UNORM:
            channelOrder = {0, 1, 2, 3};
            return true;
        case FFX_SURFACE_FORMAT_B10G10R10A2_UNORM:
            channelOrder = {2, 1, 0, 3};
            return true;
        default:
            return false;
        }
    }
}  // namespace ffx::internal
