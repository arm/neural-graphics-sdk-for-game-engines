// Copyright  © 2023 Advanced Micro Devices, Inc.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
//
/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdint.h>

/// Maximum number of characters in a resource name
///
/// @ingroup Defines
#define FFX_RESOURCE_NAME_SIZE 64

/// An enumeration of surface formats. Needs to match enum FfxApiSurfaceFormat
///
/// @ingroup SDKTypes
typedef enum FfxSurfaceFormat
{

    FFX_SURFACE_FORMAT_UNKNOWN,                ///< Unknown format
    FFX_SURFACE_FORMAT_R32G32B32A32_TYPELESS,  ///< 32 bit per channel, 4 channel typeless format
    FFX_SURFACE_FORMAT_R32G32B32A32_UINT,      ///< 32 bit per channel, 4 channel uint format
    FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT,     ///< 32 bit per channel, 4 channel float format
    FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT,     ///< 16 bit per channel, 4 channel float format
    FFX_SURFACE_FORMAT_R32G32B32_FLOAT,        ///< 32 bit per channel, 3 channel float format
    FFX_SURFACE_FORMAT_R32G32_FLOAT,           ///< 32 bit per channel, 2 channel float format
    FFX_SURFACE_FORMAT_R8_UINT,                ///< 8 bit per channel, 1 channel float format
    FFX_SURFACE_FORMAT_R8_SINT,                ///< 8 bit per channel, 1 channel float format
    FFX_SURFACE_FORMAT_R32_UINT,               ///< 32 bit per channel, 1 channel float format
    FFX_SURFACE_FORMAT_R8G8B8A8_TYPELESS,      ///<  8 bit per channel, 4 channel typeless format
    FFX_SURFACE_FORMAT_R8G8B8A8_UNORM,         ///<  8 bit per channel, 4 channel unsigned normalized format
    FFX_SURFACE_FORMAT_R8G8B8A8_SNORM,         ///<  8 bit per channel, 4 channel signed normalized format
    FFX_SURFACE_FORMAT_R8G8B8A8_SRGB,          ///<  8 bit per channel, 4 channel srgb normalized
    FFX_SURFACE_FORMAT_B8G8R8A8_TYPELESS,      ///<  8 bit per channel, 4 channel typeless format
    FFX_SURFACE_FORMAT_B8G8R8A8_UNORM,         ///<  8 bit per channel, 4 channel unsigned normalized format
    FFX_SURFACE_FORMAT_B8G8R8A8_SRGB,          ///<  8 bit per channel, 4 channel srgb normalized
    FFX_SURFACE_FORMAT_R11G11B10_FLOAT,        ///< 32 bit 3 channel float format
    FFX_SURFACE_FORMAT_R10G10B10A2_UNORM,      ///< 10 bit per 3 channel, 2 bit for 1 channel normalized format
    FFX_SURFACE_FORMAT_R16G16_FLOAT,           ///< 16 bit per channel, 2 channel float format
    FFX_SURFACE_FORMAT_R16G16_UINT,            ///< 16 bit per channel, 2 channel unsigned int format
    FFX_SURFACE_FORMAT_R16G16_SINT,            ///< 16 bit per channel, 2 channel signed int format
    FFX_SURFACE_FORMAT_R16_FLOAT,              ///< 16 bit per channel, 1 channel float format
    FFX_SURFACE_FORMAT_R16_UINT,               ///< 16 bit per channel, 1 channel unsigned int format
    FFX_SURFACE_FORMAT_R16_UNORM,              ///< 16 bit per channel, 1 channel unsigned normalized format
    FFX_SURFACE_FORMAT_R16_SNORM,              ///< 16 bit per channel, 1 channel signed normalized format
    FFX_SURFACE_FORMAT_R8_UNORM,               ///<  8 bit per channel, 1 channel unsigned normalized format
    FFX_SURFACE_FORMAT_R8_SNORM,               ///<  8 bit per channel, 1 channel signed normalized format
    FFX_SURFACE_FORMAT_R8G8_UNORM,             ///<  8 bit per channel, 2 channel unsigned normalized format
    FFX_SURFACE_FORMAT_R8G8_UINT,              ///<  8 bit per channel, 2 channel unsigned integer format
    FFX_SURFACE_FORMAT_R8G8_SINT,              ///<  8 bit per channel, 2 channel signed integer format
    FFX_SURFACE_FORMAT_R32_FLOAT,              ///< 32 bit per channel, 1 channel float format
    FFX_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP,     ///<  9 bit per channel, 5 bit exponent format

    FFX_SURFACE_FORMAT_R16G16B16A16_TYPELESS,  ///< 16 bit per channel, 4 channel typeless format
    FFX_SURFACE_FORMAT_R32G32_TYPELESS,        ///< 32 bit per channel, 2 channel typeless format
    FFX_SURFACE_FORMAT_R10G10B10A2_TYPELESS,   ///< 10 bit per 3 channel, 2 bit for 1 channel typeless format
    FFX_SURFACE_FORMAT_R16G16_TYPELESS,        ///< 16 bit per channel, 2 channel typeless format
    FFX_SURFACE_FORMAT_R16_TYPELESS,           ///< 16 bit per channel, 1 channel typeless format
    FFX_SURFACE_FORMAT_R8_TYPELESS,            ///<  8 bit per channel, 1 channel typeless format
    FFX_SURFACE_FORMAT_R8G8_TYPELESS,          ///<  8 bit per channel, 2 channel typeless format
    FFX_SURFACE_FORMAT_R32_TYPELESS,           ///< 32 bit per channel, 1 channel typeless format
    FFX_SURFACE_FORMAT_B10G10R10A2_UNORM,      ///< Packed A[31:30] R[29:20] G[19:10] B[9:0] unsigned normalized format
} FfxSurfaceFormat;

