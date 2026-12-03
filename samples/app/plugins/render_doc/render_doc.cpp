/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "render_doc.h"

#include <charconv>
#include <stdexcept>
#include <system_error>

#if defined(_WIN32)
#	include <windows.h>
#else
#	include <dlfcn.h>
#endif

namespace plugins
{
RenderDoc::RenderDoc() :
    RenderDocTags("RenderDoc",
                  "Capture a selected application frame with an injected RenderDoc instance.",
                  {vkb::Hook::OnAppStart, vkb::Hook::OnUpdate, vkb::Hook::PostDraw, vkb::Hook::OnAppClose},
                  {},
                  {{"renderdoc-frame", "Capture a one-based sample frame, excluding the startup warm-up"}})
{
}

bool RenderDoc::handle_option(std::deque<std::string> &arguments)
{
	if (arguments.empty() || arguments.front() != "--renderdoc-frame")
	{
		return false;
	}
	if (arguments.size() < 2)
	{
		LOGE("Option \"renderdoc-frame\" requires a positive application-frame number.");
		return false;
	}

	const auto &value  = arguments[1];
	uint32_t    frame  = 0;
	auto        parsed = std::from_chars(value.data(), value.data() + value.size(), frame);
	if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || frame == 0)
	{
		LOGE("Invalid renderdoc-frame '{}': expected an integer in [1, 4294967295].", value);
		return false;
	}

	frame_number = frame;
	arguments.pop_front();
	arguments.pop_front();
	return true;
}

void RenderDoc::on_app_start(const std::string &)
{
	current_frame  = 0;
	capture_active = false;
	capture_saved  = false;
	api            = nullptr;

#if defined(_WIN32)
	auto module = GetModuleHandleW(L"renderdoc.dll");
#else
	auto module = dlopen("librenderdoc.so", RTLD_NOW | RTLD_NOLOAD);
#endif
	if (!module)
	{
		throw std::runtime_error("RenderDoc is not injected. Launch the sample with renderdoccmd capture before requesting --renderdoc-frame.");
	}
#if defined(_WIN32)
	auto entry = GetProcAddress(module, "RENDERDOC_GetAPI");
#else
	auto entry = dlsym(module, "RENDERDOC_GetAPI");
	// Injection owns the process-lifetime reference; release only this lookup handle.
	dlclose(module);
#endif
	if (!entry)
	{
		throw std::runtime_error("The injected RenderDoc library does not export RENDERDOC_GetAPI.");
	}

	// RenderDoc specifies this function signature for its exported API entry point.
	auto  get_api   = reinterpret_cast<pRENDERDOC_GetAPI>(entry);
	void *api_table = nullptr;
	if (get_api(eRENDERDOC_API_Version_1_4_0, &api_table) != 1 || !api_table)
	{
		throw std::runtime_error("The injected RenderDoc library does not support application API 1.4.0.");
	}
	api = static_cast<RENDERDOC_API_1_4_0 *>(api_table);
	LOGI("RenderDoc ready: requested application_frame={} (startup warm-up excluded)", frame_number);
}

void RenderDoc::on_update(float)
{
	if (capture_saved || current_frame == frame_number)
	{
		return;
	}
	++current_frame;
	if (current_frame != frame_number)
	{
		return;
	}
	if (api->IsFrameCapturing())
	{
		throw std::runtime_error("Another RenderDoc capture is already active.");
	}

	capture_count = api->GetNumCaptures();
	// The sample owns one Vulkan instance/window; null parameters select that pair.
	api->StartFrameCapture(nullptr, nullptr);
	if (!api->IsFrameCapturing())
	{
		throw std::runtime_error("RenderDoc could not start capturing the sample's Vulkan frame.");
	}
	capture_active = true;
	LOGI("RenderDoc capture started: application_frame={}", current_frame);
}

void RenderDoc::on_post_draw(vkb::RenderContext &)
{
	if (!capture_active)
	{
		return;
	}
	if (!api->EndFrameCapture(nullptr, nullptr))
	{
		throw std::runtime_error("RenderDoc failed to save the requested application-frame capture.");
	}
	capture_active = false;
	if (api->GetNumCaptures() <= capture_count)
	{
		throw std::runtime_error("RenderDoc ended capture without registering a new capture file.");
	}
	capture_saved = true;
	LOGI("RenderDoc capture saved: application_frame={}", current_frame);
}

void RenderDoc::on_app_close(const std::string &)
{
	if (capture_active)
	{
		if (!api->DiscardFrameCapture(nullptr, nullptr))
		{
			LOGE("RenderDoc failed to discard an incomplete capture.");
		}
		capture_active = false;
	}
	if (!capture_saved)
	{
		LOGE("RenderDoc capture missing: requested application_frame={}, stopped at application_frame={}", frame_number, current_frame);
	}
}
}        // namespace plugins
