/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "common/dataset_metadata.h"

#include <iostream>

int main()
{
	vkb::sample::dataset::Config config{};
	const auto                   config_json = nlohmann::json::parse(R"({
		"ReverseZ": true, "FlipDepth": true, "MotionVectorsJitterCancellation": true,
		"Exposure": 2.0, "JitterScale": [-1, 1], "MotionVectorScale": [1, -1]
	})");
	if (vkb::sample::dataset::read_config(config_json, config) != nullptr ||
	    !config.override_reverse_z || !config.reverse_z ||
	    !config.flip_depth || !config.override_exposure || config.exposure != 2.0f ||
	    !config.override_motion_vectors_jitter_cancellation || !config.motion_vectors_jitter_cancellation ||
	    config.jitter_scale_x != -1.0f || config.motion_vector_scale_y != -1.0f)
		return 8;
	vkb::sample::dataset::Config revz_false{};
	if (vkb::sample::dataset::read_config(nlohmann::json::parse(R"({"ReverseZ": false, "FlipDepth": false})"), revz_false) != nullptr ||
	    !revz_false.override_reverse_z || revz_false.reverse_z || revz_false.flip_depth)
		return 16;

	// Verify loader depth-state resolution and independent depth-pixel transform:
	// explicit ReverseZ overrides decouple depth_inverted from FlipDepth; omitted ReverseZ preserves legacy XOR.
	for (bool seq_rev_z : {false, true})
	{
		const auto seq_json = nlohmann::json{{"ReverseZ", seq_rev_z}};
		for (bool flip : {false, true})
		{
			// Legacy behavior when ReverseZ is omitted from config.json
			vkb::sample::dataset::Config        legacy_cfg{};
			vkb::sample::dataset::DepthSettings legacy_depth{};
			if (vkb::sample::dataset::read_config(nlohmann::json{{"FlipDepth", flip}}, legacy_cfg) != nullptr ||
			    vkb::sample::dataset::resolve_depth_settings(seq_json, legacy_cfg, legacy_depth) != nullptr ||
			    legacy_depth.depth_inverted != (seq_rev_z ^ flip) ||
			    legacy_depth.flip_depth != flip)
				return 17;

			// Explicit ReverseZ override decouples depth_inverted from FlipDepth
			for (bool explicit_rev_z : {false, true})
			{
				vkb::sample::dataset::Config        decoupled_cfg{};
				vkb::sample::dataset::DepthSettings decoupled_depth{};
				if (vkb::sample::dataset::read_config(
				        nlohmann::json{{"ReverseZ", explicit_rev_z}, {"FlipDepth", flip}}, decoupled_cfg) != nullptr ||
				    vkb::sample::dataset::resolve_depth_settings(seq_json, decoupled_cfg, decoupled_depth) != nullptr ||
				    decoupled_depth.depth_inverted != explicit_rev_z ||
				    decoupled_depth.flip_depth != flip)
					return 18;
				const float transformed = vkb::sample::dataset::transform_depth_pixel(0.25f, decoupled_depth.flip_depth);
				if (transformed != (flip ? 0.75f : 0.25f))
					return 19;
			}
		}
	}
	// Missing sequence ReverseZ defaults to false; invalid non-boolean sequence ReverseZ fails unless overridden
	{
		vkb::sample::dataset::Config        cfg{};
		vkb::sample::dataset::DepthSettings depth{};
		if (vkb::sample::dataset::resolve_depth_settings(nlohmann::json::object(), cfg, depth) != nullptr ||
		    depth.depth_inverted || depth.flip_depth)
			return 20;
		if (vkb::sample::dataset::resolve_depth_settings(nlohmann::json{{"ReverseZ", "true"}}, cfg, depth) == nullptr)
			return 21;
		cfg.override_reverse_z = true;
		cfg.reverse_z          = true;
		if (vkb::sample::dataset::resolve_depth_settings(nlohmann::json{{"ReverseZ", "true"}}, cfg, depth) != nullptr ||
		    !depth.depth_inverted)
			return 22;
	}
	const char *invalid_configs[] = {
	    R"([])", R"({"ReverseZ": "false"})", R"({"FlipDepth": "true"})",
	    R"({"Exposure": 0})", R"({"Exposure": 1e100})",
	    R"({"MotionVectorsJitterCancellation": "false"})",
	    R"({"JitterScale": [1]})", R"({"JitterScale": [true, 1]})",
	    R"({"MotionVectorScale": [1e100, 1]})"};
	for (const char *entry : invalid_configs)
	{
		vkb::sample::dataset::Config invalid{};
		if (vkb::sample::dataset::read_config(nlohmann::json::parse(entry), invalid) == nullptr)
			return 9;
	}
	using vkb::sample::dataset::try_frame_index;
	using vkb::sample::dataset::try_scale_frame_value;
	const auto frames = nlohmann::json::parse(R"([
		{"FrameNumber": 2, "Reset": true},
		{"FrameNumber": 0},
		{"Frame": 1, "FrameNumber": 1}
	])");
	bool       resets[3]{};
	for (size_t position = 0; position < frames.size(); ++position)
	{
		size_t index = 0;
		if (!try_frame_index(frames[position], position, frames.size(), index))
			return 1;
		resets[index] = frames[position].value("Reset", false);
	}
	if (!resets[2] || resets[0] || resets[1])
		return 2;
	const char *invalid_frames[] = {
	    R"({"Frame": 1, "FrameNumber": 2})",
	    R"({"FrameNumber": -1})",
	    R"({"FrameNumber": 3})",
	    R"({"FrameNumber": 1.5})",
	    R"({"FrameNumber": true})",
	    R"({"FrameNumber": 18446744073709551615})"};
	for (const char *entry : invalid_frames)
	{
		size_t index = 0;
		if (try_frame_index(nlohmann::json::parse(entry), 0, 3, index))
			return 3;
	}
	size_t fallback = 0;
	if (!try_frame_index(nlohmann::json::object(), 2, 3, fallback) || fallback != 2)
		return 4;

	const float largest = std::numeric_limits<float>::max();
	float       scaled  = 0.0f;
	if (!try_scale_frame_value(-0.25f, -1.0f, 1920.0f, scaled) || scaled != 0.25f)
		return 5;
	if (!try_scale_frame_value(largest, 0.5f, 1.0f, scaled) || !std::isfinite(scaled))
		return 6;
	if (try_scale_frame_value(largest, 2.0f, 1.0f, scaled) ||
	    try_scale_frame_value(largest, 1.0f, 1920.0f, scaled) ||
	    try_scale_frame_value(std::numeric_limits<float>::infinity(), 0.0f, 1.0f, scaled))
		return 7;

	using vkb::sample::dataset::scale_factor_to_ratio_dir;
	using vkb::sample::dataset::select_ratio;
	if (scale_factor_to_ratio_dir(1.0f) != "x1" ||
	    scale_factor_to_ratio_dir(2.0f) != "x2" ||
	    scale_factor_to_ratio_dir(1.5f) != "x1_5")
		return 10;

	std::string ratio_dir;
	int         ratio_index = 0;
	const auto  x1_meta     = nlohmann::json::parse(R"({"UpscalingRatiosIndices": {"x1_index": 0}})");
	if (select_ratio(x1_meta, std::nullopt, ratio_dir, ratio_index) != nullptr ||
	    ratio_dir != "x1" || ratio_index != 0)
		return 11;
	if (select_ratio(x1_meta, 2.0f, ratio_dir, ratio_index) == nullptr)
		return 12;

	const auto multi_meta = nlohmann::json::parse(R"({"UpscalingRatiosIndices": {"x1_index": 0, "x2_index": 2, "x1_5_index": 1}})");
	if (select_ratio(multi_meta, std::nullopt, ratio_dir, ratio_index) != nullptr ||
	    ratio_dir != "x2" || ratio_index != 2)
		return 13;
	if (select_ratio(multi_meta, 1.5f, ratio_dir, ratio_index) != nullptr ||
	    ratio_dir != "x1_5" || ratio_index != 1)
		return 14;

	const auto no_x2_meta = nlohmann::json::parse(R"({"UpscalingRatiosIndices": {"x1_7_index": 2, "x1_5_index": 1}})");
	if (select_ratio(no_x2_meta, std::nullopt, ratio_dir, ratio_index) != nullptr ||
	    ratio_dir != "x1_5" || ratio_index != 1)
		return 15;

	std::cout << "Dataset metadata alias, reset mapping, ratio selection, and finite-product checks passed.\n";
	return 0;
}
