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
 * @brief  wivrn-agent command line tool: connects a virtual headset, keeps the avatar alive with an idle animation
 *         and saves what it sees. It is the smoke test of the whole chain and a reference for the Python module.
 */

#include "virtual_headset.h"
#include "vr_view.h"

#include <CLI/CLI.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

using namespace std::chrono_literals;
using wivrn::agent::pose;

namespace
{
std::atomic<bool> stop_requested = false;

void on_signal(int)
{
	stop_requested = true;
}

XrQuaternionf yaw_pitch(float yaw, float pitch)
{
	// yaw around +Y, then pitch around +X
	XrQuaternionf qy{0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
	XrQuaternionf qx{std::sin(pitch / 2), 0, 0, std::cos(pitch / 2)};
	return {
	        qy.w * qx.x + qy.x * qx.w + qy.y * qx.z - qy.z * qx.y,
	        qy.w * qx.y - qy.x * qx.z + qy.y * qx.w + qy.z * qx.x,
	        qy.w * qx.z + qy.x * qx.y - qy.y * qx.x + qy.z * qx.w,
	        qy.w * qx.w - qy.x * qx.x - qy.y * qx.y - qy.z * qx.z,
	};
}

void write_wav_header(std::ofstream & f, uint32_t rate, uint16_t channels, uint32_t data_bytes)
{
	auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char *>(&v), 4); };
	auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char *>(&v), 2); };
	f.seekp(0);
	f.write("RIFF", 4);
	u32(36 + data_bytes);
	f.write("WAVEfmt ", 8);
	u32(16);
	u16(1);
	u16(channels);
	u32(rate);
	u32(rate * channels * 2);
	u16(channels * 2);
	u16(16);
	f.write("data", 4);
	u32(data_bytes);
}
} // namespace

