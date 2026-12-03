/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstdint>
#include <deque>
#include <renderdoc_app.h>
#include <string>

#include "platform/plugins/plugin_base.h"

namespace plugins
{
class RenderDoc;

using RenderDocTags = vkb::PluginBase<RenderDoc, vkb::tags::Passive>;

class RenderDoc : public RenderDocTags
{
  public:
	RenderDoc();

	bool handle_option(std::deque<std::string> &arguments) override;
	void on_app_start(const std::string &app_id) override;
	void on_update(float delta_time) override;
	void on_post_draw(vkb::RenderContext &context) override;
	void on_app_close(const std::string &app_id) override;

  private:
	RENDERDOC_API_1_4_0 *api            = nullptr;
	uint32_t             frame_number   = 0;
	uint32_t             current_frame  = 0;
	uint32_t             capture_count  = 0;
	bool                 capture_active = false;
	bool                 capture_saved  = false;
};
}        // namespace plugins
