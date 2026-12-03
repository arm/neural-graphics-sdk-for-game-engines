/* Copyright (c) 2020-2026, Arm Limited and Contributors
 * Copyright (c) 2025, NVIDIA CORPORATION. All rights reserved.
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

#include "window_options.h"

#include <algorithm>
#include <charconv>
#include <system_error>

#include "platform/platform.h"
#include "platform/window.h"

namespace plugins
{
WindowOptions::WindowOptions() :
    WindowOptionsTags("Window Options",
                      "A collection of flags to configure window used when running the application. Implementation may differ between platforms",
                      {},
                      {},
                      {{"always-render", "Continue rendering when the window is not focused"},
                       {"borderless", "Run in borderless mode"},
                       {"fullscreen", "Run in fullscreen mode"},
                       {"headless-surface", "Run in headless surface mode. A Surface and swap-chain is still created using VK_EXT_headless_surface."},
                       {"height", "Initial window height"},
                       {"offscreen", "Render without a display, Surface or swap-chain."},
                       {"stretch", "Stretch window to fullscreen (direct-to-display only)"},
                       {"vsync", "Force vsync {ON | OFF}. If not set samples decide how vsync is set"},
                       {"width", "Initial window width"}})
{
}

bool WindowOptions::handle_option(std::deque<std::string> &arguments)
{
	assert(!arguments.empty() && (arguments[0].substr(0, 2) == "--"));
	std::string option = arguments[0].substr(2);

	vkb::Window::OptionalProperties properties;
	if (option == "always-render")
	{
		platform->force_render(true);

		arguments.pop_front();
		return true;
	}
	else if (option == "borderless")
	{
		properties.mode = vkb::Window::Mode::FullscreenBorderless;
		platform->set_window_properties(properties);

		arguments.pop_front();
		return true;
	}
	else if (option == "fullscreen")
	{
		properties.mode = vkb::Window::Mode::Fullscreen;
		platform->set_window_properties(properties);

		arguments.pop_front();
		return true;
	}
	else if (option == "headless-surface")
	{
		properties.mode = vkb::Window::Mode::Headless;
		platform->set_window_properties(properties);

		arguments.pop_front();
		return true;
	}
	else if (option == "offscreen")
	{
		properties.mode = vkb::Window::Mode::Offscreen;
		platform->set_window_properties(properties);

		arguments.pop_front();
		return true;
	}
	else if (option == "height" || option == "width")
	{
		if (arguments.size() < 2)
		{
			LOGE("Option \"{}\" is missing its value!", option);
			return false;
		}
		const auto &value = arguments[1];
		uint32_t    dimension{};
		const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), dimension);
		if (error != std::errc{} || end != value.data() + value.size())
		{
			LOGE("Option \"{}\" requires a decimal uint32_t dimension", option);
			return false;
		}
		if (option == "height")
		{
			properties.extent.height = dimension;
		}
		else
		{
			properties.extent.width = dimension;
		}
		platform->set_window_properties(properties);

		arguments.pop_front();
		arguments.pop_front();
		return true;
	}
	else if (option == "stretch")
	{
		properties.mode = vkb::Window::Mode::FullscreenStretch;
		platform->set_window_properties(properties);

		arguments.pop_front();
		return true;
	}
	else if (option == "vsync")
	{
		if (arguments.size() < 2)
		{
			LOGE("Option \"vsync\" is missing the actual setting!");
			return false;
		}
		std::string value = arguments[1];
		std::transform(value.begin(), value.end(), value.begin(), ::tolower);
		if (value == "on")
		{
			properties.vsync = vkb::Window::Vsync::ON;
		}
		else if (value == "off")
		{
			properties.vsync = vkb::Window::Vsync::OFF;
		}
		platform->set_window_properties(properties);

		arguments.pop_front();
		arguments.pop_front();
		return true;
	}
	return false;
}
}        // namespace plugins