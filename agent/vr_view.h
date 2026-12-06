/*
 * WiVRn VR streaming
 * Copyright (C) 2026  AvatarAgentFramework contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/*!
 * @file
 * @brief  "VR view": an optional desktop window showing what the virtual headset receives.
 *
 * Both eyes side by side, exactly as decoded (a foveated stream shows its warp), with a ring where the agent is
 * looking. It is for people watching the agent: it only displays, and closing it never stops the agent.
 * Backends: Win32 (GDI). Elsewhere the constructor throws, and snapshots remain available.
 */

#pragma once

#include "virtual_headset.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace wivrn::agent
{
struct rgb_image
{
	int width = 0;
	int height = 0;
	std::vector<uint8_t> rgb; // width * height * 3, top row first
};

// BT.709 full range NV12 (the WiVRn raw codec) to RGB
rgb_image to_rgb(const video_frame & frame);

class vr_view
{
	struct impl;
	std::unique_ptr<impl> p;

public:
	// Opens the window on its own thread; throws std::runtime_error when the platform has no window backend
	explicit vr_view(const std::string & title);
	~vr_view();
	vr_view(const vr_view &) = delete;
	vr_view & operator=(const vr_view &) = delete;

	// False once the window was closed by the user
	bool is_open() const;

	// Newest frame of an eye; any thread. The view copies a frame only after it has drawn the previous one, so
	// the cost is bounded by the display rate, not the stream rate.
	void submit(const video_frame & frame);
	// Gaze relative to the head (identity: straight ahead), drawn in both eyes; nullopt hides the marker
	void set_gaze(const std::optional<XrQuaternionf> & gaze);
	// Extra text for the status line
	void set_status(const std::string & text);

	// The most recent picture, both eyes side by side with the gaze rings, at stream resolution (empty before the
	// first frame)
	rgb_image capture() const;
};
} // namespace wivrn::agent
