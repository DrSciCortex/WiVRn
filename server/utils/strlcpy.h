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

// strlcpy is BSD/glibc (2.38+) only; provide it for MSVC.

#pragma once

#include <cstring>

#if defined(_MSC_VER)
inline size_t strlcpy(char * dst, const char * src, size_t size)
{
	size_t len = std::strlen(src);
	if (size > 0)
	{
		size_t n = len < size - 1 ? len : size - 1;
		std::memcpy(dst, src, n);
		dst[n] = '\0';
	}
	return len;
}
#endif
