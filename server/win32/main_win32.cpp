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
 * @brief  Windows entry point of the WiVRn server.
 *
 * The Linux server keeps a glib main loop in the parent process and fork()s one child per headset session. Windows
 * has no fork, so the same shape is built from processes:
 *
 *  - the supervisor (default mode) starts `wivrn-server --single-session ...` in a loop, one child per session;
 *  - a session process accepts one headset, performs the crypto handshake, optionally launches the configured
 *    application in a kill-on-close job object, then runs Monado's IPC server until the session ends.
 *
 * Inside the session process a thread plays the role of the Linux main loop: it receives the from_monado packets
 * that the session sends over the (loopback UDP) IPC socket pair.
 */

#include "audio/audio_wasapi.h"
#include "application.h"
#include "driver/configuration.h"
#include "driver/wivrn_connection.h"
#include "encoder/video_encoder_amf.h"
#include "exit_codes.h"
#include "ipc_server_cb.h"
#include "protocol_version.h"
#include "sleep_inhibitor.h"
#include "utils/overloaded.h"
#include "version.h"
#include "wivrn_config.h"
#include "wivrn_ipc.h"
#include "wivrn_packets.h"
#include "wivrn_sockets.h"

#include "server/ipc_server_interface.h"
#include "util/u_trace_marker.h"

#include <CLI/CLI.hpp>
#include <magic_enum.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <random>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include <shellapi.h>

// Insert the on load constructor to init trace marker.
U_TRACE_TARGET_SETUP(U_TRACE_WHICH_SERVICE)

extern "C"
{
	// Used by the Linux IPC main loop patch only, kept so that the symbol exists on every platform
	int listen_socket = -1;
}

using namespace wivrn;
using namespace std::chrono_literals;

std::optional<wivrn::typed_socket<wivrn::UnixDatagram, from_monado::packets, to_monado::packets>> wivrn_ipc_socket_main_loop;
std::optional<wivrn::typed_socket<wivrn::UnixDatagram, to_monado::packets, from_monado::packets>> wivrn_ipc_socket_monado;

