/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <FidelityFX/host/ffx_resource_types.h>
#include "ffx_api_types.h"

/// @file
/// Opt-in C11/C++ resource conversions for integrations using both host and ffx-api types.
/// Requires the public ffx-api/include and sdk/include directories, not private SDK headers.
/// These structures are not layout compatible: never reinterpret_cast, bit-cast or byte-copy between them.
/// These helpers project well-formed SDK resource values; they are not descriptor validators.
/// Validate descriptors obtained from untrusted data before calling them.
/// State is preserved numerically, not remapped: API and host DEPTH_STENCIL_READ
/// share bit 12, while host-only DEPTH_ATTACHEMENT uses bit 15. This bridge does
/// not select Vulkan barriers or layouts.

#if defined(__cplusplus)
#define FFX_API_RESOURCE_CONVERT_CAST(type, value) static_cast<type>(value)
#define FFX_API_RESOURCE_CONVERT_STATIC_ASSERT     static_assert
#else
#define FFX_API_RESOURCE_CONVERT_CAST(type, value) ((type)(value))
#define FFX_API_RESOURCE_CONVERT_STATIC_ASSERT     _Static_assert
#endif

FFX_API_RESOURCE_CONVERT_STATIC_ASSERT(sizeof(FfxResourceDescription) != sizeof(struct FfxApiResourceDescription),
                                       "Host and API resource descriptions are not layout compatible; use the conversion helpers.");
FFX_API_RESOURCE_CONVERT_STATIC_ASSERT(offsetof(FfxResource, state) != offsetof(struct FfxApiResource, state),
                                       "Host and API resource states have different offsets; use the conversion helpers.");

// Ordinal casts require every shared type and format value to match in both languages.
#define FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(name)                                                                                                         \
    FFX_API_RESOURCE_CONVERT_STATIC_ASSERT(FFX_API_RESOURCE_CONVERT_CAST(uint32_t, FFX_API_##name) == FFX_API_RESOURCE_CONVERT_CAST(uint32_t, FFX_##name), \
                                           "Host and API " #name " values must match.")

FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(RESOURCE_TYPE_BUFFER);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(RESOURCE_TYPE_TEXTURE1D);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(RESOURCE_TYPE_TEXTURE2D);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(RESOURCE_TYPE_TEXTURE_CUBE);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(RESOURCE_TYPE_TEXTURE3D);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(RESOURCE_TYPE_TENSOR);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(RESOURCE_STATE_DEPTH_STENCIL_READ);

FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_UNKNOWN);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R32G32B32A32_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R32G32B32A32_UINT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R32G32B32A32_FLOAT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16G16B16A16_FLOAT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R32G32B32_FLOAT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R32G32_FLOAT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8_UINT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8_SINT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R32_UINT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8G8B8A8_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8G8B8A8_UNORM);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8G8B8A8_SNORM);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8G8B8A8_SRGB);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_B8G8R8A8_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_B8G8R8A8_UNORM);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_B8G8R8A8_SRGB);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R11G11B10_FLOAT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R10G10B10A2_UNORM);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16G16_FLOAT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16G16_UINT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16G16_SINT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16_FLOAT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16_UINT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16_UNORM);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16_SNORM);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8_UNORM);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8_SNORM);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8G8_UNORM);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8G8_UINT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8G8_SINT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R32_FLOAT);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R9G9B9E5_SHAREDEXP);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16G16B16A16_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R32G32_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R10G10B10A2_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16G16_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R16_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R8G8_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_R32_TYPELESS);
FFX_API_RESOURCE_CONVERT_ASSERT_ENUM(SURFACE_FORMAT_B10G10R10A2_UNORM);

#undef FFX_API_RESOURCE_CONVERT_ASSERT_ENUM
#undef FFX_API_RESOURCE_CONVERT_STATIC_ASSERT

