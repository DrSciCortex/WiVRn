// SPDX-License-Identifier: GPL-3.0-or-later
#include "application.h"
#include "utils/vdf.h"

#include <windows.h>
#include <iostream>
#include <set>

namespace fs = std::filesystem;
namespace wivrn
{
namespace
{
fs::path steam_root()
{
	wchar_t path[32768];
	DWORD size = sizeof(path);
	if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, path, &size) == ERROR_SUCCESS)
		return path;
	size = sizeof(path);
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"Software\\Valve\\Steam", L"InstallPath", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr, path, &size) == ERROR_SUCCESS)
		return path;
	return {};
}

std::string field(const vdf::keyvalue & record, const char * key)
{
	auto input = std::get<vdf::string>(record[key].value).data;
	std::string output;
	for (size_t i = 0; i < input.size(); ++i)
	{
		if (input[i] == '\\' && i + 1 < input.size() && (input[i + 1] == '\\' || input[i + 1] == '"'))
			++i;
		output += input[i];
	}
	return output;
}

fs::path openxr_executable(const fs::path & install)
{
	std::error_code ec;
	auto unreal = fs::is_regular_file(install / L"Engine/Binaries/ThirdParty/OpenXR/win64/openxr_loader.dll", ec);
	fs::path launcher;
	for (const auto & entry : fs::directory_iterator(install, ec))
	{
		const auto & exe = entry.path();
		if (exe.extension() != L".exe" || !entry.is_regular_file(ec))
			continue;
		auto plugins = install / (exe.stem().wstring() + L"_Data") / L"Plugins/x86_64";
		if (fs::is_regular_file(plugins / L"UnityOpenXR.dll", ec))
			return exe;
		if (unreal)
		{
			// Unreal packages ship a bootstrap executable in the root. If
			// ambiguous, let the user choose the executable in the dashboard.
			if (!launcher.empty())
				return {};
			launcher = exe;
		}
	}
	return launcher;
}
} // namespace

std::unordered_map<std::string, application> list_applications()
{
	std::unordered_map<std::string, application> apps;
	auto steam = steam_root();
	if (steam.empty())
		return apps;
	std::set<fs::path> libraries{steam / L"steamapps"};
	try
	{
		vdf::root folders(steam / L"steamapps/libraryfolders.vdf");
		for (const auto & record : std::get<std::vector<vdf::keyvalue>>(folders.value))
			if (std::holds_alternative<std::vector<vdf::keyvalue>>(record.value))
				libraries.insert(fs::u8path(field(record, "path")) / L"steamapps");
	}
	catch (const std::exception & e) { std::cerr << e.what() << '\n'; }

	for (const auto & library : libraries)
	{
		std::error_code ec;
		for (const auto & entry : fs::directory_iterator(library, ec))
		{
			const auto & file = entry.path();
			if (!file.filename().wstring().starts_with(L"appmanifest_") || file.extension() != L".acf")
				continue;
			try
			{
				vdf::root manifest(file);
				auto dir = fs::u8path(field(manifest, "installdir"));
				if (dir.empty() || dir.has_parent_path() || dir == L"." || dir == L"..")
					continue;
				auto exe = openxr_executable(library / L"common" / dir);
				if (exe.empty())
					continue;
				auto path = exe.u8string();
				apps.emplace(field(manifest, "appid"), application{
					.name = {{"", field(manifest, "name")}},
					.exec = std::string(path.begin(), path.end()),
				});
			}
			catch (const std::exception & e) { std::cerr << e.what() << '\n'; }
		}
	}
	return apps;
}
}
