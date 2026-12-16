/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "../framework/test_framework.h"

#include <ffx_api/ffx_api_resource_convert.h>

UNIT_TEST_CASE(resource_convert, texture_buffer_roundtrip)
{
    int         nativeResource = 0;
    FfxResource texture{};
    texture.resource              = &nativeResource;
    texture.state                 = FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ;
    texture.description.type      = FFX_RESOURCE_TYPE_TEXTURE2D;
    texture.description.format    = FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    texture.description.width     = 321;
    texture.description.height    = 123;
    texture.description.depth     = 6;
    texture.description.mipCount  = 4;
    texture.description.batchSize = 7;
    texture.description.shapeSize = 19;
    texture.name[0]               = 'T';

    const FfxApiResource apiTexture = ffxApiFromResource(texture);
    UNIT_TEST_CHECK(apiTexture.resource == texture.resource && apiTexture.state == FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    UNIT_TEST_CHECK(apiTexture.description.type == FFX_API_RESOURCE_TYPE_TEXTURE2D &&
                    apiTexture.description.format == FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT);
    UNIT_TEST_CHECK(apiTexture.description.width == 321 && apiTexture.description.height == 123 && apiTexture.description.depth == 6 &&
                    apiTexture.description.mipCount == 4);

    const FfxResource restoredTexture = ffxApiToResource(apiTexture);
    UNIT_TEST_CHECK(restoredTexture.resource == texture.resource && restoredTexture.state == texture.state);
    UNIT_TEST_CHECK(restoredTexture.description.type == texture.description.type && restoredTexture.description.format == texture.description.format);
    UNIT_TEST_CHECK(restoredTexture.description.width == 321 && restoredTexture.description.height == 123 && restoredTexture.description.depth == 6 &&
                    restoredTexture.description.mipCount == 4);
    UNIT_TEST_CHECK(restoredTexture.description.batchSize == 0 && restoredTexture.description.shapeSize == 0 && restoredTexture.name[0] == '\0');

    FfxApiResource buffer{};
    buffer.resource              = &nativeResource;
    buffer.state                 = FFX_API_RESOURCE_STATE_COPY_DEST;
    buffer.description.type      = FFX_API_RESOURCE_TYPE_BUFFER;
    buffer.description.format    = FFX_API_SURFACE_FORMAT_R32_UINT;
    buffer.description.size      = 1024;
    buffer.description.stride    = 16;
    buffer.description.alignment = 256;
    buffer.description.mipCount  = 1;

    const FfxResource hostBuffer = ffxApiToResource(buffer);
    UNIT_TEST_CHECK(hostBuffer.resource == buffer.resource && hostBuffer.state == FFX_RESOURCE_STATE_COPY_DEST);
    UNIT_TEST_CHECK(hostBuffer.description.type == FFX_RESOURCE_TYPE_BUFFER && hostBuffer.description.format == FFX_SURFACE_FORMAT_R32_UINT);
    UNIT_TEST_CHECK(hostBuffer.description.size == 1024 && hostBuffer.description.stride == 16 && hostBuffer.description.alignment == 256 &&
                    hostBuffer.description.mipCount == 1);
    const FfxApiResource restoredBuffer = ffxApiFromResource(hostBuffer);
    UNIT_TEST_CHECK(restoredBuffer.resource == buffer.resource && restoredBuffer.state == buffer.state);
    UNIT_TEST_CHECK(restoredBuffer.description.type == buffer.description.type && restoredBuffer.description.format == buffer.description.format);
    UNIT_TEST_CHECK(restoredBuffer.description.size == 1024 && restoredBuffer.description.stride == 16 && restoredBuffer.description.alignment == 256 &&
                    restoredBuffer.description.mipCount == 1);

    FfxResource tensor             = texture;
    tensor.description.type        = FFX_RESOURCE_TYPE_TENSOR;
    tensor.description.channel     = 11;
    const FfxApiResource apiTensor = ffxApiFromResource(tensor);
    UNIT_TEST_CHECK(apiTensor.resource == tensor.resource && apiTensor.state == FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    UNIT_TEST_CHECK(apiTensor.description.type == FFX_API_RESOURCE_TYPE_TENSOR && apiTensor.description.format == apiTexture.description.format);
    UNIT_TEST_CHECK(apiTensor.description.width == 321 && apiTensor.description.height == 123 && apiTensor.description.channel == 11 &&
                    apiTensor.description.mipCount == 4);
    const FfxResource restoredTensor = ffxApiToResource(apiTensor);
    UNIT_TEST_CHECK(restoredTensor.resource == tensor.resource && restoredTensor.state == tensor.state);
    UNIT_TEST_CHECK(restoredTensor.description.type == FFX_RESOURCE_TYPE_TENSOR && restoredTensor.description.format == tensor.description.format);
    UNIT_TEST_CHECK(restoredTensor.description.width == 321 && restoredTensor.description.height == 123 && restoredTensor.description.channel == 11 &&
                    restoredTensor.description.mipCount == 4);
    UNIT_TEST_CHECK(restoredTensor.description.batchSize == 0 && restoredTensor.description.shapeSize == 0);

    const FfxApiResource emptyApi  = ffxApiFromResource({});
    const FfxResource    emptyHost = ffxApiToResource({});
    UNIT_TEST_CHECK(emptyApi.resource == nullptr && emptyApi.state == 0 && emptyApi.description.size == 0);
    UNIT_TEST_CHECK(emptyHost.resource == nullptr && emptyHost.state == 0 && emptyHost.description.size == 0 && emptyHost.name[0] == '\0');

    FfxApiResource depthReadApi{};
    depthReadApi.state              = FFX_API_RESOURCE_STATE_DEPTH_STENCIL_READ;
    const FfxResource depthReadHost = ffxApiToResource(depthReadApi);
    UNIT_TEST_CHECK(depthReadHost.state == FFX_RESOURCE_STATE_DEPTH_STENCIL_READ);
    UNIT_TEST_CHECK(depthReadHost.state != FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT);
    UNIT_TEST_CHECK(ffxApiFromResource(depthReadHost).state == FFX_API_RESOURCE_STATE_DEPTH_STENCIL_READ);

    FfxResource depthAttachHost{};
    depthAttachHost.state               = FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT;
    const FfxApiResource depthAttachApi = ffxApiFromResource(depthAttachHost);
    UNIT_TEST_CHECK(depthAttachApi.state == static_cast<uint32_t>(FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT));
    UNIT_TEST_CHECK(ffxApiToResource(depthAttachApi).state == FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT);
    return true;
}

UNIT_TEST_CASE(resource_convert, flags_usage_projection)
{
    const struct
    {
        uint32_t         api;
        FfxResourceFlags host;
        FfxResourceFlags restoredHost;
    } flags[] = {
        {FFX_API_RESOURCE_FLAGS_NONE, FFX_RESOURCE_FLAGS_NONE, FFX_RESOURCE_FLAGS_NONE},
        {FFX_API_RESOURCE_FLAGS_ALIASABLE, FFX_RESOURCE_FLAGS_ALIASABLE, FFX_RESOURCE_FLAGS_ALIASABLE},
        {FFX_API_RESOURCE_FLAGS_UNDEFINED, FFX_RESOURCE_FLAGS_UNDEFINED, FFX_RESOURCE_FLAGS_UNDEFINED},
        {FFX_API_RESOURCE_FLAGS_ALIASABLE | FFX_API_RESOURCE_FLAGS_UNDEFINED,
         static_cast<FfxResourceFlags>(FFX_RESOURCE_FLAGS_ALIASABLE | FFX_RESOURCE_FLAGS_UNDEFINED),
         static_cast<FfxResourceFlags>(FFX_RESOURCE_FLAGS_ALIASABLE | FFX_RESOURCE_FLAGS_UNDEFINED)},
        {FFX_API_RESOURCE_FLAGS_NONE, FFX_RESOURCE_FLAGS_IMAGE_ALIASED, FFX_RESOURCE_FLAGS_NONE},
        {FFX_API_RESOURCE_FLAGS_NONE, FFX_RESOURCE_FLAGS_BUFFER_ALIASED, FFX_RESOURCE_FLAGS_NONE},
        {FFX_API_RESOURCE_FLAGS_ALIASABLE | FFX_API_RESOURCE_FLAGS_UNDEFINED,
         static_cast<FfxResourceFlags>(FFX_RESOURCE_FLAGS_ALIASABLE | FFX_RESOURCE_FLAGS_UNDEFINED | FFX_RESOURCE_FLAGS_IMAGE_ALIASED |
                                       FFX_RESOURCE_FLAGS_BUFFER_ALIASED),
         static_cast<FfxResourceFlags>(FFX_RESOURCE_FLAGS_ALIASABLE | FFX_RESOURCE_FLAGS_UNDEFINED)},
    };
    for (const auto& testCase : flags)
    {
        FfxResource host{};
        host.description.flags = testCase.host;
        UNIT_TEST_CHECK(ffxApiFromResource(host).description.flags == testCase.api);
        FfxApiResource api{};
        api.description.flags = testCase.api;
        UNIT_TEST_CHECK(ffxApiToResource(api).description.flags == testCase.restoredHost);
    }

    constexpr uint32_t sharedApiUsage = FFX_API_RESOURCE_USAGE_RENDERTARGET | FFX_API_RESOURCE_USAGE_UAV | FFX_API_RESOURCE_USAGE_DEPTHTARGET |
                                        FFX_API_RESOURCE_USAGE_INDIRECT | FFX_API_RESOURCE_USAGE_ARRAYVIEW | FFX_API_RESOURCE_USAGE_STENCILTARGET;
    constexpr uint32_t sharedHostUsage = FFX_RESOURCE_USAGE_RENDERTARGET | FFX_RESOURCE_USAGE_UAV | FFX_RESOURCE_USAGE_DEPTHTARGET |
                                         FFX_RESOURCE_USAGE_INDIRECT | FFX_RESOURCE_USAGE_ARRAYVIEW | FFX_RESOURCE_USAGE_STENCILTARGET;
    const struct
    {
        uint32_t api;
        uint32_t host;
    } usages[] = {
        {FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_RESOURCE_USAGE_READ_ONLY},
        {FFX_API_RESOURCE_USAGE_RENDERTARGET, FFX_RESOURCE_USAGE_RENDERTARGET},
        {FFX_API_RESOURCE_USAGE_UAV, FFX_RESOURCE_USAGE_UAV},
        {FFX_API_RESOURCE_USAGE_DEPTHTARGET, FFX_RESOURCE_USAGE_DEPTHTARGET},
        {FFX_API_RESOURCE_USAGE_INDIRECT, FFX_RESOURCE_USAGE_INDIRECT},
        {FFX_API_RESOURCE_USAGE_ARRAYVIEW, FFX_RESOURCE_USAGE_ARRAYVIEW},
        {FFX_API_RESOURCE_USAGE_STENCILTARGET, FFX_RESOURCE_USAGE_STENCILTARGET},
        {sharedApiUsage, sharedHostUsage},
    };
    for (const auto& testCase : usages)
    {
        FfxApiResource api{};
        api.description.usage = testCase.api | FFX_API_RESOURCE_USAGE_DATA_GRAPH;
        UNIT_TEST_CHECK(ffxApiToResource(api).description.usage == testCase.host);
        FfxResource host{};
        host.description.usage = static_cast<FfxResourceUsage>(testCase.host | FFX_RESOURCE_USAGE_DCC_RENDERTARGET);
        UNIT_TEST_CHECK(ffxApiFromResource(host).description.usage == testCase.api);
    }
    return true;
}
