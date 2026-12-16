/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

#include <json.hpp>

namespace vkb::sample::dataset
{
// Dataset ratio directories encode the decimal scale with an underscore, for
// example 1.0 -> "x1", 2.0 -> "x2", and 1.5 -> "x1_5".
inline std::string scale_factor_to_ratio_dir(float scale_factor)
{
	std::ostringstream stream;
	stream.imbue(std::locale::classic());
	stream << std::fixed << std::setprecision(6) << scale_factor;
	std::string ratio = stream.str();
	while (!ratio.empty() && ratio.back() == '0')
		ratio.pop_back();
	if (!ratio.empty() && ratio.back() == '.')
		ratio.pop_back();
	std::replace(ratio.begin(), ratio.end(), '.', '_');
	return "x" + ratio;
}

inline const char *select_ratio(const nlohmann::json &metadata,
                                std::optional<float>  requested_scale,
                                std::string          &ratio_dir,
                                int                  &ratio_index)
{
	if (!metadata.contains("UpscalingRatiosIndices") || !metadata.at("UpscalingRatiosIndices").is_object() ||
	    metadata.at("UpscalingRatiosIndices").empty())
		return "Missing or empty UpscalingRatiosIndices";
	const auto &ratios = metadata.at("UpscalingRatiosIndices");

	auto selected = ratios.find(scale_factor_to_ratio_dir(requested_scale.value_or(2.0f)) + "_index");
	if (selected == ratios.end() && !requested_scale.has_value())
	{
		for (auto it = ratios.begin(); it != ratios.end(); ++it)
		{
			if (!it.value().is_number_integer())
				return "Invalid ratio index in UpscalingRatiosIndices";
			if (selected == ratios.end() || it.value() < selected.value())
				selected = it;
		}
	}
	if (selected == ratios.end())
		return "Requested scale factor is not declared in UpscalingRatiosIndices";

	constexpr std::string_view suffix = "_index";
	const std::string         &key    = selected.key();
	if (!selected.value().is_number_integer() || selected.value() < 0 ||
	    key.size() <= suffix.size() || std::string_view(key).substr(key.size() - suffix.size()) != suffix)
		return "Invalid ratio entry in UpscalingRatiosIndices";

	ratio_dir   = key.substr(0, key.size() - suffix.size());
	ratio_index = selected.value().get<int>();
	return nullptr;
}

struct Config
{
	bool  override_reverse_z{false};
	bool  reverse_z{false};
	bool  flip_depth{false};
	bool  override_motion_vectors_jitter_cancellation{false};
	bool  motion_vectors_jitter_cancellation{false};
	bool  override_exposure{false};
	float exposure{1.0f};
	float jitter_scale_x{1.0f};
	float jitter_scale_y{1.0f};
	float motion_vector_scale_x{1.0f};
	float motion_vector_scale_y{1.0f};
};

inline bool try_config_pair(const nlohmann::json &value, float &x, float &y)
{
	if (!value.is_array() || value.size() != 2 || !value[0].is_number() || !value[1].is_number())
		return false;
	x = value[0].get<float>();
	y = value[1].get<float>();
	return std::isfinite(x) && std::isfinite(y);
}

// Parsing exceptions are reported by the sample with its config path.
inline const char *read_config(const nlohmann::json &root, Config &config)
{
	if (!root.is_object())
		return "Config must be a JSON object";
	if (root.contains("ReverseZ"))
	{
		if (!root.at("ReverseZ").is_boolean())
			return "ReverseZ must be boolean";
		config.override_reverse_z = true;
		config.reverse_z          = root.at("ReverseZ").get<bool>();
	}
	if (root.contains("FlipDepth"))
	{
		if (!root.at("FlipDepth").is_boolean())
			return "FlipDepth must be boolean";
		config.flip_depth = root.at("FlipDepth").get<bool>();
	}
	if (root.contains("MotionVectorsJitterCancellation"))
	{
		if (!root.at("MotionVectorsJitterCancellation").is_boolean())
			return "MotionVectorsJitterCancellation must be boolean";
		config.override_motion_vectors_jitter_cancellation = true;
		config.motion_vectors_jitter_cancellation          = root.at("MotionVectorsJitterCancellation").get<bool>();
	}
	if (root.contains("Exposure"))
	{
		config.override_exposure = true;
		config.exposure          = root.at("Exposure").get<float>();
		if (!std::isfinite(config.exposure) || config.exposure <= 0.0f)
			return "Exposure must be finite and greater than zero";
	}
	if (root.contains("JitterScale") && !try_config_pair(root["JitterScale"], config.jitter_scale_x, config.jitter_scale_y))
		return "JitterScale must be an array of two finite numbers";
	if (root.contains("MotionVectorScale") && !try_config_pair(root["MotionVectorScale"], config.motion_vector_scale_x, config.motion_vector_scale_y))
		return "MotionVectorScale must be an array of two finite numbers";
	return nullptr;
}

struct DepthSettings
{
	bool                depth_inverted{false};
	bool                flip_depth{false};
	std::optional<bool> depth_infinite{};
};

// Resolves effective SDK depth_inverted state, EXR depth-pixel flip action,
// and optional sequence-level DepthInfinite declaration. When
// config.override_reverse_z is true, ReverseZ is independent of FlipDepth; when
// omitted, FlipDepth preserves legacy sequence.ReverseZ XOR FlipDepth.
inline const char *resolve_depth_settings(const nlohmann::json &sequence_root,
                                          const Config         &config,
                                          DepthSettings        &settings)
{
	settings.flip_depth = config.flip_depth;
	if (sequence_root.contains("DepthInfinite"))
	{
		if (!sequence_root.at("DepthInfinite").is_boolean())
			return "sequence DepthInfinite must be boolean";
		settings.depth_infinite = sequence_root.at("DepthInfinite").get<bool>();
	}
	else
	{
		settings.depth_infinite = std::nullopt;
	}
	if (config.override_reverse_z)
	{
		settings.depth_inverted = config.reverse_z;
		return nullptr;
	}
	if (sequence_root.contains("ReverseZ") && !sequence_root.at("ReverseZ").is_boolean())
		return "sequence ReverseZ must be boolean";
	const bool base_rev_z   = sequence_root.value("ReverseZ", false);
	settings.depth_inverted = base_rev_z ^ config.flip_depth;
	return nullptr;
}

// Resolves per-frame camera_far and infinite-depth state. Authoritative
// DepthInfinite=true sets infinite depth regardless of CameraFarPlane/FarPlane;
// DepthInfinite=false requires a positive finite CameraFarPlane (or FarPlane
// fallback); omitted DepthInfinite preserves legacy negative-far inference.
inline const char *resolve_camera_far(const nlohmann::json &sequence_root,
                                      const nlohmann::json &frame,
                                      std::optional<bool>   declared_depth_infinite,
                                      float                &camera_far,
                                      bool                 &frame_depth_infinite)
{
	if (declared_depth_infinite.has_value() && *declared_depth_infinite)
	{
		camera_far           = (std::numeric_limits<float>::max)();
		frame_depth_infinite = true;
		return nullptr;
	}

	const nlohmann::json *far_json = nullptr;
	if (frame.contains("CameraFarPlane"))
		far_json = &frame.at("CameraFarPlane");
	else if (sequence_root.contains("FarPlane"))
		far_json = &sequence_root.at("FarPlane");

	if (far_json == nullptr)
	{
		if (declared_depth_infinite.has_value())
			return "finite depth requires positive CameraFarPlane or FarPlane";
		camera_far           = (std::numeric_limits<float>::max)();
		frame_depth_infinite = true;
		return nullptr;
	}

	if (!far_json->is_number())
		return "CameraFarPlane/FarPlane must be numeric";

	const float raw_far = far_json->get<float>();
	if (!std::isfinite(raw_far))
		return "CameraFarPlane/FarPlane must be finite";

	if (raw_far < 0.0f)
	{
		if (declared_depth_infinite.has_value() && !*declared_depth_infinite)
			return "negative CameraFarPlane/FarPlane conflicts with DepthInfinite=false";
		camera_far           = (std::numeric_limits<float>::max)();
		frame_depth_infinite = true;
		return nullptr;
	}

	if (raw_far <= 0.0f)
		return "finite depth requires positive CameraFarPlane or FarPlane";

	camera_far           = raw_far;
	frame_depth_infinite = false;
	return nullptr;
}

inline float transform_depth_pixel(float depth, bool flip_depth)
{
	return flip_depth ? (1.0f - depth) : depth;
}

inline bool try_frame_index(const nlohmann::json &frame, size_t fallback, size_t frame_count, size_t &index)
{
	const bool has_frame  = frame.contains("Frame");
	const bool has_number = frame.contains("FrameNumber");
	if ((has_frame && !frame["Frame"].is_number_unsigned()) ||
	    (has_number && !frame["FrameNumber"].is_number_unsigned()) ||
	    (has_frame && has_number && frame["Frame"] != frame["FrameNumber"]))
		return false;
	if (!has_frame && !has_number)
	{
		index = fallback;
		return index < frame_count;
	}
	const auto value = frame[has_frame ? "Frame" : "FrameNumber"].get<std::uint64_t>();
	if (value >= frame_count)
		return false;
	index = static_cast<size_t>(value);
	return true;
}

inline bool try_scale_frame_value(float value, float multiplier, float pixels_per_unit, float &scaled)
{
	const double result       = static_cast<double>(value) * multiplier;
	const double pixel_result = result * pixels_per_unit;
	if (!std::isfinite(result) || !std::isfinite(pixel_result) ||
	    std::abs(result) > (std::numeric_limits<float>::max)() ||
	    std::abs(pixel_result) > (std::numeric_limits<float>::max)())
		return false;
	const float converted = static_cast<float>(result);
	if (!std::isfinite(converted * pixels_per_unit))
		return false;
	scaled = converted;
	return true;
}
}        // namespace vkb::sample::dataset
