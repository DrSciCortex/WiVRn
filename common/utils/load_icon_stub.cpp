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

// Windows build: application icons come from Linux desktop files (svg/png through librsvg), which do not exist
// there. The headset application list simply shows no icons.

#include "load_icon.h"

namespace wivrn
{
const std::vector<icon> & load_icon(const std::filesystem::path &)
{
	static const std::vector<icon> no_icon;
	return no_icon;
}
} // namespace wivrn
