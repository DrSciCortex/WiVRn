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

// Windows versions of the small platform services that use D-Bus on Linux (hostname1, logind).

#include "hostname.h"
#include "sleep_inhibitor.h"

#include <string>

#include <windows.h>

std::string wivrn::hostname()
{
	wchar_t buffer[256];
	DWORD size = static_cast<DWORD>(std::size(buffer));
	if (not GetComputerNameExW(ComputerNamePhysicalDnsHostname, buffer, &size))
		return "WiVRn";

	int n = WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(size), nullptr, 0, nullptr, nullptr);
	std::string name(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(size), name.data(), n, nullptr, nullptr);
	return name;
}

// Keep the machine awake while a headset is connected. The display may still turn off.
sleep_inhibitor::sleep_inhibitor()
{
	SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
	fd = 1;
}

sleep_inhibitor::~sleep_inhibitor()
{
	if (fd >= 0)
		SetThreadExecutionState(ES_CONTINUOUS);
}
