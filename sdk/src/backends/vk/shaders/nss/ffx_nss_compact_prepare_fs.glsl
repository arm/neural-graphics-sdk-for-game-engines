/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#version 460
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_GOOGLE_include_directive : require

#define NSS_BIND_SRV_INPUT_DEPTH 1
#define NSS_BIND_SRV_INPUT_MOTION_VECTORS 2
#define NSS_BIND_UAV_DEPTH_TM1 3
#define NSS_BIND_CB_NSS 4

#include "nss/ffx_nss_compact_prepare.h"

void main()
{
    CompactPrepare(ivec2(gl_FragCoord.xy));
}
