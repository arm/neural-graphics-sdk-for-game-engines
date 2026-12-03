/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

static constexpr std::size_t FFX_MAX_SHADER_SPECIALIZATION_CONSTANTS = std::numeric_limits<std::uint32_t>::digits;

struct FfxShaderSpecializationConstant
{
    std::uint32_t constantId;
    std::uint32_t value;
};

struct FfxShaderSpecialization
{
    FfxShaderSpecializationConstant constants[FFX_MAX_SHADER_SPECIALIZATION_CONSTANTS];
    std::uint32_t                   count;
};

template <std::size_t N>
static constexpr bool hasUniqueShaderSpecializationIds(const std::pair<std::uint32_t, std::uint32_t> (&bindings)[N])
{
    for (std::size_t i = 0; i < N; ++i)
    {
        for (std::size_t j = i + 1; j < N; ++j)
        {
            if (bindings[i].first == bindings[j].first)
                return false;
        }
    }
    return true;
}

template <std::size_t N>
static FfxShaderSpecialization makeShaderSpecialization(const std::pair<std::uint32_t, std::uint32_t> (&bindings)[N], std::uint32_t permutationOptions)
{
    static_assert(N <= FFX_MAX_SHADER_SPECIALIZATION_CONSTANTS, "Too many shader specialization constants");
    FfxShaderSpecialization specialization = {};
    specialization.count                   = static_cast<std::uint32_t>(N);
    for (std::size_t i = 0; i < N; ++i)
        specialization.constants[i] = {bindings[i].first, (permutationOptions & bindings[i].second) == bindings[i].second ? 1u : 0u};
    return specialization;
}
