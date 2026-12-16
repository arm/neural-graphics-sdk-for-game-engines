/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#ifndef FFX_FRAMEINTERPOLATION_HDR_MATH_H
#define FFX_FRAMEINTERPOLATION_HDR_MATH_H

FfxBoolean HdrEnabled()
{
    return FFX_ARM_FRAMEINTERPOLATION_OPTION_HDR_ENABLED != 0u;
}

FfxBoolean HdrPqEnabled()
{
    return FFX_ARM_FRAMEINTERPOLATION_OPTION_HDR_PQ_ENABLED != 0u;
}

FfxFloat32x3 HdrDecode(FfxFloat32x3 color)
{
    if (!HdrPqEnabled())
        return color;
    FfxFloat32x3 p    = pow(clamp(color, FfxFloat32x3(0.0), FfxFloat32x3(1.0)), FfxFloat32x3(32.0 / 2523.0));
    FfxFloat32x3 nits = 10000.0 * pow(max(p - 3424.0 / 4096.0, FfxFloat32x3(0.0)) / (2413.0 / 128.0 - (2392.0 / 128.0) * p), FfxFloat32x3(16384.0 / 2610.0));
    return nits / cbFI._HdrReferenceWhiteNits;
}

FfxFloat32x3 HdrEncode(FfxFloat32x3 linear)
{
    if (!HdrPqEnabled())
        return linear;
    FfxFloat32x3 p = pow(clamp(linear * (cbFI._HdrReferenceWhiteNits / 10000.0), FfxFloat32x3(0.0), FfxFloat32x3(1.0)), FfxFloat32x3(2610.0 / 16384.0));
    return pow((3424.0 / 4096.0 + (2413.0 / 128.0) * p) / (1.0 + (2392.0 / 128.0) * p), FfxFloat32x3(2523.0 / 32.0));
}

FfxFloat32x3 HdrMap(FfxFloat32x3 linear)
{
    FfxFloat32x3 exposed = clamp(linear, FfxFloat32x3(0.0), FfxFloat32x3(cbFI._HdrExposure.z)) * cbFI._HdrExposure.x;
    return Tonemap(exposed);
}

FfxFloat32x3 HdrInverse(FfxFloat32x3 mapped)
{
    mapped                    = clamp(mapped, FfxFloat32x3(0.0), FfxFloat32x3(cbFI._HdrExposure.w));
    FfxFloat32x3 exposed      = InverseTonemap(mapped);
    FfxFloat32   exposedLimit = cbFI._HdrExposure.z * cbFI._HdrExposure.x;
    return clamp(min(exposed, FfxFloat32x3(exposedLimit)) * cbFI._HdrExposure.y, FfxFloat32x3(0.0), FfxFloat32x3(cbFI._HdrExposure.z));
}

#endif
