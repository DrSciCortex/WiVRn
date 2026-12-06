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

#include "audio_setup.h"

#include <cstdint>
#include <memory>
#include <string>

namespace wivrn
{
// Windows has no user-space virtual audio devices, so the WASAPI backend works with what exists:
//  - speaker (application -> headset): loopback capture of the application's process tree, of the default output
//    device, or capture from a named device;
//  - microphone (headset -> application): playback into a named output device, normally a virtual cable whose
//    recording end the application uses as its microphone.
std::unique_ptr<audio_device> create_wasapi_handle(
        const wivrn::from_headset::headset_info_packet & info,
        wivrn_session & session);

// Process whose audio (and that of its children) the speaker loopback captures in "process" mode
void set_audio_capture_process(uint32_t pid);
} // namespace wivrn
