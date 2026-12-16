/* Copyright (c) 2026, Arm Limited and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 the "License";
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "dataset_loader.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>

// nlohmann/json is available through tinygltf (framework -> third_party -> tinygltf -> json.hpp).
#include <json.hpp>
using json = nlohmann::json;

#include "common/exr_image.h"
#include "core/util/logging.hpp"

bool NFRUDatasetLoader::init(vkb::core::DeviceC &device,
                             const std::string &dataset_dir, const std::string &dataset_sequence,
                             uint32_t swapchain_count, const std::string &config_path_arg,
                             std::optional<float> scale_factor, bool hdr_enabled,
                             std::optional<float> exposure_override,
                             std::optional<float> alternate_exposure,
                             VkFormat             hdr_color_format,
                             float                pq_reference_white_nits)
{
	hdr_enabled_      = hdr_enabled;
	hdr_color_format_ = hdr_color_format;
	pq_reference_white_nits_ = pq_reference_white_nits;
	auto is_valid_exposure = [](float value) {
		return std::isfinite(value) && value > 0.0f && std::isfinite(1.0f / value);
	};
	if (exposure_override.has_value() && !is_valid_exposure(*exposure_override))
	{
		LOGE("Invalid NFRU exposure override (must be finite and greater than zero): {}", *exposure_override);
		return false;
	}
	if (alternate_exposure.has_value() && !is_valid_exposure(*alternate_exposure))
	{
		LOGE("Invalid NFRU alternate exposure override (must be finite and greater than zero): {}", *alternate_exposure);
		return false;
	}
	std::string config_path = config_path_arg.empty() ? (dataset_dir + "/config.json") : config_path_arg;
	if (!config_path_arg.empty() && !std::filesystem::exists(config_path) && std::filesystem::path(config_path_arg).is_relative())
	{
		const std::filesystem::path candidate = std::filesystem::path(dataset_dir) / config_path_arg;
		if (std::filesystem::exists(candidate))
			config_path = candidate.string();
	}

	if (!std::filesystem::exists(config_path))
	{
		if (!config_path_arg.empty())
		{
			LOGE("Cannot find NFRU dataset config: {}", config_path);
			return false;
		}
		LOGI("NFRU dataset config not found; using sample defaults: {}", config_path);
	}
	else
	{
		std::ifstream config_stream(config_path);
		if (!config_stream.is_open())
		{
			LOGE("Cannot open NFRU dataset config: {}", config_path);
			return false;
		}
		try
		{
			const json root = json::parse(config_stream);
			if (const char *error = vkb::sample::dataset::read_config(root, config_))
			{
				LOGE("Invalid NFRU dataset config {}: {}", config_path, error);
				return false;
			}
			if (root.contains("Tonemap"))
				config_.apply_tonemap = root.at("Tonemap").get<bool>();
			if (root.contains("TransposeViewProjectionOnLoad"))
				config_.transpose_view_projection = root.at("TransposeViewProjectionOnLoad").get<bool>();
		}
		catch (const json::exception &exception)
		{
			LOGE("Failed to parse NFRU dataset config {}: {}", config_path, exception.what());
			return false;
		}
		LOGI("Loaded NFRU dataset overrides: {}", config_path);
	}
	if (hdr_enabled_)
		config_.apply_tonemap = false;
	const std::string sequence_json = dataset_dir + "/" + dataset_sequence + ".json";
	std::ifstream     sequence_stream(sequence_json);
	if (!sequence_stream.is_open())
	{
		LOGE("Cannot open sequence JSON: {}", sequence_json);
		return false;
	}

	json root;
	int  ratio_index = 0;
	try
	{
		root = json::parse(sequence_stream);
		const std::string encoding = root.value("GTColorSpace", std::string{});
		if (hdr_enabled_ && encoding == "PQ_ST2084")
		{
			source_pq_reference_white_nits_ = root.at("ReferenceWhiteNits").get<float>();
			if (!std::isfinite(source_pq_reference_white_nits_) || source_pq_reference_white_nits_ <= 0.0f)
			{
				LOGE("PQ dataset requires finite positive ReferenceWhiteNits: {}", sequence_json);
				return false;
			}
		}
		else if (hdr_enabled_ && encoding != "Linear")
		{
			LOGE("HDR NFRU replay requires GTColorSpace=Linear or PQ_ST2084: {}", sequence_json);
			return false;
		}
		if (const char *error = vkb::sample::dataset::select_ratio(root, scale_factor, ratio_dir_, ratio_index))
		{
			LOGE("Invalid NFRU dataset ratio in {}: {}", sequence_json, error);
			return false;
		}
	}
	catch (const json::exception &exception)
	{
		LOGE("Failed to parse NFRU sequence JSON '{}': {}", sequence_json, exception.what());
		return false;
	}

	color_dir_  = dataset_dir + "/ground_truth/" + dataset_sequence;
	depth_dir_  = dataset_dir + "/" + ratio_dir_ + "/depth/" + dataset_sequence;
	motion_dir_ = dataset_dir + "/" + ratio_dir_ + "/motion_m2/" + dataset_sequence;
	// Fall back to motion_t-2 when motion_m2 is absent.
	if (!std::filesystem::exists(motion_dir_))
		motion_dir_ = dataset_dir + "/" + ratio_dir_ + "/motion_t-2/" + dataset_sequence;

	if (!std::filesystem::is_directory(color_dir_))
	{
		LOGE("Missing NFRU dataset color directory: {}", color_dir_);
		return false;
	}
	if (!std::filesystem::is_directory(depth_dir_))
	{
		LOGE("Missing NFRU dataset depth directory: {}", depth_dir_);
		return false;
	}
	if (!std::filesystem::is_directory(motion_dir_))
	{
		LOGE("Missing NFRU dataset motion directory: {}", motion_dir_);
		return false;
	}

	LOGI("DatasetLoader: dir={}, sequence={}, ratio={}", dataset_dir, dataset_sequence, ratio_dir_);
	LOGI("  color_dir = {}", color_dir_);
	LOGI("  depth_dir = {}", depth_dir_);
	LOGI("  motion_dir = {}", motion_dir_);
	std::string exposure_source = exposure_override.has_value() ?
                                      ("CLI " + std::to_string(*exposure_override)) :
                                      (config_.override_exposure ? std::to_string(config_.exposure) : "sequence JSON");
	if (alternate_exposure.has_value())
		exposure_source += " (alt " + std::to_string(*alternate_exposure) + ")";
	const std::string reverse_z_source =
	    config_.override_reverse_z ? (config_.reverse_z ? "true" : "false") : "sequence JSON";
	LOGI("  options: tonemap={}, exposure={}, flipDepth={}, reverseZ={}, jitterScale=[{}, {}], motionVectorScale=[{}, {}], transposeViewProjectionOnLoad={}",
	     config_.apply_tonemap, exposure_source, config_.flip_depth, reverse_z_source,
	     config_.jitter_scale_x, config_.jitter_scale_y,
	     config_.motion_vector_scale_x, config_.motion_vector_scale_y,
	     config_.transpose_view_projection);

	char path_buffer[512];
	snprintf(path_buffer, sizeof(path_buffer), "%s/%04d.exr", color_dir_.c_str(), 0);
	const bool display_extent_loaded = vkb::sample::exr::probe_extent(path_buffer, display_size_);
	snprintf(path_buffer, sizeof(path_buffer), "%s/%04d.exr", depth_dir_.c_str(), 0);
	const bool render_extent_loaded = vkb::sample::exr::probe_extent(path_buffer, render_size_);

	if (!display_extent_loaded || !render_extent_loaded || display_size_.width == 0 || render_size_.width == 0)
	{
		LOGE("Failed to probe EXR dimensions (color: {}x{}, depth: {}x{})",
		     display_size_.width, display_size_.height, render_size_.width, render_size_.height);
		return false;
	}

	try
	{
		frame_rate_hz_ = root.value("EmulatedFramerate", 60.0f);
		vkb::sample::dataset::DepthSettings depth_settings{};
		if (const char *error = vkb::sample::dataset::resolve_depth_settings(root, config_, depth_settings))
		{
			LOGE("NFRU {}: {}", error, sequence_json);
			return false;
		}
		depth_inverted_ = depth_settings.depth_inverted;
		if (root.contains("MotionVectorsJitterCancellation") && !root.at("MotionVectorsJitterCancellation").is_boolean())
		{
			LOGE("NFRU sequence MotionVectorsJitterCancellation must be boolean: {}", sequence_json);
			return false;
		}
		motion_vectors_jitter_cancellation_ = config_.override_motion_vectors_jitter_cancellation ?
                                                  config_.motion_vectors_jitter_cancellation :
                                                  root.value("MotionVectorsJitterCancellation", false);
		LOGI("NFRU dataset: motionVectorsJitterCancellation={}, FlipDepth={}, depthInverted={}, transposeViewProjection={}",
		     motion_vectors_jitter_cancellation_, config_.flip_depth, depth_inverted_, config_.transpose_view_projection);

		const float root_near = root.value("NearPlane", 10.0f);

		if (!root.contains("Frames") || !root["Frames"].is_array() || root["Frames"].empty())
		{
			LOGE("NFRU dataset sequence has no Frames array: {}", sequence_json);
			return false;
		}
		const auto &json_frames = root["Frames"];
		frames_.resize(json_frames.size());
		const bool        has_frame_indices = json_frames[0].contains("Frame") || json_frames[0].contains("FrameNumber");
		std::vector<bool> frame_seen(json_frames.size(), false);
		bool              depth_convention_initialized = false;

		for (size_t frame_index = 0; frame_index < json_frames.size(); ++frame_index)
		{
			const auto &json_frame           = json_frames[frame_index];
			size_t      metadata_frame_index = 0;
			if ((json_frame.contains("Frame") || json_frame.contains("FrameNumber")) != has_frame_indices ||
			    !vkb::sample::dataset::try_frame_index(json_frame, frame_index, frames_.size(), metadata_frame_index))
			{
				LOGE("NFRU sequence has inconsistent Frame metadata at entry {}: {}", frame_index, sequence_json);
				return false;
			}
			if (metadata_frame_index >= frames_.size() || frame_seen[metadata_frame_index])
			{
				LOGE("NFRU sequence has duplicate or out-of-range Frame index {}: {}", metadata_frame_index, sequence_json);
				return false;
			}
			frame_seen[metadata_frame_index]       = true;
			auto &      frame_data                 = frames_[metadata_frame_index];
			const float default_frame_time_delta   = (frame_rate_hz_ > 0) ? (1000.0f / frame_rate_hz_) : 1.0f;
			frame_data.frame_time_delta_ms         = (default_frame_time_delta > 1.0f) ? default_frame_time_delta : 1.0f;
			frame_data.motion_vector_scale_x       = -static_cast<float>(render_size_.width);
			frame_data.motion_vector_scale_y       = -static_cast<float>(render_size_.height);
			frame_data.view_space_to_meters_factor = 1.0f;
			frame_data.reset                       = json_frame.value("Reset", metadata_frame_index == 0) || metadata_frame_index == 0;
			frame_data.fov_y                       = json_frame.value("FovY", 0.75f);
			frame_data.camera_near                 = json_frame.value("CameraNearPlane", root_near);
			bool frame_depth_infinite              = false;
			if (const char *error = vkb::sample::dataset::resolve_camera_far(
			        root, json_frame, depth_settings.depth_infinite, frame_data.camera_far, frame_depth_infinite))
			{
				LOGE("NFRU frame {} {}: {}", metadata_frame_index, error, sequence_json);
				return false;
			}
			if (!depth_convention_initialized)
			{
				depth_infinite_              = frame_depth_infinite;
				depth_convention_initialized = true;
			}
			else if (frame_depth_infinite != depth_infinite_)
			{
				LOGE("NFRU sequence mixes finite and infinite CameraFarPlane values at frame {}: {}", frame_index, sequence_json);
				return false;
			}
			const float base_exposure = exposure_override.has_value() ?
                                            *exposure_override :
                                            (config_.override_exposure ? config_.exposure : json_frame.value("Exposure", 1.0f));
			const bool use_alt_exposure = alternate_exposure.has_value() && ((metadata_frame_index / 2) % 2 == 1);
			frame_data.exposure         = use_alt_exposure ? *alternate_exposure : base_exposure;
			if (json_frame.contains("FrameTimeDelta"))
			{
				frame_data.frame_time_delta_ms = json_frame["FrameTimeDelta"].get<float>();
				if (!std::isfinite(frame_data.frame_time_delta_ms) || frame_data.frame_time_delta_ms < 1.0f)
				{
					LOGE("NFRU frame {} has invalid FrameTimeDelta (must be finite and at least 1 ms): {}", metadata_frame_index, sequence_json);
					return false;
				}
			}
			if (json_frame.contains("ViewSpaceToMetersFactor"))
			{
				frame_data.view_space_to_meters_factor = json_frame["ViewSpaceToMetersFactor"].get<float>();
				if (!std::isfinite(frame_data.view_space_to_meters_factor))
				{
					LOGE("NFRU frame {} has invalid ViewSpaceToMetersFactor: {}", metadata_frame_index, sequence_json);
					return false;
				}
			}
			frame_data.motion_vector_scale_x = -static_cast<float>(render_size_.width);
			frame_data.motion_vector_scale_y = -static_cast<float>(render_size_.height);
			if (json_frame.contains("MotionVectorScale"))
			{
				const auto &motion_vector_scale = json_frame["MotionVectorScale"];
				if (!motion_vector_scale.is_array() || motion_vector_scale.size() != 2 ||
				    !motion_vector_scale[0].is_number() || !motion_vector_scale[1].is_number())
				{
					LOGE("NFRU sequence has invalid MotionVectorScale at frame {} (expected two finite numbers): {}", frame_index, sequence_json);
					return false;
				}
				frame_data.motion_vector_scale_x = motion_vector_scale[0].get<float>();
				frame_data.motion_vector_scale_y = motion_vector_scale[1].get<float>();
				if (!std::isfinite(frame_data.motion_vector_scale_x) || !std::isfinite(frame_data.motion_vector_scale_y))
				{
					LOGE("NFRU sequence has non-finite MotionVectorScale at frame {}: {}", frame_index, sequence_json);
					return false;
				}
			}
			if (!std::isfinite(frame_data.exposure) || frame_data.exposure <= 0.0f)
			{
				LOGE("NFRU sequence has invalid Exposure at frame {} (must be finite and greater than zero): {}", frame_index, sequence_json);
				return false;
			}

			if (!json_frame.contains("ViewProjection") || !json_frame["ViewProjection"].is_array() || json_frame["ViewProjection"].size() != 16)
			{
				LOGE("NFRU frame {} has invalid ViewProjection in {}", frame_index, sequence_json);
				return false;
			}
			const auto &view_projection = json_frame["ViewProjection"];
			for (int index = 0; index < 16; ++index)
			{
				const int destination                   = config_.transpose_view_projection ? (index % 4) * 4 + index / 4 : index;
				frame_data.view_projection[destination] = view_projection[index].get<float>();
			}

			if (json_frame.contains("NormalizedPerRatioJitter") &&
			    json_frame["NormalizedPerRatioJitter"].is_array() &&
			    ratio_index < static_cast<int>(json_frame["NormalizedPerRatioJitter"].size()))
			{
				const auto &jitter  = json_frame["NormalizedPerRatioJitter"][ratio_index];
				frame_data.jitter_x = jitter.value("X", 0.0f);
				frame_data.jitter_y = jitter.value("Y", 0.0f);
			}
			else if (json_frame.contains("QuantisedPerRatioJitter") &&
			         json_frame["QuantisedPerRatioJitter"].is_array() &&
			         ratio_index < static_cast<int>(json_frame["QuantisedPerRatioJitter"].size()))
			{
				const auto &jitter  = json_frame["QuantisedPerRatioJitter"][ratio_index];
				frame_data.jitter_x = jitter.value("X", 0.0f);
				frame_data.jitter_y = jitter.value("Y", 0.0f);
			}

			if (!vkb::sample::dataset::try_scale_frame_value(frame_data.jitter_x, config_.jitter_scale_x, static_cast<float>(render_size_.width), frame_data.jitter_x) ||
			    !vkb::sample::dataset::try_scale_frame_value(frame_data.jitter_y, config_.jitter_scale_y, static_cast<float>(render_size_.height), frame_data.jitter_y) ||
			    !vkb::sample::dataset::try_scale_frame_value(frame_data.motion_vector_scale_x, config_.motion_vector_scale_x, 1.0f, frame_data.motion_vector_scale_x) ||
			    !vkb::sample::dataset::try_scale_frame_value(frame_data.motion_vector_scale_y, config_.motion_vector_scale_y, 1.0f, frame_data.motion_vector_scale_y))
			{
				LOGE("NFRU scaled jitter or motion is non-finite or overflows float at frame {}: {}", metadata_frame_index, sequence_json);
				return false;
			}
		}
	}
	catch (const json::exception &exception)
	{
		LOGE("Failed to parse NFRU sequence JSON '{}': {}", sequence_json, exception.what());
		return false;
	}

	LOGI("Parsed sequence: {} frames, {}fps, depthInverted={}, depthInfinite={}",
	     frames_.size(), frame_rate_hz_, depth_inverted_, depth_infinite_);
	LOGI("  camera planes: near={}, far={} (infinite far uses SDK encoding)",
	     frames_[0].camera_near, frames_[0].camera_far);
	LOGI("  first-frame motionVectorScale=({}, {})",
	     frames_[0].motion_vector_scale_x, frames_[0].motion_vector_scale_y);

	LOGI("  display_size = {}x{}, render_size = {}x{}",
	     display_size_.width, display_size_.height, render_size_.width, render_size_.height);

	size_t color_bytes = 0;
	size_t depth_bytes = 0;
	size_t mv_bytes    = 0;
	if (!vkb::sample::exr::vk_format_buffer_size(display_size_, get_color_format(), color_bytes) ||
	    !vkb::sample::exr::vk_format_buffer_size(render_size_, VK_FORMAT_R32_SFLOAT, depth_bytes) ||
	    !vkb::sample::exr::vk_format_buffer_size(render_size_, VK_FORMAT_R16G16_SFLOAT, mv_bytes))
	{
		LOGE("Unsupported NFRU dataset image format");
		return false;
	}

	staging_buffers_.resize(swapchain_count);
	for (StagingBuffers &staging : staging_buffers_)
	{
		staging.color          = std::make_unique<vkb::core::BufferC>(vkb::core::BufferC::create_staging_buffer(device, color_bytes, nullptr));
		staging.depth          = std::make_unique<vkb::core::BufferC>(vkb::core::BufferC::create_staging_buffer(device, depth_bytes, nullptr));
		staging.motion_vectors = std::make_unique<vkb::core::BufferC>(vkb::core::BufferC::create_staging_buffer(device, mv_bytes, nullptr));
	}
	LOGI("Created {} NFRU dataset staging triplets (color={}, depth={}, mv={} bytes)",
	     swapchain_count, color_bytes, depth_bytes, mv_bytes);

	return true;
}

uint64_t NFRUDatasetLoader::total_frames() const
{
	return static_cast<uint64_t>((frames_.size() + 1) / 2);
}

// Returns the source-frame index represented by the interpolated output.
int NFRUDatasetLoader::interpolated_source_frame(int frame_index) const
{
	return frame_index * 2 - 1;
}

bool NFRUDatasetLoader::get_frame_params(int frame_index, NFRUFrameParams &frame_params) const
{
	const int source_frame_index = frame_index * 2;
	if (source_frame_index < 0 || source_frame_index >= static_cast<int>(frames_.size()))
		return false;

	const auto &metadata  = frames_[source_frame_index];
	frame_params.reset    = metadata.reset;
	frame_params.exposure = metadata.exposure;
	std::memcpy(frame_params.view_projection, metadata.view_projection, sizeof(frame_params.view_projection));
	frame_params.jitter_x                    = metadata.jitter_x * static_cast<float>(render_size_.width);
	frame_params.jitter_y                    = metadata.jitter_y * static_cast<float>(render_size_.height);
	frame_params.camera_near                 = metadata.camera_near;
	frame_params.camera_far                  = metadata.camera_far;
	frame_params.camera_fov_angle_vertical   = metadata.fov_y;
	frame_params.frame_time_delta_ms         = metadata.frame_time_delta_ms;
	frame_params.motion_vector_scale_x       = metadata.motion_vector_scale_x;
	frame_params.motion_vector_scale_y       = metadata.motion_vector_scale_y;
	frame_params.view_space_to_meters_factor = metadata.view_space_to_meters_factor > 0.0f ?
                                                   metadata.view_space_to_meters_factor :
                                                   1.0f;
	return true;
}

bool NFRUDatasetLoader::load_frame(int frame_index, uint32_t swapchain_index, NFRUFrameParams &frame_params)
{
	const int source_frame_index = frame_index * 2;
	if (source_frame_index < 0 || source_frame_index >= static_cast<int>(frames_.size()))
		return false;

	auto &staging = staging_buffers_[swapchain_index];
	char  path_buffer[512];
	auto  load_image = [&](const char *kind, VkExtent2D expected_extent, VkFormat format,
                          const vkb::sample::exr::ExrLoadOptions &options,
                          void *destination, size_t destination_size) {
        VkExtent2D extent{};
        if (!vkb::sample::exr::load_exr_to_vk_format(path_buffer, format, options, destination, destination_size, extent))
            return false;
        if (extent.width == expected_extent.width && extent.height == expected_extent.height)
            return true;
        LOGE("NFRU {} EXR has size {}x{}, expected {}x{}: {}",
             kind, extent.width, extent.height, expected_extent.width, expected_extent.height, path_buffer);
        return false;
	};

	// Pack display-resolution color into the selected HDR format or R8G8B8A8_UNORM (SDR).
	{
		snprintf(path_buffer, sizeof(path_buffer), "%s/%04d.exr", color_dir_.c_str(), source_frame_index);

		vkb::sample::exr::ExrLoadOptions color_options{};
		color_options.tonemap    = config_.apply_tonemap;
		color_options.exposure   = frames_[source_frame_index].exposure;
		color_options.linear_hdr = hdr_enabled_;
		color_options.source_pq_reference_white_nits = source_pq_reference_white_nits_;
		color_options.pq_reference_white_nits = pq_reference_white_nits_;
		if (!load_image("color", display_size_, get_color_format(), color_options,
		                staging.color->map(), static_cast<size_t>(staging.color->get_size())))
			return false;
		staging.color->flush();
	}

	// Pack render-resolution depth into the R32_SFLOAT staging buffer.
	{
		snprintf(path_buffer, sizeof(path_buffer), "%s/%04d.exr", depth_dir_.c_str(), source_frame_index);

		vkb::sample::exr::ExrLoadOptions depth_options{};
		depth_options.flip_depth = config_.flip_depth;
		if (!load_image("depth", render_size_, VK_FORMAT_R32_SFLOAT, depth_options,
		                staging.depth->map(), static_cast<size_t>(staging.depth->get_size())))
			return false;
		staging.depth->flush();
	}

	// Pack render-resolution motion into the R16G16_SFLOAT staging buffer.
	{
		snprintf(path_buffer, sizeof(path_buffer), "%s/%04d.exr", motion_dir_.c_str(), source_frame_index);

		if (!load_image("motion", render_size_, VK_FORMAT_R16G16_SFLOAT, {},
		                staging.motion_vectors->map(), static_cast<size_t>(staging.motion_vectors->get_size())))
			return false;
		staging.motion_vectors->flush();
	}

	return get_frame_params(frame_index, frame_params);
}

VkBuffer NFRUDatasetLoader::get_color_staging_buffer(uint32_t swapchain_index) const
{
	return staging_buffers_[swapchain_index].color->get_handle();
}
VkBuffer NFRUDatasetLoader::get_depth_staging_buffer(uint32_t swapchain_index) const
{
	return staging_buffers_[swapchain_index].depth->get_handle();
}
VkBuffer NFRUDatasetLoader::get_motion_vector_staging_buffer(uint32_t swapchain_index) const
{
	return staging_buffers_[swapchain_index].motion_vectors->get_handle();
}

VkExtent2D NFRUDatasetLoader::get_display_size() const
{
	return display_size_;
}

VkExtent2D NFRUDatasetLoader::get_render_size() const
{
	return render_size_;
}

const std::string &NFRUDatasetLoader::get_ratio_dir() const
{
	return ratio_dir_;
}

bool NFRUDatasetLoader::uses_inverted_depth() const
{
	return depth_inverted_;
}

bool NFRUDatasetLoader::uses_infinite_far() const
{
	return depth_infinite_;
}

bool NFRUDatasetLoader::uses_motion_vectors_jitter_cancellation() const
{
	return motion_vectors_jitter_cancellation_;
}

VkFormat NFRUDatasetLoader::get_color_format() const
{
	return hdr_enabled_ ? hdr_color_format_ : VK_FORMAT_R8G8B8A8_UNORM;
}

bool NFRUDatasetLoader::uses_tonemap() const
{
	return config_.apply_tonemap;
}