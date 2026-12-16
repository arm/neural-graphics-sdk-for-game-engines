/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */
#version 450

precision highp float;

layout(location = 0) in  vec2 in_uv;
layout(location = 0) out vec4 o_color;

layout(set = 0, binding = 1) uniform sampler2D color_sampler;

layout(push_constant, std430) uniform DisplayHdrParams
{
	float exposure;
	uint  apply_tonemap;
	float reference_white_nits;
	uint  pq_enabled;
} params;

void main()
{
	vec3 col = max(texture(color_sampler, in_uv).rgb, vec3(0.0));
	if (params.pq_enabled != 0u)
	{
		vec3 p = pow(clamp(col, vec3(0.0), vec3(1.0)), vec3(32.0 / 2523.0));
		col = (10000.0 / params.reference_white_nits) *
		      pow(max(p - 3424.0 / 4096.0, vec3(0.0)) / (2413.0 / 128.0 - (2392.0 / 128.0) * p), vec3(16384.0 / 2610.0));
	}
	if (params.apply_tonemap != 0u)
	{
		vec3 exposed = col * params.exposure;
		col = clamp(exposed / (vec3(1.0) + exposed), vec3(0.0), vec3(1.0));
	}
	o_color = vec4(col, 1.0);
}
