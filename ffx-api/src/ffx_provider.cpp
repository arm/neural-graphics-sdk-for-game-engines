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

#include "ffx_provider.h"

static constexpr const char* ffxLogComponentName()
{
    return "API provider";
}

#include "ffx_provider_external.h"
#if defined(FFX_FI)
#include "ffx_provider_framegeneration.h"
#if defined(FFX_BACKEND_VK)
#include "vk/ffx_provider_framegenerationswapchain_vk.h"
#include "vk/ffx_provider_layer_vk.h"
#elif defined(FFX_BACKEND_DX12)
#include "dx12/ffx_provider_framegenerationswapchain_dx12.h"
#include <d3d12.h>
#else
#error "FFX_BACKEND_DX12 must be defined if FFX_BACKEND_VK is not defined"
#endif  // FFX_BACKEND_VK
#endif

#if defined(FFX_NSS)
#include "ffx_provider_nss.h"
#endif

#include <array>
#include <initializer_list>
#include <optional>

static constexpr std::initializer_list<ffxProvider*> providers = {
#if defined(FFX_FI)
    &ffxProvider_FrameGeneration::Instance,
#if defined(FFX_BACKEND_VK)
    &ffxProvider_FrameGenerationSwapChain_VK::Instance,
    &ffxProvider_Layer_VK::Instance,
#else
    &ffxProvider_FrameGenerationSwapChain_DX12::Instance,
#endif  // FFX_BACKEND_DX12
#endif
#if defined(FFX_NSS)
    &ffxProvider_Nss::Instance,
#endif
};
static std::array<std::optional<ffxProviderExternal>, 10> externalProviders = {};

const ffxProvider* GetffxProvider(ffxStructType_t descType, uint64_t overrideId, void* device)
{
    for (const auto* provider : providers)
    {
        if (provider->GetId() == overrideId || (overrideId == 0 && provider->CanProvide(descType)))
            return provider;
    }

    return nullptr;
}

const ffxProvider* GetAssociatedProvider(ffxContext* context)
{
    const InternalContextHeader* hdr      = (const InternalContextHeader*)(*context);
    const ffxProvider*           provider = hdr->provider;
    return provider;
}

uint64_t GetProviderCount(ffxStructType_t descType, void* device)
{
    return GetProviderVersions(descType, device, UINT64_MAX, nullptr, nullptr);
}

uint64_t GetProviderVersions(ffxStructType_t descType, void* device, uint64_t capacity, uint64_t* versionIds, const char** versionNames)
{
    uint64_t count = 0;

    for (const auto* provider : providers)
    {
        if (count >= capacity)
            break;
        if (provider->CanProvide(descType))
        {
            auto index = count;
            count++;
            if (versionIds)
                versionIds[index] = provider->GetId();
            if (versionNames)
                versionNames[index] = provider->GetVersionName();
        }
    }

    return count;
}
