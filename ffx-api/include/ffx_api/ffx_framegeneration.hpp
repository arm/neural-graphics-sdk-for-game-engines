// This file is part of the FidelityFX SDK.
//
// Copyright (C) 2024 Advanced Micro Devices, Inc.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
//
/*
 * SPDX-FileCopyrightText: Copyright 2025-2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "ffx_api.hpp"
#include "ffx_framegeneration.h"

// Helper types for header initialization. Api definition is in .h file.

namespace ffx
{
    template <>
    struct struct_type<ffxApiCreateContextDescFrameGeneration> : std::integral_constant<uint64_t, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION>
    {
    };

    struct CreateContextDescFrameGeneration : public InitHelper<ffxApiCreateContextDescFrameGeneration>
    {
    };

    template <>
    struct struct_type<ffxApiCreateContextDescFrameGenerationHdr> : std::integral_constant<uint64_t, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HDR>
    {
    };

    struct CreateContextDescFrameGenerationHdr : public InitHelper<ffxApiCreateContextDescFrameGenerationHdr>
    {
    };

    template <>
    struct struct_type<ffxApiConfigureDescFrameGeneration> : std::integral_constant<uint64_t, FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION>
    {
    };

    struct ConfigureDescFrameGeneration : public InitHelper<ffxApiConfigureDescFrameGeneration>
    {
    };

    template <>
    struct struct_type<ffxApiDispatchDescFrameGeneration> : std::integral_constant<uint64_t, FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION>
    {
    };

    struct DispatchDescFrameGeneration : public InitHelper<ffxApiDispatchDescFrameGeneration>
    {
    };

    template <>
    struct struct_type<ffxApiDispatchDescFrameGenerationPrepare> : std::integral_constant<uint64_t, FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE>
    {
    };

    struct DispatchDescFrameGenerationPrepare : public InitHelper<ffxApiDispatchDescFrameGenerationPrepare>
    {
    };

    template <>
    struct struct_type<ffxApiDispatchDescFrameGenerationPrepareHdr> : std::integral_constant<uint64_t, FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_HDR>
    {
    };

    struct DispatchDescFrameGenerationPrepareHdr : public InitHelper<ffxApiDispatchDescFrameGenerationPrepareHdr>
    {
    };

    template <>
    struct struct_type<ffxApiConfigureDescFrameGenerationKeyValue> : std::integral_constant<uint64_t, FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION_KEYVALUE>
    {
    };

    struct ConfigureDescFrameGenerationKeyValue : public InitHelper<ffxApiConfigureDescFrameGenerationKeyValue>
    {
    };

    template <>
    struct struct_type<ffxApiQueryDescFrameGenerationGetGPUMemoryUsage> : std::integral_constant<uint64_t, FFX_API_QUERY_DESC_TYPE_FG_GPU_MEMORY_USAGE>
    {
    };

    struct QueryDescFrameGenerationGetGPUMemoryUsage : public InitHelper<ffxApiQueryDescFrameGenerationGetGPUMemoryUsage>
    {
    };

    template <>
    struct struct_type<ffxApiQueryDescFrameGenerationGetCPUMemoryUsage> : std::integral_constant<uint64_t, FFX_API_QUERY_DESC_TYPE_FG_CPU_MEMORY_USAGE>
    {
    };

    struct QueryDescFrameGenerationGetCPUMemoryUsage : public InitHelper<ffxApiQueryDescFrameGenerationGetCPUMemoryUsage>
    {
    };

    template <>
    struct struct_type<ffxApiQueryDescFrameGenerationPrerequisites> : std::integral_constant<uint64_t, FFX_API_QUERY_DESC_TYPE_FG_PREREQUISITES>
    {
    };

    struct QueryDescFrameGenerationPrerequisites : public InitHelper<ffxApiQueryDescFrameGenerationPrerequisites>
    {
    };

}  // namespace ffx
