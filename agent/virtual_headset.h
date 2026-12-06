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
 * @brief  wivrn-agent: a headless "virtual headset" that an AI agent wears.
 *
 * It speaks the WiVRn protocol exactly like the standalone headset client (it is built from the same packet
 * definitions, so the protocol version always matches the server), but every sensor is fed by the program instead of
 * by hardware: head pose, eye gaze, controllers and their inputs, hand joints, full-body trackers, face expression
 * weights and microphone audio. What the server streams back to a headset, per-eye video frames and the application
 * audio, is handed to the program.
 *
 * All setters are thread-safe and take effect at the next tracking sample. Safety bounds (speed, range, loudness,
 * input rate) are enforced here, below any higher level controller, so that no caller can bypass them.
 */

#pragma once

#include "wivrn_packets.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace wivrn::agent
{
class vr_view;

struct headset_config
{
	std::string host = "127.0.0.1";
	int port = 9757;

	// Shown to the server (pairing list) and to OpenXR applications (system name): always identifies an AI
	std::string name = "AI agent (WiVRn virtual headset)";
	// PEM private key of this headset; generated on first connection. Empty: ephemeral key.
	std::string key_file;
	// PIN to use when the server is in pairing mode
	std::string pin;

	// Rendering resolution requested per eye. A smaller stream size enables gaze-contingent foveated encoding on the
	// server; 0 means "same as the rendering size" (no foveation).
	uint16_t eye_width = 1024;
	uint16_t eye_height = 1024;
	uint16_t stream_width = 0;
	uint16_t stream_height = 0;

	std::vector<float> refresh_rates = {30, 45, 60, 72, 90};
	float preferred_refresh_rate = 45;
	uint32_t bitrate_bps = 20'000'000;
	// In order of preference. raw: uncompressed NV12, only sensible on a local link.
	std::vector<video_codec> codecs = {raw};

	// Symmetric field of view per eye, and distance between the eyes
	float fov_horizontal_deg = 100;
	float fov_vertical_deg = 100;
	float ipd = 0.063f;

	bool hand_tracking = true;
	bool eye_gaze = true;
	bool face_tracking = true;
	// Generic trackers (HTC body tracking type); OpenComposite exposes them to OpenVR applications as trackers.
	// Order: hips, left foot, right foot, chest, left knee, right knee, left elbow, right elbow.
	int body_trackers = 3;

	bool speaker = true;
	bool microphone = true;
	uint32_t audio_sample_rate = 48000;
	uint8_t speaker_channels = 2;
	uint8_t microphone_channels = 1;

	bool tcp_only = false;
};

// Safety bounds, enforced on every command (see AvatarAgentFramework AGENTS.md, "Bounded actuation")
struct actuation_limits
{
	float max_linear_speed = 3.0f;        // m/s for head, hands and trackers
	float max_angular_speed = 12.0f;      // rad/s
	float max_horizontal_offset = 3.0f;   // m from the origin of the play space (locomotion uses the thumbstick)
	float min_height = 0.0f;              // m
	float max_height = 2.5f;              // m
	float max_mic_peak = 0.7f;            // linear, of full scale
	float max_input_changes_per_second = 20;
};

struct pose
{
	XrVector3f position{0, 0, 0};
	XrQuaternionf orientation{0, 0, 0, 1};
};

struct video_frame
{
	uint8_t eye = 0;
	uint16_t width = 0;
	uint16_t height = 0;
	uint64_t frame_index = 0;
	video_codec codec = raw;
	// Headset clock (see virtual_headset::now), and the eye pose / field of view the frame was rendered for
	XrTime display_time = 0;
	XrPosef pose{};
	XrFovf fov{};
	// Non-empty when the frame is foveated (warped): run lengths as in to_headset::foveation_parameter
	to_headset::foveation_parameter foveation;
	// width * height luma, then width * height / 2 interleaved CbCr (NV12)
	std::vector<uint8_t> nv12;
};

struct haptics_event
{
	device_id device;
	int64_t duration_ns;
	float frequency;
	float amplitude;
};

struct statistics
{
	uint64_t bytes_received = 0;
	uint64_t bytes_sent = 0;
	uint64_t frames_received[2] = {0, 0};
	uint64_t frames_dropped[2] = {0, 0};
	uint64_t tracking_packets = 0;
	uint64_t speaker_samples = 0;
	uint64_t mic_samples_sent = 0;
	float refresh_rate = 0;
	uint16_t stream_width = 0;
	uint16_t stream_height = 0;
	std::string codec;
};

class virtual_headset
{
	struct impl;
	std::unique_ptr<impl> p;

public:
	explicit virtual_headset(headset_config config, actuation_limits limits = {});
	~virtual_headset();
	virtual_headset(const virtual_headset &) = delete;
	virtual_headset & operator=(const virtual_headset &) = delete;

	// Blocking: connects, performs the (possibly pairing) handshake and starts the background threads
	void connect();
	// Neutral pose, mute, disconnect. Safe to call more than once.
	void close();
	bool connected() const;
	// Why the connection ended, empty while connected
	std::string error() const;

	// Headset clock, in nanoseconds; all timestamps exchanged with the server use it
	static XrTime now();

	// --- AI -> avatar ---------------------------------------------------------------------------------------
	// Head pose in the play space (Y up, -Z forward, metres), the eyes are placed ipd apart around it
	void set_head(const pose & head);
	// Gaze orientation relative to the head (identity: straight ahead). nullopt: eyes not tracked.
	void set_gaze(const std::optional<XrQuaternionf> & gaze);
	// Controller grip pose in the play space; nullopt when the controller is not tracked
	void set_controller(int hand, const std::optional<pose> & grip);
	// Button, trigger, thumbstick... value (0..1, or -1..1 for axes)
	void set_input(device_id id, float value);
	// 26 XR_EXT_hand_tracking joints (play space); nullopt when the hand is not tracked
	void set_hand(int hand, const std::optional<std::array<pose, XR_HAND_JOINT_COUNT_EXT>> & joints);
	// Generic body tracker (index as in headset_config::body_trackers); nullopt when not tracked
	void set_tracker(int index, const std::optional<pose> & tracker);
	// XR_FB_face_tracking2 expression weights, 0..1
	void set_face(std::span<const float> weights);
	// User presence (headset worn); applications may pause when false
	void set_present(bool present);
	// Microphone samples, interleaved int16 at the microphone rate / channel count announced by the server
	void push_microphone(std::span<const int16_t> samples);
	// Drop pending microphone audio (kill switch, barge-in)
	void clear_microphone();
	// Face weights zero, gaze straight, hands and trackers dropped, controller inputs released, microphone cleared
	void neutralize();

	// --- avatar -> AI ---------------------------------------------------------------------------------------
	// Most recent complete frame for an eye (0 left, 1 right), if newer than `after_index`
	std::optional<video_frame> latest_frame(int eye, uint64_t after_index = 0);
	// Called from the network thread for every complete frame (keep it short)
	void on_frame(std::function<void(const video_frame &)> callback);
	// Application audio sent to the headset speaker (interleaved int16), drained by the call
	std::vector<int16_t> pop_speaker_audio();
	uint32_t speaker_sample_rate() const;
	uint8_t speaker_channels() const;
	uint32_t microphone_sample_rate() const;
	uint8_t microphone_channels() const;
	// Whether the server currently wants microphone audio
	bool microphone_enabled() const;
	std::vector<haptics_event> pop_haptics();
	statistics stats() const;

	// --- for people watching --------------------------------------------------------------------------------
	// Open the "VR view" window (vr_view.h): both eyes as received, with the gaze marked. Throws
	// std::runtime_error when the platform has no window backend. Closing the window never stops the headset.
	void open_view(const std::string & title = "VR view");
	void close_view();
	// The open view, or nullptr
	std::shared_ptr<vr_view> view() const;
};
} // namespace wivrn::agent