int main(int argc, char * argv[])
{
	CLI::App app{"wivrn-agent: a virtual headset for AI agents"};
	argv = app.ensure_utf8(argv);

	wivrn::agent::headset_config config;
	std::string codec = "raw";
	std::string size;
	std::filesystem::path snapshot_dir;
	double snapshot_every = 5;
	double duration = 0;
	std::filesystem::path stop_file;
	std::filesystem::path record_audio;
	bool idle = true;

	app.add_option("--host", config.host, "WiVRn server address");
	app.add_option("--port", config.port, "WiVRn server port");
	app.add_option("--pin", config.pin, "pairing PIN shown by the server");
	app.add_option("--key", config.key_file, "private key file of this headset (created if missing)");
	app.add_option("--codec", codec, "raw, h264, h265 or av1")->check(CLI::IsMember({"raw", "h264", "h265", "av1"}));
	app.add_option("--size", size, "per-eye resolution, WxH (default 1024x1024)");
	app.add_option("--refresh", config.preferred_refresh_rate, "preferred refresh rate");
	app.add_option("--trackers", config.body_trackers, "number of body trackers (0-8)");
	app.add_flag("--tcp-only", config.tcp_only, "do not use the UDP stream socket");
	app.add_option("--snapshots", snapshot_dir, "directory where left/right PNG snapshots are written");
	app.add_option("--snapshot-every", snapshot_every, "seconds between snapshots");
	app.add_option("--duration", duration, "stop after this many seconds (0: until stopped)");
	app.add_option("--stop-file", stop_file, "kill switch: stop as soon as this file exists");
	app.add_option("--record-audio", record_audio, "opt-in: write the application audio to this WAV file");
	app.add_flag("!--no-idle", idle, "do not animate the avatar");
	bool view = false;
	app.add_flag("--view", view, "open the VR view window: what the headset receives, with the gaze marked");
	CLI11_PARSE(app, argc, argv);

	if (codec == "h264")
		config.codecs = {wivrn::h264};
	else if (codec == "h265")
		config.codecs = {wivrn::h265};
	else if (codec == "av1")
		config.codecs = {wivrn::av1};
	else
		config.codecs = {wivrn::raw};
	if (not size.empty())
	{
		unsigned w, h;
		if (sscanf(size.c_str(), "%ux%u", &w, &h) != 2)
		{
			std::cerr << "invalid size " << size << std::endl;
			return 1;
		}
		config.eye_width = w;
		config.eye_height = h;
	}

	std::signal(SIGINT, on_signal);
	std::signal(SIGTERM, on_signal);

	wivrn::agent::virtual_headset headset(config);
	std::cerr << "Connecting to " << config.host << ":" << config.port << " as \"" << config.name << "\"" << std::endl;
	try
	{
		headset.connect();
	}
	catch (std::exception & e)
	{
		std::cerr << "Connection failed: " << e.what() << std::endl;
		return 2;
	}
	std::cerr << "Connected" << std::endl;

	if (view)
	{
		try
		{
			headset.open_view("VR view: what the agent sees");
		}
		catch (std::exception & e)
		{
			std::cerr << e.what() << std::endl;
		}
	}

	if (not snapshot_dir.empty())
		std::filesystem::create_directories(snapshot_dir);

	std::ofstream wav;
	uint32_t wav_bytes = 0;
	if (not record_audio.empty())
	{
		std::cerr << "Recording the application audio to " << record_audio.string() << " (opt-in)" << std::endl;
		wav.open(record_audio, std::ios::binary);
		write_wav_header(wav, headset.speaker_sample_rate(), headset.speaker_channels(), 0);
	}

	std::mt19937 rng{std::random_device{}()};
	std::uniform_real_distribution<float> unit(-1, 1);
	auto start = std::chrono::steady_clock::now();
	auto next_snapshot = start + 2s;
	auto next_blink = start + 3s;
	auto blink_end = start;
	auto next_saccade = start + 1s;
	XrQuaternionf gaze{0, 0, 0, 1};
	uint64_t last_frame[2] = {0, 0};
	int snapshot_index = 0;
	int exit_code = 0;

	while (not stop_requested)
	{
		auto now = std::chrono::steady_clock::now();
		double t = std::chrono::duration<double>(now - start).count();

		if (not stop_file.empty() and std::filesystem::exists(stop_file))
		{
			std::cerr << "Stop file found: " << stop_file.string() << std::endl;
			break;
		}
		if (duration > 0 and t > duration)
			break;
		if (not headset.connected())
		{
			std::cerr << "Disconnected: " << headset.error() << std::endl;
			exit_code = 3;
			break;
		}

		if (idle)
		{
			// Breathing, a slow look around, blinks and small saccades: enough to look alive, nothing more
			float breathing = 0.004f * std::sin(2 * M_PI * 0.25 * t);
			float yaw = 0.12f * std::sin(2 * M_PI * 0.05 * t);
			float pitch = -0.05f + 0.03f * std::sin(2 * M_PI * 0.03 * t);
			headset.set_head(pose{.position = {0, 1.6f + breathing, 0}, .orientation = yaw_pitch(yaw, pitch)});

			if (now > next_saccade)
			{
				gaze = yaw_pitch(0.15f * unit(rng), 0.08f * unit(rng));
				headset.set_gaze(gaze);
				next_saccade = now + std::chrono::milliseconds(800 + int(1200 * (unit(rng) + 1) / 2));
			}

			std::array<float, XR_FACE_EXPRESSION2_COUNT_FB> face{};
			if (now > next_blink)
			{
				blink_end = now + 150ms;
				next_blink = now + std::chrono::milliseconds(2500 + int(3000 * (unit(rng) + 1) / 2));
			}
			if (now < blink_end)
			{
				face[XR_FACE_EXPRESSION2_EYES_CLOSED_L_FB] = 1;
				face[XR_FACE_EXPRESSION2_EYES_CLOSED_R_FB] = 1;
			}
			headset.set_face(face);
		}

		if (wav.is_open())
		{
			auto audio = headset.pop_speaker_audio();
			wav.write(reinterpret_cast<const char *>(audio.data()), audio.size() * sizeof(int16_t));
			wav_bytes += audio.size() * sizeof(int16_t);
		}
		else
		{
			headset.pop_speaker_audio(); // keep the buffer bounded
		}

		if (now > next_snapshot)
		{
			next_snapshot = now + std::chrono::milliseconds(int(snapshot_every * 1000));
			auto s = headset.stats();
			std::cerr << "[" << int(t) << "s] frames L/R " << s.frames_received[0] << "/" << s.frames_received[1]
			          << " (dropped " << s.frames_dropped[0] << "/" << s.frames_dropped[1] << "), "
			          << s.stream_width << "x" << s.stream_height << " " << s.codec << " @ " << s.refresh_rate << " Hz, "
			          << "rx " << s.bytes_received / 1'000'000 << " MB, tracking " << s.tracking_packets
			          << ", speaker samples " << s.speaker_samples << std::endl;
			if (auto v = headset.view())
				v->set_status(std::format("{} @ {:.0f} Hz  |  frames {}/{}  |  ring: gaze", s.codec, s.refresh_rate, s.frames_received[0], s.frames_received[1]));

			if (not snapshot_dir.empty())
			{
				for (int eye = 0; eye < 2; ++eye)
				{
					auto frame = headset.latest_frame(eye, last_frame[eye]);
					if (not frame)
						continue;
					last_frame[eye] = frame->frame_index;
					auto img = wivrn::agent::to_rgb(*frame);
					if (img.rgb.empty())
						continue;
					auto path = snapshot_dir / std::format("snapshot_{:04}_{}.png", snapshot_index, eye == 0 ? "left" : "right");
					stbi_write_png(path.string().c_str(), img.width, img.height, 3, img.rgb.data(), img.width * 3);
					std::cerr << "    wrote " << path.string() << " (frame " << frame->frame_index << ")" << std::endl;
				}
				// What the VR view shows: both eyes and the gaze rings
				if (auto v = headset.view())
				{
					auto img = v->capture();
					if (not img.rgb.empty())
					{
						auto path = snapshot_dir / std::format("snapshot_{:04}_view.png", snapshot_index);
						stbi_write_png(path.string().c_str(), img.width, img.height, 3, img.rgb.data(), img.width * 3);
					}
				}
				++snapshot_index;
			}
		}

		std::this_thread::sleep_for(11ms);
	}

	// Kill switch path and normal exit are the same: neutral avatar, microphone muted, connection closed
	std::cerr << "Stopping: neutral pose, microphone cleared, disconnecting" << std::endl;
	headset.close();
	if (wav.is_open())
		write_wav_header(wav, headset.speaker_sample_rate(), headset.speaker_channels(), wav_bytes);
	return exit_code;
}