namespace
{
// Exit codes of a session process, read by the supervisor
enum session_exit : int
{
	session_ended = 0,
	session_failed = 1,
	session_quit_requested = 42,
	session_incorrect_pin = 43,
};

std::atomic<bool> quitting = false;
std::atomic<bool> session_running = false;
std::stop_source session_stop;

std::filesystem::path executable_path()
{
	std::wstring buffer(MAX_PATH, L'\0');
	for (;;)
	{
		DWORD n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
		if (n < buffer.size())
		{
			buffer.resize(n);
			return buffer;
		}
		buffer.resize(buffer.size() * 2);
	}
}

// OpenXR runtime manifest installed next to the server (see server/CMakeLists.txt)
std::filesystem::path runtime_manifest()
{
	return executable_path().parent_path() / "openxr_wivrn.json";
}

BOOL WINAPI console_ctrl_handler(DWORD type)
{
	switch (type)
	{
		case CTRL_C_EVENT:
		case CTRL_BREAK_EVENT:
		case CTRL_CLOSE_EVENT:
		case CTRL_SHUTDOWN_EVENT:
		case CTRL_LOGOFF_EVENT:
			if (quitting.exchange(true))
				return TRUE;
			std::cerr << "Stop requested" << std::endl;
			session_stop.request_stop();
			if (session_running and wivrn_ipc_socket_main_loop)
			{
				try
				{
					// 0 bytes: the system's buffers were full and the datagram was dropped: one more try
					if (wivrn_ipc_socket_main_loop->send(to_monado::stop{}) == 0 and
					    wivrn_ipc_socket_main_loop->send(to_monado::stop{}) == 0)
						std::cerr << "Failed to request session stop: the system's buffers are full" << std::endl;
				}
				catch (std::exception & e)
				{
					std::cerr << "Failed to request session stop: " << e.what() << std::endl;
				}
			}
			return TRUE;
	}
	return FALSE;
}

std::string quote_argument(const std::string & arg)
{
	// CommandLineToArgvW rules: quote when needed, double the backslashes that precede a quote
	if (not arg.empty() and arg.find_first_of(" \t\n\v\"") == std::string::npos)
		return arg;

	std::string quoted = "\"";
	size_t backslashes = 0;
	for (char c: arg)
	{
		if (c == '\\')
		{
			++backslashes;
			continue;
		}
		if (c == '"')
			quoted.append(backslashes * 2 + 1, '\\');
		else
			quoted.append(backslashes, '\\');
		backslashes = 0;
		quoted += c;
	}
	quoted.append(backslashes * 2, '\\');
	quoted += '"';
	return quoted;
}

std::wstring widen(const std::string & s)
{
	if (s.empty())
		return {};
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	std::wstring w(n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
	return w;
}

// Environment block of this process with some variables replaced
std::wstring environment_with(const std::vector<std::pair<std::wstring, std::wstring>> & overrides)
{
	std::vector<std::wstring> entries;
	if (auto env = GetEnvironmentStringsW())
	{
		for (auto p = env; *p; p += wcslen(p) + 1)
		{
			std::wstring entry = p;
			auto eq = entry.find(L'=', 1);
			std::wstring name = entry.substr(0, eq);
			bool replaced = false;
			for (const auto & [key, value]: overrides)
				replaced |= _wcsicmp(name.c_str(), key.c_str()) == 0;
			if (not replaced)
				entries.push_back(std::move(entry));
		}
		FreeEnvironmentStringsW(env);
	}
	for (const auto & [key, value]: overrides)
		entries.push_back(key + L"=" + value);

	std::ranges::sort(entries, [](const std::wstring & a, const std::wstring & b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });

	std::wstring block;
	for (const auto & entry: entries)
	{
		block += entry;
		block.push_back(L'\0');
	}
	block.push_back(L'\0');
	return block;
}

// An application started for the session. It runs in a job object that is killed when the job handle closes, so
// nothing started by the server outlives it.
class session_application
{
	HANDLE job = nullptr;
	HANDLE process = nullptr;

public:
	session_application(const std::vector<std::string> & args, const application * registration)
	{
		if (args.empty())
			return;
		if (registration && registration->exec.starts_with("steam://launch/"))
		{
			std::cerr << "Requesting Steam VR launch: " << registration->exec << std::endl;
			auto uri = widen(registration->exec);
			std::wstring parameters;
			if (!registration->launch_arguments.empty())
			{
				auto begin = std::string_view("steam://launch/").size();
				auto id = registration->exec.substr(begin, registration->exec.find('/', begin) - begin);
				if (id.empty() || id.find_first_not_of("0123456789") != id.npos)
					throw std::runtime_error("Invalid Steam app ID");
				parameters = L"-applaunch " + widen(id) + L" " + widen(registration->launch_arguments);
				uri = steam_executable().wstring();
			}
			SHELLEXECUTEINFOW info{.cbSize = sizeof(SHELLEXECUTEINFOW)};
			info.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
			info.lpVerb = L"open";
			info.lpFile = uri.c_str();
			info.lpParameters = parameters.empty() ? nullptr : parameters.c_str();
			info.nShow = SW_SHOWNORMAL;
			if (!ShellExecuteExW(&info))
				throw std::system_error(GetLastError(), std::system_category(), "Steam VR launch");
			return; // Steam owns the game's process and lifetime.
		}

		std::string command_line;
		for (const auto & arg: args)
		{
			if (not command_line.empty())
				command_line += ' ';
			command_line += quote_argument(arg);
		}
		if (registration && !registration->launch_arguments.empty())
			command_line += ' ' + registration->launch_arguments;

		std::vector<std::pair<std::wstring, std::wstring>> env{
		        {L"XR_RUNTIME_JSON", runtime_manifest().wstring()},
		};
		auto config = configuration();
		if (auto path = std::get_if<std::string>(&config.openvr_compat_path))
			env.emplace_back(L"VR_OVERRIDE", widen(*path));
		auto block = environment_with(env);

		job = CreateJobObjectW(nullptr, nullptr);
		if (not job)
			throw std::system_error(GetLastError(), std::system_category(), "CreateJobObject");
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
		limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

		std::filesystem::path exe = widen(args.front());
		std::wstring working_dir = exe.has_parent_path() ? exe.parent_path().wstring() : std::wstring{};
		if (registration && registration->path)
			working_dir = widen(*registration->path);
		std::wstring wcommand_line = widen(command_line);

		STARTUPINFOW si{.cb = sizeof(STARTUPINFOW)};
		PROCESS_INFORMATION pi{};
		std::cerr << "Launching " << command_line << std::endl;
		std::wcerr << L"    XR_RUNTIME_JSON=" << runtime_manifest().wstring() << std::endl;
		if (not CreateProcessW(nullptr,
		                       wcommand_line.data(),
		                       nullptr,
		                       nullptr,
		                       FALSE,
		                       CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP,
		                       block.data(),
		                       working_dir.empty() ? nullptr : working_dir.c_str(),
		                       &si,
		                       &pi))
		{
			auto err = GetLastError();
			CloseHandle(job);
			job = nullptr;
			throw std::system_error(err, std::system_category(), "CreateProcess " + args.front());
		}

		AssignProcessToJobObject(job, pi.hProcess);
		ResumeThread(pi.hThread);
		CloseHandle(pi.hThread);
		process = pi.hProcess;
		wivrn::set_audio_capture_process(pi.dwProcessId);
		std::cerr << "Application started, PID " << pi.dwProcessId << std::endl;
	}

	session_application(const session_application &) = delete;
	session_application & operator=(const session_application &) = delete;

	bool running() const
	{
		JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
		return job && (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr) || info.ActiveProcesses != 0);
	}

	~session_application()
	{
		if (process)
			CloseHandle(process);
		if (job)
		{
			// Closing the last handle kills every process of the job
			std::cerr << "Stopping application" << std::endl;
			CloseHandle(job);
		}
	}
};

std::pair<wivrn::UDP, wivrn::UDP> loopback_datagram_pair()
{
	wivrn::UDP a;
	wivrn::UDP b;
	sockaddr_in6 addr{};
	addr.sin6_family = AF_INET6;
	addr.sin6_addr = in6addr_loopback;
	a.bind(addr);
	b.bind(addr);

	sockaddr_in6 addr_a{}, addr_b{};
	socklen_t len = sizeof(addr_a);
	if (getsockname(a.get_fd(), (sockaddr *)&addr_a, &len) < 0)
		throw wivrn::socket_error("getsockname");
	len = sizeof(addr_b);
	if (getsockname(b.get_fd(), (sockaddr *)&addr_b, &len) < 0)
		throw wivrn::socket_error("getsockname");

	a.connect(addr_b);
	b.connect(addr_a);
	return {std::move(a), std::move(b)};
}

void log_headset_info(const from_headset::headset_info_packet & info)
{
	std::cerr << "Headset: " << info.system_name << std::endl;
	std::cerr << "    render " << info.render_eye_width << "x" << info.render_eye_height << " per eye, stream "
	          << info.stream_eye_width << "x" << info.stream_eye_height;
	std::cerr << ", refresh rates";
	for (float rate: info.available_refresh_rates)
		std::cerr << " " << rate;
	std::cerr << std::endl;
	std::cerr << "    hand tracking " << info.hand_tracking << ", eye gaze " << info.eye_gaze
	          << ", face tracking " << magic_enum::enum_name(info.face_tracking)
	          << ", body tracking " << magic_enum::enum_name(info.body_tracking) << std::endl;
	if (info.speaker)
		std::cerr << "    speaker " << int(info.speaker->num_channels) << " ch @ " << info.speaker->sample_rate << " Hz" << std::endl;
	if (info.microphone)
		std::cerr << "    microphone " << int(info.microphone->num_channels) << " ch @ " << info.microphone->sample_rate << " Hz" << std::endl;
}

struct session_launcher
{
	std::mutex mutex;
	std::optional<session_application> current;
	std::atomic<bool> ready{false};
	std::atomic<bool> connected{true};