/// An enumeration of resource usage.
///
/// @ingroup SDKTypes
typedef enum FfxResourceUsage
{

    FFX_RESOURCE_USAGE_READ_ONLY        = 0,          ///< No usage flags indicate a resource is read only.
    FFX_RESOURCE_USAGE_RENDERTARGET     = (1 << 0),   ///< Indicates a resource will be used as render target.
    FFX_RESOURCE_USAGE_UAV              = (1 << 1),   ///< Indicates a resource will be used as UAV.
    FFX_RESOURCE_USAGE_DEPTHTARGET      = (1 << 2),   ///< Indicates a resource will be used as depth target.
    FFX_RESOURCE_USAGE_INDIRECT         = (1 << 3),   ///< Indicates a resource will be used as indirect argument buffer
    FFX_RESOURCE_USAGE_ARRAYVIEW        = (1 << 4),   ///< Indicates a resource that will generate array views. Works on 2D and cubemap textures
    FFX_RESOURCE_USAGE_STENCILTARGET    = (1 << 5),   ///< Indicates a resource will be used as stencil target.
    FFX_RESOURCE_USAGE_DCC_RENDERTARGET = (1 << 15),  ///< Indicates a resource that should specify optimal render target memory access flags (for console use)
} FfxResourceUsage;

/// An enumeration of resource states. These are exclusive states and should not be combined.
///
/// @ingroup SDKTypes
typedef enum FfxResourceStates
{

    FFX_RESOURCE_STATE_COMMON       = (1 << 0),
    FFX_RESOURCE_STATE_COMPUTE_UAV  = (1 << 1),  ///< Indicates a resource is in the state to be used as UAV in compute shaders.
    FFX_RESOURCE_STATE_PIXEL_UAV    = (1 << 2),  ///< Indicates a resource is in the state to be used as UAV in pixel shaders.
    FFX_RESOURCE_STATE_GENERIC_UAV  = (FFX_RESOURCE_STATE_COMPUTE_UAV |
                                      FFX_RESOURCE_STATE_PIXEL_UAV),  ///< Indicates a resource is in the state to be used as UAV in compute or pixel shaders.
    FFX_RESOURCE_STATE_COMPUTE_READ = (1 << 3),                        ///< Indicates a resource is in the state to be read by compute shaders.
    FFX_RESOURCE_STATE_PIXEL_READ   = (1 << 4),                        ///< Indicates a resource is in the state to be read by pixel shaders.
    FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ =
        (FFX_RESOURCE_STATE_PIXEL_READ | FFX_RESOURCE_STATE_COMPUTE_READ),  ///< Indicates a resource is in the state to be read by pixel or compute shaders.
    FFX_RESOURCE_STATE_COPY_SRC  = (1 << 5),                                ///< Indicates a resource is in the state to be used as source in a copy command.
    FFX_RESOURCE_STATE_COPY_DEST = (1 << 6),  ///< Indicates a resource is in the state to be used as destination in a copy command.
    FFX_RESOURCE_STATE_GENERIC_READ =
        (FFX_RESOURCE_STATE_COPY_SRC | FFX_RESOURCE_STATE_COMPUTE_READ),  ///< Indicates a resource is in generic (slow) read state.
    FFX_RESOURCE_STATE_INDIRECT_ARGUMENT  = (1 << 7),                     ///< Indicates a resource is in the state to be used as an indirect command argument
    FFX_RESOURCE_STATE_PRESENT            = (1 << 8),                     ///< Indicates a resource is in the state to be used to present to the swap chain
    FFX_RESOURCE_STATE_RENDER_TARGET      = (1 << 9),                     ///< Indicates a resource is in the state to be used as render target
    FFX_RESOURCE_STATE_DATA_GRAPH_READ    = (1 << 10),                    ///< Indicates a resource is in the state to be read by data graph
    FFX_RESOURCE_STATE_DATA_GRAPH_WRITE   = (1 << 11),                    ///< Indicates a resource is in the state to be written by data graph
    FFX_RESOURCE_STATE_DEPTH_STENCIL_READ = (1 << 12),                    ///< Indicates a resource is in the state of Depth/Stencil read
    // Data graph access to plain (non-tensor) textures. Unlike FFX_RESOURCE_STATE_DATA_GRAPH_READ/WRITE, which target
    // tensor-aliased images and therefore use VK_IMAGE_LAYOUT_TENSOR_ALIASING_ARM, these keep the ordinary
    // shader-read / general image layouts that the data graph pipeline and descriptors actually declare for textures.
    FFX_RESOURCE_STATE_DATA_GRAPH_TEXTURE_READ  = (1 << 13),  ///< Indicates a plain texture is in the state to be read by data graph
    FFX_RESOURCE_STATE_DATA_GRAPH_TEXTURE_WRITE = (1 << 14),  ///< Indicates a plain texture is in the state to be written by data graph
    // used by FrameInterpolationSwapchain
    FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT = (1 << 15),  ///< Indicates a resource is in the state to be used as depth attachment

} FfxResourceStates;

