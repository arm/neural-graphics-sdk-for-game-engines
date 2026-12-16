/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <FidelityFX/host/ffx_frameinterpolation.h>

#include <algorithm>
#include <cmath>
#include <limits>

struct FfxFrameInterpolationHdrExposure
{
    float exposure;
    float inverseExposure;
    float sourceLimit;
    float mappedLimit;
};

inline bool ffxFrameInterpolationIsPackedHdrFormat(FfxSurfaceFormat format)
{
    return format == FFX_SURFACE_FORMAT_B10G10R10A2_UNORM || format == FFX_SURFACE_FORMAT_R10G10B10A2_UNORM;
}

inline bool ffxFrameInterpolationIsSupportedHdrFormat(FfxSurfaceFormat format)
{
    return format == FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT || ffxFrameInterpolationIsPackedHdrFormat(format);
}

inline const char* ffxFrameInterpolationValidateHdr(bool hdrEnabled, const FfxFrameInterpolationHdrDescription* hdr)
{
    if (!hdr)
        return nullptr;
    if (!hdrEnabled)
        return "HDR configuration requires ENABLE_HIGH_DYNAMIC_RANGE";
    if (hdr->colorEncoding != FFX_FRAMEINTERPOLATION_COLOR_ENCODING_LINEAR && hdr->colorEncoding != FFX_FRAMEINTERPOLATION_COLOR_ENCODING_PQ_ST2084)
        return "HDR color encoding must be LINEAR or PQ_ST2084";
    if (hdr->colorEncoding == FFX_FRAMEINTERPOLATION_COLOR_ENCODING_PQ_ST2084 &&
        (!std::isfinite(hdr->referenceWhiteNits) || hdr->referenceWhiteNits <= 0.0f || 10000.0 / hdr->referenceWhiteNits > 65504.0))
        return "PQ referenceWhiteNits must be finite and positive, with 10000 nits representable in R16G16B16A16_FLOAT history";
    return nullptr;
}

inline const char* ffxFrameInterpolationResolveHdrExposure(bool                                              hdrEnabled,
                                                           const FfxFrameInterpolationHdrPrepareDescription* hdr,
                                                           FfxFrameInterpolationHdrExposure&                 out,
                                                           bool&                                             usedDefault,
                                                           FfxSurfaceFormat                           backBufferFormat = FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT,
                                                           const FfxFrameInterpolationHdrDescription* configuration    = nullptr)
{
    if (hdr && !hdrEnabled)
        return "HDR exposure requires ENABLE_HIGH_DYNAMIC_RANGE";
    if (hdr && !std::isfinite(hdr->exposure))
        return "HDR exposure must be finite";

    usedDefault           = hdrEnabled && (!hdr || hdr->exposure <= 0.0f);
    const float  exposure = !hdrEnabled ? 1.0f : (usedDefault ? static_cast<float>(std::exp(2.0)) : hdr->exposure);
    const double inverse  = 1.0 / static_cast<double>(exposure);
    if (inverse > std::numeric_limits<float>::max() || inverse < std::numeric_limits<float>::min())
        return "HDR exposure must have a finite normal positive FP32 reciprocal";

    const bool       pq           = configuration && configuration->colorEncoding == FFX_FRAMEINTERPOLATION_COLOR_ENCODING_PQ_ST2084;
    const double     formatLimit  = pq ? 10000.0 / configuration->referenceWhiteNits : ffxFrameInterpolationIsPackedHdrFormat(backBufferFormat) ? 1.0 : 65504.0;
    constexpr double workingLimit = 65504.0;
    const double     sourceLimit  = std::min(formatLimit, workingLimit / static_cast<double>(exposure));
    float            sourceLimitFp32 = static_cast<float>(sourceLimit);
    // Rounding the upper bound upward could overflow the exposed working range of the output format.
    if (static_cast<double>(sourceLimitFp32) > sourceLimit)
        sourceLimitFp32 = std::nextafter(sourceLimitFp32, 0.0f);

    const double mappedLimit     = workingLimit / (1.0 + workingLimit);
    float        mappedLimitFp32 = static_cast<float>(mappedLimit);
    if (static_cast<double>(mappedLimitFp32) > mappedLimit)
        mappedLimitFp32 = std::nextafter(mappedLimitFp32, 0.0f);

    out = {exposure, static_cast<float>(inverse), sourceLimitFp32, mappedLimitFp32};
    return nullptr;
}
