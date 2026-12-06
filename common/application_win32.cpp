// SPDX-License-Identifier: GPL-3.0-or-later
#include "application.h"
#include "utils/vdf.h"

#include <windows.h>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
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
using catalog = std::unordered_map<std::string, application>;
using json = nlohmann::json;

json read_json(const fs::path & file)
{
	std::ifstream stream(file, std::ios::binary);
	if (!stream)
		return {};
	auto result = json::parse(stream, nullptr, false);
	if (result.is_discarded())
		std::cerr << "Invalid JSON in " << file << '\n';
	return result;
}

std::string utf8(const fs::path & path)
{
	auto text = path.u8string();
	return {text.begin(), text.end()};
}

void add_registration(catalog & apps, const fs::path & manifest, const json & entry)
{
	auto key = entry.at("app_key").get<std::string>();
	if (key.empty() || key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != key.npos ||
	    key.starts_with("steam.overlay.") || entry.value("is_dashboard_overlay", false) || entry.value("is_internal", false))
		return;
	std::string id = "vr." + key;
	if (key.starts_with("steam.app.") && key.size() > 10 && key.find_first_not_of("0123456789", 10) == key.npos)
		id = key.substr(10); // preserve saved dashboard selections and native OpenXR launchers
	if (apps.contains(id))
		return;

	application app;
	const auto & strings = entry.at("strings");
	for (const auto & [locale, translation] : strings.items())
		if (translation.contains("name") && translation["name"].is_string())
			app.name.emplace(locale, translation["name"].get<std::string>());
	auto english = app.name.find("en_us");
	auto title = english != app.name.end() ? english->second : app.name.empty() ? key : app.name.begin()->second;
	app.name[""] = std::move(title);
	auto type = entry.value("launch_type", std::string("binary"));
	if (type == "binary")
	{
		auto binary = manifest.parent_path() / fs::u8path(entry.at("binary_path_windows").get<std::string>());
		if (_wcsicmp(binary.extension().c_str(), L".exe") != 0 || !fs::is_regular_file(binary))
			return;
		app.exec = utf8(binary);
		auto cwd = entry.value("working_directory", std::string{});
		if (!cwd.empty())
			app.path = utf8(manifest.parent_path() / fs::u8path(cwd));
		app.launch_arguments = entry.value("arguments", std::string{});
	}
	else if (type == "url")
	{
		app.exec = entry.at("url").get<std::string>();
		if (!key.starts_with("steam.app.") || !app.exec.starts_with("steam://launch/" + id + "/"))
			return;
	}
	else
		return;
	apps.emplace(std::move(id), std::move(app));
}

void add_steamvr_apps(catalog & apps, const fs::path & steam)
{
	std::set<fs::path> configs;
	if (!steam.empty())
		configs.insert(steam / L"config");
	if (auto local = _wgetenv(L"LOCALAPPDATA"))
	{
		auto paths = read_json(fs::path(local) / L"openvr/openvrpaths.vrpath");
		if (paths.contains("config") && paths["config"].is_array())
			for (const auto & dir : paths["config"])
				if (dir.is_string())
					configs.insert(fs::u8path(dir.get<std::string>()));
	}
	std::set<fs::path> manifests;
	for (const auto & dir : configs)
	{
		manifests.insert(dir / L"steamapps.vrmanifest");
		auto config = read_json(dir / L"appconfig.json");
		if (config.contains("manifest_paths") && config["manifest_paths"].is_array())
			for (const auto & path : config["manifest_paths"])
				if (path.is_string())
					manifests.insert(dir / fs::u8path(path.get<std::string>()));
	}
	for (const auto & file : manifests)
	{
		auto manifest = read_json(file);
		if (!manifest.contains("applications") || !manifest["applications"].is_array())
			continue;
		for (const auto & entry : manifest["applications"])
		{
			try { add_registration(apps, file, entry); }
			catch (const std::exception & e) { std::cerr << "Skipping VR registration in " << file << ": " << e.what() << '\n'; }
		}
	}
}
} // namespace

std::unordered_map<std::string, application> list_applications()
{
	std::unordered_map<std::string, application> apps;
	auto steam = steam_root();
	if (steam.empty())
	{
		add_steamvr_apps(apps, steam);
		return apps;
	}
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
	add_steamvr_apps(apps, steam);
	return apps;
}
}
