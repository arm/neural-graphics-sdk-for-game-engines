/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstddef>
#include <initializer_list>
#include <optional>

namespace vkb::core::detail
{
enum class GpuSelectionError
{
	None,
	IndexOutOfRange,
	IncompatibleSelection,
	NoCompatibleDevice
};

struct GpuSelectionResult
{
	std::size_t       index;
	GpuSelectionError error;
};

template <typename Families, typename Flags, typename Features>
bool has_required_device_capabilities(const Families &families, Flags required_flags, const Features &features)
{
	if (!features.fragmentStoresAndAtomics)
	{
		return false;
	}
	for (const auto &family : families)
	{
		if (family.queueCount > 0 && (family.queueFlags & required_flags) == required_flags)
		{
			return true;
		}
	}
	return false;
}

template <typename Devices, typename IsDiscrete, typename IsCompatible>
GpuSelectionResult select_gpu_index(
    const Devices &devices, std::optional<std::size_t> explicit_index,
    IsDiscrete is_discrete, IsCompatible is_compatible)
{
	if (explicit_index)
	{
		if (*explicit_index >= devices.size())
		{
			return {0, GpuSelectionError::IndexOutOfRange};
		}
		return is_compatible(devices[*explicit_index]) ?
                   GpuSelectionResult{*explicit_index, GpuSelectionError::None} :
                   GpuSelectionResult{0, GpuSelectionError::IncompatibleSelection};
	}
	for (bool prefer_discrete : {true, false})
	{
		for (std::size_t index = 0; index < devices.size(); ++index)
		{
			if (is_discrete(devices[index]) == prefer_discrete && is_compatible(devices[index]))
			{
				return {index, GpuSelectionError::None};
			}
		}
	}
	return {0, GpuSelectionError::NoCompatibleDevice};
}
}        // namespace vkb::core::detail