#if defined(__cplusplus)
extern "C" {
#endif

/// Convert a host resource to its ffx-api representation without transferring ownership.
///
/// Preserves the handle, numeric state, type, format, dimensions and mip count.
/// Explicitly maps ALIASABLE and UNDEFINED flags and the six shared usage bits.
/// Drops name, batchSize, shapeSize, IMAGE_ALIASED, BUFFER_ALIASED,
/// DCC_RENDERTARGET and any other non-representable flags/usages.
/// A tensor's common fields are copied, but its full description cannot round-trip.
/// The handle may be null; conversion does not dereference it or validate backend usability.
/// Stateless and thread-safe; calls may overlap.
///
/// @param resource The host resource to convert.
/// @pre type and format are declared FfxResourceType and FfxSurfaceFormat values.
/// @pre state is zero or a valid FfxResourceStates value.
/// @return The resource projected onto the fields and flags supported by ffx-api.
/// @ingroup SDKTypes
static inline struct FfxApiResource ffxApiFromResource(FfxResource resource)
{
    struct FfxApiResource result = {0};
    result.resource              = resource.resource;
    result.state                 = FFX_API_RESOURCE_CONVERT_CAST(uint32_t, resource.state);
    result.description.type      = FFX_API_RESOURCE_CONVERT_CAST(uint32_t, resource.description.type);
    result.description.format    = FFX_API_RESOURCE_CONVERT_CAST(uint32_t, resource.description.format);
    result.description.mipCount  = resource.description.mipCount;
    if (resource.description.type == FFX_RESOURCE_TYPE_BUFFER)
    {
        result.description.size      = resource.description.size;
        result.description.stride    = resource.description.stride;
        result.description.alignment = resource.description.alignment;
    }
    else
    {
        result.description.width  = resource.description.width;
        result.description.height = resource.description.height;
        if (resource.description.type == FFX_RESOURCE_TYPE_TENSOR)
            result.description.channel = resource.description.channel;
        else
            result.description.depth = resource.description.depth;
    }
    result.description.flags = ((resource.description.flags & FFX_RESOURCE_FLAGS_ALIASABLE) ? FFX_API_RESOURCE_FLAGS_ALIASABLE : FFX_API_RESOURCE_FLAGS_NONE) |
                               ((resource.description.flags & FFX_RESOURCE_FLAGS_UNDEFINED) ? FFX_API_RESOURCE_FLAGS_UNDEFINED : FFX_API_RESOURCE_FLAGS_NONE);
    result.description.usage = ((resource.description.usage & FFX_RESOURCE_USAGE_RENDERTARGET) ? FFX_API_RESOURCE_USAGE_RENDERTARGET : 0) |
                               ((resource.description.usage & FFX_RESOURCE_USAGE_UAV) ? FFX_API_RESOURCE_USAGE_UAV : 0) |
                               ((resource.description.usage & FFX_RESOURCE_USAGE_DEPTHTARGET) ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : 0) |
                               ((resource.description.usage & FFX_RESOURCE_USAGE_INDIRECT) ? FFX_API_RESOURCE_USAGE_INDIRECT : 0) |
                               ((resource.description.usage & FFX_RESOURCE_USAGE_ARRAYVIEW) ? FFX_API_RESOURCE_USAGE_ARRAYVIEW : 0) |
                               ((resource.description.usage & FFX_RESOURCE_USAGE_STENCILTARGET) ? FFX_API_RESOURCE_USAGE_STENCILTARGET : 0);
    return result;
}

/// Convert an ffx-api resource to its host representation without transferring ownership.
///
/// Preserves the handle, numeric state (including host-only state bits), type,
/// format, dimensions and mip count. Explicitly maps ALIASABLE and UNDEFINED flags
/// and the six shared usage bits. DATA_GRAPH usage and other non-representable
/// flags/usages are dropped. name, batchSize and shapeSize are zero-initialized;
/// integrations requiring a full host tensor description must retain that separately.
/// The handle may be null; other fields still follow the same conversion rules.
/// Stateless and thread-safe; calls may overlap.
///
/// @param resource The ffx-api resource to convert.
/// @pre type and format are declared FfxApiResourceType and FfxApiSurfaceFormat values.
/// @pre state is zero or a valid FfxResourceStates encoding, including host-only states returned by ffxApiFromResource().
/// @return The host resource with non-representable fields zero-initialized.
/// @ingroup SDKTypes
static inline FfxResource ffxApiToResource(struct FfxApiResource resource)
{
    FfxResource result          = {0};
    result.resource             = resource.resource;
    result.state                = FFX_API_RESOURCE_CONVERT_CAST(FfxResourceStates, resource.state);
    result.description.type     = FFX_API_RESOURCE_CONVERT_CAST(FfxResourceType, resource.description.type);
    result.description.format   = FFX_API_RESOURCE_CONVERT_CAST(FfxSurfaceFormat, resource.description.format);
    result.description.mipCount = resource.description.mipCount;
    if (resource.description.type == FFX_API_RESOURCE_TYPE_BUFFER)
    {
        result.description.size      = resource.description.size;
        result.description.stride    = resource.description.stride;
        result.description.alignment = resource.description.alignment;
    }
    else
    {
        result.description.width  = resource.description.width;
        result.description.height = resource.description.height;
        if (resource.description.type == FFX_API_RESOURCE_TYPE_TENSOR)
            result.description.channel = resource.description.channel;
        else
            result.description.depth = resource.description.depth;
    }
    result.description.flags = FFX_API_RESOURCE_CONVERT_CAST(
        FfxResourceFlags,
        ((resource.description.flags & FFX_API_RESOURCE_FLAGS_ALIASABLE) ? FFX_RESOURCE_FLAGS_ALIASABLE : FFX_RESOURCE_FLAGS_NONE) |
            ((resource.description.flags & FFX_API_RESOURCE_FLAGS_UNDEFINED) ? FFX_RESOURCE_FLAGS_UNDEFINED : FFX_RESOURCE_FLAGS_NONE));
    result.description.usage =
        FFX_API_RESOURCE_CONVERT_CAST(FfxResourceUsage,
                                      ((resource.description.usage & FFX_API_RESOURCE_USAGE_RENDERTARGET) ? FFX_RESOURCE_USAGE_RENDERTARGET : 0) |
                                          ((resource.description.usage & FFX_API_RESOURCE_USAGE_UAV) ? FFX_RESOURCE_USAGE_UAV : 0) |
                                          ((resource.description.usage & FFX_API_RESOURCE_USAGE_DEPTHTARGET) ? FFX_RESOURCE_USAGE_DEPTHTARGET : 0) |
                                          ((resource.description.usage & FFX_API_RESOURCE_USAGE_INDIRECT) ? FFX_RESOURCE_USAGE_INDIRECT : 0) |
                                          ((resource.description.usage & FFX_API_RESOURCE_USAGE_ARRAYVIEW) ? FFX_RESOURCE_USAGE_ARRAYVIEW : 0) |
                                          ((resource.description.usage & FFX_API_RESOURCE_USAGE_STENCILTARGET) ? FFX_RESOURCE_USAGE_STENCILTARGET : 0));
    return result;
}

#if defined(__cplusplus)
}  // extern "C"
#endif

#undef FFX_API_RESOURCE_CONVERT_CAST