	void start(const std::vector<std::string> & args, const application * registration = nullptr)
	{
		std::lock_guard lock(mutex);
		if (current && current->running())
		{
			std::cerr << "Close the running application before launching another." << std::endl;
			return;
		}
		current.emplace(args, registration);
	}

	void start_id(const std::string & id)
	{
		// Only accept an ID from the local catalogue over the headset connection.
		auto apps = list_applications();
		auto it = apps.find(id);
		if (it == apps.end())
			throw std::runtime_error("Application is no longer installed or available");
		start({it->second.exec}, &it->second);
	}
};

// Handles headset requests and notifications from the compositor.
void main_loop_thread(std::stop_token stop, session_launcher & launcher)
{
	std::optional<sleep_inhibitor> inhibitor;
	while (not stop.stop_requested())
	{
		try
		{
			pollfd fd{};
			fd.fd = wivrn_ipc_socket_main_loop->get_fd();
			fd.events = POLLIN;
			if (poll(&fd, 1, 100) <= 0 or not(fd.revents & POLLIN))
				continue;

			auto packet = wivrn_ipc_socket_main_loop->receive();
			if (not packet)
				continue;

			std::visit(utils::overloaded{
			                   [&](const from_headset::headset_info_packet & info) {
				                   log_headset_info(info);
				                   inhibitor.emplace();
			                   },
			                   [](const from_headset::settings_changed & settings) {
				                   std::cerr << "Headset settings changed: bitrate " << settings.bitrate_bps
				                             << " bps, preferred refresh rate " << settings.preferred_refresh_rate << std::endl;
			                   },
			                   [&](const from_headset::start_app & request) {
				                   try { launcher.start_id(request.app_id); }
				                   catch (const std::exception & e) { std::cerr << "Failed to start application: " << e.what() << std::endl; }
			                   },
			                   [](const from_headset::stream_tab_changed &) {},
			                   [&](const from_monado::headset_connected &) {
				                   launcher.connected = true;
				                   std::cerr << "Headset connected" << std::endl;
				                   if (launcher.ready) std::cerr << "App launcher ready" << std::endl;
				                   inhibitor.emplace();
			                   },
			                   [&](const from_monado::headset_disconnected &) {
				                   launcher.connected = false;
				                   std::cerr << "Headset disconnected, waiting for it to come back" << std::endl;
				                   inhibitor.reset();
			                   },
			                   [](const from_monado::server_error & e) {
				                   std::cerr << "Server error: " << e.where << ": " << e.message << std::endl;
			                   },
			           },
			           *packet);
		}
		catch (std::exception & e)
		{
			std::cerr << "IPC error: " << e.what() << std::endl;
			std::this_thread::sleep_for(100ms);
		}
	}
}

struct session_options
{
	wivrn_connection::encryption_state enc_state = wivrn_connection::encryption_state::enabled;
	std::string pin;
	std::vector<std::string> application;
	std::string startup_app;
	bool debug_gui = false;
	bool dashboard = false;
};

std::string random_pin()
{
	std::random_device rd;
	std::mt19937 gen(rd());
	std::uniform_int_distribution<> distrib(0, 999999);
	char buffer[7];
	snprintf(buffer, sizeof(buffer), "%06d", distrib(gen));
	return buffer;
}

int run_session(session_options options)
{
	auto config = configuration();
	// The dashboard owns this pipe. Closing it requests the same shutdown as Ctrl+C,
	// including when the dashboard itself exits during a handshake or session.
	std::atomic<int> pairing_request = 0;
	session_launcher launcher;
	std::jthread controls;
	if (options.dashboard)
	{
		controls = std::jthread([&](std::stop_token stop) {
			auto input = GetStdHandle(STD_INPUT_HANDLE);
			std::string line;
			while (not stop.stop_requested())
			{
				DWORD waiting = 0, count = 0;
				char buffer[512];
				if (not PeekNamedPipe(input, nullptr, 0, nullptr, &waiting, nullptr) or
				    (waiting and not ReadFile(input, buffer, sizeof(buffer), &count, nullptr)))
				{
					console_ctrl_handler(CTRL_BREAK_EVENT);
					return;
				}
				for (DWORD i = 0; i < count; ++i)
				{
					char c = buffer[i];
					if (c == '\r') continue;
					if (line.empty() && (c == 'P' || c == 'D'))
						pairing_request = c;
					else if (c != '\n')
					{
						if (line.size() < 1024) line += c;
					}
					else
					{
						if (line.starts_with("launch ") && line.size() < 1024)
						{
							try
							{
								if (!launcher.ready || !launcher.connected) throw std::runtime_error("Connect a headset first");
								launcher.start_id(line.substr(7));
							}
							catch (const std::exception & e) { std::cerr << "Failed to start application: " << e.what() << std::endl; }
						}
						line.clear();
					}
				}
				if (not waiting)
					std::this_thread::sleep_for(50ms);
			}
		});
	}

	if (not getenv("XRT_LOG"))
		_putenv_s("XRT_LOG", "info");

	auto [main_side, monado_side] = loopback_datagram_pair();
	wivrn_ipc_socket_main_loop.emplace(std::move(main_side));
	wivrn_ipc_socket_monado.emplace(std::move(monado_side));
	std::jthread main_loop{main_loop_thread, std::ref(launcher)};

	std::unique_ptr<TCPListener> listener;
	try
	{
		listener = std::make_unique<TCPListener>(config.port, config.listen_address);
	}
	catch (std::exception & e)
	{
		std::cerr << "Cannot listen on " << config.listen_address << " port " << config.port << ": " << e.what() << std::endl;
		return session_failed;
	}

	std::cerr << "Listening for a headset on " << config.listen_address << " port " << config.port;
	switch (options.enc_state)
	{
		case wivrn_connection::encryption_state::disabled:
			std::cerr << " (encryption disabled)" << std::endl;
			break;
		case wivrn_connection::encryption_state::enabled:
			std::cerr << " (known headsets only)" << std::endl;
			break;
		case wivrn_connection::encryption_state::pairing:
			std::cerr << std::endl
			          << "To pair a new headset use PIN code: " << options.pin << std::endl;
			break;
	}

	// Wait for a headset
	for (;;)
	{
		if (quitting)
			return session_quit_requested;

		if (auto request = pairing_request.exchange(0))
		{
			if (request == 'P')
			{
				options.enc_state = wivrn_connection::encryption_state::pairing;
				options.pin = random_pin();
				std::cerr << "To pair a new headset use PIN code: " << options.pin << std::endl;
			}
			else
			{
				options.enc_state = wivrn_connection::encryption_state::enabled;
				options.pin.clear();
				std::cerr << "Pairing disabled" << std::endl;
			}
		}

		pollfd fd{};
		fd.fd = listener->get_fd();
		fd.events = POLLIN;
		int r = poll(&fd, 1, 100);
		if (r < 0)
		{
			std::cerr << "poll: " << wivrn::socket_error().what() << std::endl;
			return session_failed;
		}
		if (r > 0 and (fd.revents & POLLIN))
			break;
	}

	try
	{
		auto [tcp, address] = listener->accept();
		listener.reset();
		connection = std::make_unique<wivrn_connection>(session_stop.get_token(), options.enc_state, options.pin, std::move(tcp));
	}
	catch (wivrn::incorrect_pin &)
	{
		std::cerr << "Incorrect PIN" << std::endl;
		return session_incorrect_pin;
	}
	catch (std::exception & e)
	{
		std::cerr << "Client connection failed: " << e.what() << std::endl;
		return quitting ? session_quit_requested : session_failed;
	}
	std::cerr << "Client connected" << std::endl;

	auto app_args = options.application.empty() ? config.application : options.application;
	wivrn::ipc_server_cb server_cb;
	// Start the application only once the IPC server accepts clients, so that its OpenXR runtime finds the pipe
	server_cb.on_ready = [&] {
		try
		{
			if (!options.startup_app.empty())
			{
				if (options.startup_app != "none")
					launcher.start_id(options.startup_app);
			}
			else if (!app_args.empty())
				launcher.start(app_args);
		}
		catch (std::exception & e)
		{
			std::cerr << "Failed to start application: " << e.what() << std::endl;
		}
		launcher.ready = true;
		std::cerr << "App launcher ready" << std::endl;
	};
	ipc_server_main_info server_info{
	        .udgci = {
	                .window_title = "WiVRn",
#if WIVRN_FEATURE_DEBUG_GUI
	                .open = (config.debug_gui or options.debug_gui) ? U_DEBUG_GUI_OPEN_ALWAYS : U_DEBUG_GUI_OPEN_AUTO,
#else
	                .open = U_DEBUG_GUI_OPEN_NEVER,
#endif
	        },
	        .no_stdin = true,
	};

	int ret;
	session_running = true;
	try
	{
		ret = ipc_server_main_common(&server_info, &server_cb, &server_cb);
	}
	catch (std::exception & e)
	{
		std::cerr << e.what() << std::endl;
		ret = session_failed;
	}
	session_running = false;

	std::cerr << "Session ended" << std::endl;
	if (quitting)
		return session_quit_requested;
	return ret == 0 ? session_ended : session_failed;
}

int run_supervisor(int argc, char * argv[])
{
	std::wstring command_line = L"\"" + executable_path().wstring() + L"\" --single-session";
	{
		int wargc;
		LPWSTR * wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
		for (int i = 1; i < wargc; ++i)
		{
			command_line += L" ";
			command_line += widen(quote_argument([&] {
				int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
				std::string s(n - 1, '\0');
				WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
				return s;
			}()));
		}
		LocalFree(wargv);
	}

	// Sessions run in a kill-on-close job: if the supervisor dies, no session process outlives it
	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (job)
	{
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
		limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
	}

	auto delay = 10ms;
	while (not quitting)
	{
		STARTUPINFOW si{.cb = sizeof(STARTUPINFOW)};
		PROCESS_INFORMATION pi{};
		std::wstring cmd = command_line;
		if (not CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
		{
			std::cerr << "Cannot start session process: " << std::system_category().message(GetLastError()) << std::endl;
			return wivrn_exit_code::unknown_error;
		}
		if (job)
			AssignProcessToJobObject(job, pi.hProcess);
		CloseHandle(pi.hThread);
		// The child shares this console, so it receives Ctrl+C itself and shuts down cleanly
		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD code = 0;
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);

		switch (code)
		{
			case session_quit_requested:
				return wivrn_exit_code::success;
			case session_incorrect_pin:
				delay = std::min<std::chrono::milliseconds>(delay * 2, 30s);
				std::cerr << "Waiting " << delay.count() << " ms until the next attempt is allowed" << std::endl;
				break;
			case session_ended:
				delay = 10ms;
				break;
			default:
				delay = std::min<std::chrono::milliseconds>(std::max<std::chrono::milliseconds>(delay * 2, 500ms), 10s);
				std::cerr << "Session process exited with code " << code << ", restarting in " << delay.count() << " ms" << std::endl;
				break;
		}

		for (auto end = std::chrono::steady_clock::now() + delay; std::chrono::steady_clock::now() < end and not quitting;)
			std::this_thread::sleep_for(10ms);
	}
	return wivrn_exit_code::success;
}
} // namespace