/// An enumeration of surface dimensions.
///
/// @ingroup SDKTypes
typedef enum FfxResourceFlags
{

    FFX_RESOURCE_FLAGS_NONE           = 0,         ///< No flags.
    FFX_RESOURCE_FLAGS_ALIASABLE      = (1 << 0),  ///< A bit indicating a resource does not need to persist across frames.
    FFX_RESOURCE_FLAGS_IMAGE_ALIASED  = (1 << 1),  ///< A bit indicating a resource's (tensor or buffer) memory will be aliased to an image
    FFX_RESOURCE_FLAGS_BUFFER_ALIASED = (1 << 2),  ///< A bit indicating a resource creates an aliased buffer
    FFX_RESOURCE_FLAGS_UNDEFINED      = (1 << 3),  ///< Special case flag used internally when importing resources that require additional setup
} FfxResourceFlags;

// An enumeration for different resource types
///
/// @ingroup SDKTypes
typedef enum FfxResourceType
{

    FFX_RESOURCE_TYPE_BUFFER,        ///< The resource is a buffer.
    FFX_RESOURCE_TYPE_TEXTURE1D,     ///< The resource is a 1-dimensional texture.
    FFX_RESOURCE_TYPE_TEXTURE2D,     ///< The resource is a 2-dimensional texture.
    FFX_RESOURCE_TYPE_TEXTURE_CUBE,  ///< The resource is a cube map.
    FFX_RESOURCE_TYPE_TEXTURE3D,     ///< The resource is a 3-dimensional texture.
    FFX_RESOURCE_TYPE_TENSOR,        ///< The resource is a tensor.
} FfxResourceType;

/// A structure describing a resource.
///
/// @ingroup SDKTypes
typedef struct FfxResourceDescription
{
    FfxResourceType  type;    ///< The type of the resource.
    FfxSurfaceFormat format;  ///< The surface format.
    union
    {
        uint32_t width;  ///< The width of the texture resource.
        uint32_t size;   ///< The size of the buffer resource.
    };

    union
    {
        uint32_t height;  ///< The height of the texture/tensor resource.
        uint32_t stride;  ///< The stride of the buffer resource.
    };

    union
    {
        uint32_t depth;      ///< Array-layer count for 1D/2D textures, exactly six layers for square cube textures, or spatial depth for 3D textures.
        uint32_t alignment;  ///< The alignment of the buffer resource.
        uint32_t channel;    ///< The channel count of the tensor resource.
    };

    uint32_t         mipCount;  ///< Number of mips, or 0 for a full chain derived only from the texture's spatial dimensions.
    FfxResourceFlags flags;     ///< A set of <c><i>FfxResourceFlags</i></c> flags.
    FfxResourceUsage usage;     ///< Resource usage flags.

    uint32_t batchSize;  ///< Only used by tensor resource.
    uint32_t shapeSize;  ///< Only used by tensor resource.

} FfxResourceDescription;

/// An outward facing structure containing a resource
///
/// @ingroup SDKTypes
typedef struct FfxResource
{
    void*                  resource;  ///< pointer to the resource.
    FfxResourceDescription description;
    FfxResourceStates      state;
    char                   name[FFX_RESOURCE_NAME_SIZE];  ///< (optional) Resource name.
} FfxResource;
