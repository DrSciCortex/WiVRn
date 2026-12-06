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

#pragma once

#include "wivrn_packets.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace wivrn::agent
{
// Turns one access unit (all the shards of a frame, concatenated) into an NV12 image
class video_decoder
{
public:
	virtual ~video_decoder() = default;

	// Returns false if no picture came out (decoder warming up, or an error)
	virtual bool decode(std::span<const uint8_t> access_unit, uint16_t width, uint16_t height, std::vector<uint8_t> & nv12) = 0;

	// raw is always available; h264/h265 need the FFmpeg decoders (WIVRN_AGENT_HAVE_FFMPEG)
	static std::unique_ptr<video_decoder> create(video_codec codec);
	static std::vector<video_codec> supported_codecs();
};
} // namespace wivrn::agent