int main(int argc, char * argv[])
{
	SetConsoleOutputCP(CP_UTF8);
	SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

	CLI::App app{"WiVRn server (Windows)"};
	argv = app.ensure_utf8(argv);

	std::string config_file;
	std::string pin;
	std::vector<std::string> application;
	std::vector<std::string> command;
	std::string startup_app;
	app.add_option("--startup-app", startup_app, "installed application ID to launch on connection, or none for the headset launcher");
	auto list_apps = app.add_flag("--list-applications", "list installed OpenXR application IDs and titles");
	auto catalog = app.add_flag("--application-catalog", "print the Windows launcher catalogue as JSON");
	app.add_option("-f", config_file, "configuration file")->option_text("FILE")->check(CLI::ExistingFile);
	auto version_flag = app.add_flag("--version")->description("print version and exit");
	auto list_encoders = app.add_flag("--list-amf-encoders")->description("probe AMD hardware codecs with a test encode on each adapter");
	auto no_encrypt = app.add_flag("--no-encrypt")->description("disable encryption (only for trusted local connections)");
	auto pairing = app.add_flag("--pairing")->description("accept a new headset (pairing), even if headsets are already known");
	app.add_option("--pin", pin, "pairing PIN to use instead of a random one (6 digits)");
	auto single_session = app.add_flag("--single-session")->description("serve one headset session, then exit");
	auto dashboard = app.add_flag("--dashboard-control")->needs(single_session)->description("accept pairing commands from a dashboard pipe and stop on EOF");
	auto print_runtime = app.add_flag("--print-runtime-manifest")->description("print the OpenXR runtime manifest path and exit");
#if WIVRN_FEATURE_DEBUG_GUI
	auto debug_gui = app.add_flag("--debug-gui")->description("show the debug GUI")->group("Debug");
#endif
	app.add_option("--application", application, "application to start when a headset connects (overrides the configuration)")
	        ->expected(-1);
	app.add_option("command", command, "same as --application, with its own arguments: wivrn-server [options] -- app.exe args...");

	CLI11_PARSE(app, argc, argv);

	if (*catalog)
	{
		std::cout << application_catalog_json() << '\n';
		return 0;
	}

	if (*list_apps)
	{
		for (const auto & [id, item] : list_applications())
		{
			auto title = item.name.at("");
			std::replace_if(title.begin(), title.end(), [](char c) { return c == '\t' || c == '\n' || c == '\r'; }, ' ');
			std::cout << id << '\t' << title << '\n';
		}
		return 0;
	}

	if (*list_encoders)
	{
		for (const auto & adapter : probe_amf_encoders())
			for (auto codec : adapter.codecs)
				std::cout << "AMD-AMF\t" << adapter.id << '\t' << adapter.name << '\t' << magic_enum::enum_name(codec) << '\n';
		return 0;
	}

	if (*version_flag)
	{
		std::cout << "WiVRn version " << wivrn::display_version() << std::endl;
		return 0;
	}

	if (*print_runtime)
	{
		std::cout << runtime_manifest().string() << std::endl;
		return 0;
	}

	if (not config_file.empty())
		configuration::set_config_file(config_file);

	if (not *single_session)
	{
		std::cerr << "WiVRn " << wivrn::display_version() << " starting (protocol " << std::hex << wivrn::protocol_version << std::dec << ")" << std::endl;
		std::cerr << "OpenXR runtime manifest: " << runtime_manifest().string() << std::endl;
		std::cerr << "Applications use it with XR_RUNTIME_JSON set to that path." << std::endl;
		return run_supervisor(argc, argv);
	}

	session_options options;
	options.dashboard = bool(*dashboard);
	options.application = application.empty() ? command : application;
	options.startup_app = std::move(startup_app);
#if WIVRN_FEATURE_DEBUG_GUI
	options.debug_gui = bool(*debug_gui);
#endif
	if (*no_encrypt)
		options.enc_state = wivrn_connection::encryption_state::disabled;
	else if (*pairing or (not options.dashboard and known_keys().empty()))
		options.enc_state = wivrn_connection::encryption_state::pairing;

	if (options.enc_state == wivrn_connection::encryption_state::pairing)
		options.pin = pin.empty() ? random_pin() : pin;

	try
	{
		return run_session(options);
	}
	catch (std::exception & e)
	{
		std::cerr << e.what() << std::endl;
		return session_failed;
	}
}
