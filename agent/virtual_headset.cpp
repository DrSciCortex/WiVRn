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

#include "virtual_headset.h"

#include "crypto.h"
#include "protocol_version.h"
#include "secrets.h"
#include "smp.h"
#include "utils/overloaded.h"
#include "video_decoder.h"
#include "vr_view.h"
#include "wivrn_sockets.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

namespace wivrn::agent
{
namespace
{
using namespace std::chrono_literals;
using control_socket_t = typed_socket<TCP, to_headset::packets, from_headset::packets>;
using stream_socket_t = typed_socket<UDP, to_headset::packets, from_headset::packets>;

constexpr uint8_t tracked_flags = from_headset::pose_flags::orientation_valid |
                                  from_headset::pose_flags::position_valid |
                                  from_headset::pose_flags::orientation_tracked |
                                  from_headset::pose_flags::position_tracked;

// Maximum amount of audio buffered in each direction
constexpr size_t max_speaker_seconds = 10;
constexpr size_t max_mic_seconds = 5;

// --- small quaternion / vector helpers --------------------------------------------------------------------------
XrVector3f operator-(const XrVector3f & a, const XrVector3f & b)
{
	return {a.x - b.x, a.y - b.y, a.z - b.z};
}
XrVector3f operator+(const XrVector3f & a, const XrVector3f & b)
{
	return {a.x + b.x, a.y + b.y, a.z + b.z};
}
XrVector3f operator*(const XrVector3f & a, float s)
{
	return {a.x * s, a.y * s, a.z * s};
}
float length(const XrVector3f & a)
{
	return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
}

XrQuaternionf normalize(XrQuaternionf q)
{
	float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
	if (n < 1e-6f)
		return {0, 0, 0, 1};
	return {q.x / n, q.y / n, q.z / n, q.w / n};
}

float dot(const XrQuaternionf & a, const XrQuaternionf & b)
{
	return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
}

XrQuaternionf slerp(XrQuaternionf a, XrQuaternionf b, float t)
{
	float d = dot(a, b);
	if (d < 0)
	{
		b = {-b.x, -b.y, -b.z, -b.w};
		d = -d;
	}
	if (d > 0.9995f)
		return normalize({a.x + t * (b.x - a.x), a.y + t * (b.y - a.y), a.z + t * (b.z - a.z), a.w + t * (b.w - a.w)});
	float theta = std::acos(std::clamp(d, -1.f, 1.f));
	float s = std::sin(theta);
	float wa = std::sin((1 - t) * theta) / s;
	float wb = std::sin(t * theta) / s;
	return {wa * a.x + wb * b.x, wa * a.y + wb * b.y, wa * a.z + wb * b.z, wa * a.w + wb * b.w};
}

float angle_between(const XrQuaternionf & a, const XrQuaternionf & b)
{
	return 2 * std::acos(std::clamp(std::abs(dot(a, b)), 0.f, 1.f));
}

XrQuaternionf multiply(const XrQuaternionf & a, const XrQuaternionf & b)
{
	return {
	        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
	        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
	        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
	        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
	};
}

XrVector3f rotate(const XrQuaternionf & q, const XrVector3f & v)
{
	XrQuaternionf p{v.x, v.y, v.z, 0};
	XrQuaternionf c{-q.x, -q.y, -q.z, q.w};
	auto r = multiply(multiply(q, p), c);
	return {r.x, r.y, r.z};
}

XrPosef to_xr(const pose & p)
{
	return {.orientation = p.orientation, .position = p.position};
}

// Moves `current` toward `target` within the speed limits, over dt seconds
pose govern(const pose & current, const pose & target, float dt, const actuation_limits & limits)
{
	pose out;
	auto delta = target.position - current.position;
	float distance = length(delta);
	float max_step = limits.max_linear_speed * dt;
	out.position = distance > max_step ? current.position + delta * (max_step / distance) : target.position;

	float angle = angle_between(current.orientation, target.orientation);
	float max_angle = limits.max_angular_speed * dt;
	out.orientation = angle > max_angle ? slerp(current.orientation, target.orientation, max_angle / angle) : normalize(target.orientation);
	return out;
}

pose clamp_to_play_space(pose p, const actuation_limits & limits)
{
	float horizontal = std::sqrt(p.position.x * p.position.x + p.position.z * p.position.z);
	if (horizontal > limits.max_horizontal_offset)
	{
		float s = limits.max_horizontal_offset / horizontal;
		p.position.x *= s;
		p.position.z *= s;
	}
	p.position.y = std::clamp(p.position.y, limits.min_height, limits.max_height);
	p.orientation = normalize(p.orientation);
	return p;
}

sockaddr_in6 resolve(const std::string & host, int port)
{
	init_sockets();
	addrinfo hints{};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	addrinfo * result = nullptr;
	if (int err = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &result); err != 0 or not result)
		throw std::runtime_error("Cannot resolve " + host);

	sockaddr_in6 out{};
	bool found = false;
	for (auto p = result; p and not found; p = p->ai_next)
	{
		if (p->ai_family == AF_INET6)
		{
			memcpy(&out, p->ai_addr, sizeof(out));
			found = true;
		}
		else if (p->ai_family == AF_INET)
		{
			// IPv4-mapped IPv6: all sockets of the agent are dual stack
			auto v4 = reinterpret_cast<const sockaddr_in *>(p->ai_addr);
			out.sin6_family = AF_INET6;
			out.sin6_port = v4->sin_port;
			out.sin6_addr.s6_addr[10] = 0xff;
			out.sin6_addr.s6_addr[11] = 0xff;
			memcpy(&out.sin6_addr.s6_addr[12], &v4->sin_addr, 4);
			found = true;
		}
	}
	freeaddrinfo(result);
	if (not found)
		throw std::runtime_error("No usable address for " + host);
	return out;
}

crypto::key load_or_create_key(const std::string & path)
{
	if (path.empty())
		return crypto::key::generate_x448_keypair();

	if (std::filesystem::exists(path))
	{
		std::ifstream f(path);
		std::stringstream ss;
		ss << f.rdbuf();
		return crypto::key::from_private_key(ss.str());
	}

	auto key = crypto::key::generate_x448_keypair();
	std::filesystem::create_directories(std::filesystem::path(path).parent_path());
	std::ofstream f(path);
	f << key.private_key();
	return key;
}

// Frames arrive as shards; assemble them, decode and report back to the server
class video_receiver
{
	struct partial_frame
	{
		std::vector<std::optional<to_headset::video_stream_data_shard>> shards;
		XrTime first_packet = 0;
		XrTime last_packet = 0;
		bool have_last = false;
	};

	uint8_t stream;
	uint16_t width, height;
	video_codec codec;
	std::unique_ptr<video_decoder> decoder;
	std::map<uint64_t, partial_frame> frames;
	uint64_t next_expected = 0;
	std::vector<uint8_t> access_unit;
	std::function<void(from_headset::feedback)> send_feedback;
	std::function<void(video_frame &&)> deliver;

public:
	std::atomic<uint64_t> received = 0;
	std::atomic<uint64_t> dropped = 0;

	video_receiver(uint8_t stream,
	               uint16_t width,
	               uint16_t height,
	               video_codec codec,
	               std::function<void(from_headset::feedback)> send_feedback,
	               std::function<void(video_frame &&)> deliver) :
	        stream(stream), width(width), height(height), codec(codec), decoder(video_decoder::create(codec)), send_feedback(std::move(send_feedback)), deliver(std::move(deliver))
	{}

	void push(to_headset::video_stream_data_shard && shard)
	{
		if (shard.frame_idx < next_expected)
			return; // late shard of a frame already delivered or given up

		auto & frame = frames[shard.frame_idx];
		XrTime t = virtual_headset::now();
		if (frame.first_packet == 0)
			frame.first_packet = t;
		frame.last_packet = t;
		if (shard.shard_idx >= frame.shards.size())
			frame.shards.resize(shard.shard_idx + 1);
		if (shard.timing_info)
			frame.have_last = true;
		auto idx = shard.shard_idx;
		auto frame_idx = shard.frame_idx;
		frame.shards[idx] = std::move(shard);

		if (is_complete(frame))
			complete(frame_idx);
		else if (frames.size() > 4)
			give_up(frames.begin()->first); // keep a bounded window of in-flight frames
	}

private:
	static bool is_complete(const partial_frame & frame)
	{
		if (not frame.have_last or frame.shards.empty() or not frame.shards.front() or not frame.shards.front()->view_info)
			return false;
		return std::ranges::all_of(frame.shards, [](const auto & s) { return s.has_value(); });
	}

	void give_up(uint64_t frame_idx)
	{
		auto it = frames.find(frame_idx);
		if (it == frames.end())
			return;
		from_headset::feedback feedback{
		        .frame_index = frame_idx,
		        .stream_index = stream,
		        .received_first_packet = it->second.first_packet,
		        .received_last_packet = it->second.last_packet,
		};
		frames.erase(it);
		next_expected = std::max(next_expected, frame_idx + 1);
		++dropped;
		send_feedback(feedback);
	}

	void complete(uint64_t frame_idx)
	{
		// Anything older is lost: tell the server (it will send a new reference frame if needed)
		while (not frames.empty() and frames.begin()->first < frame_idx)
			give_up(frames.begin()->first);

		auto node = frames.extract(frame_idx);
		auto & frame = node.mapped();
		next_expected = frame_idx + 1;

		access_unit.clear();
		for (const auto & s: frame.shards)
			access_unit.insert(access_unit.end(), s->payload.begin(), s->payload.end());

		const auto & view = *frame.shards.front()->view_info;
		from_headset::feedback feedback{
		        .frame_index = frame_idx,
		        .stream_index = stream,
		        .received_first_packet = frame.first_packet,
		        .received_last_packet = frame.last_packet,
		        .sent_to_decoder = virtual_headset::now(),
		};

		video_frame out{
		        .eye = stream,
		        .width = width,
		        .height = height,
		        .frame_index = frame_idx,
		        .codec = codec,
		        .display_time = view.display_time,
		        .pose = view.pose[stream],
		        .fov = view.fov[stream],
		        .foveation = view.foveation[stream],
		};
		bool ok = false;
		try
		{
			ok = decoder->decode(access_unit, width, height, out.nv12);
		}
		catch (std::exception & e)
		{
			std::cerr << "wivrn-agent: decode error on stream " << int(stream) << ": " << e.what() << std::endl;
		}

		if (ok)
		{
			feedback.received_from_decoder = virtual_headset::now();
			feedback.blitted = feedback.received_from_decoder;
			feedback.displayed = feedback.received_from_decoder;
			feedback.times_displayed = 1;
			++received;
			send_feedback(feedback);
			deliver(std::move(out));
		}
		else
		{
			send_feedback(feedback);
		}
	}
};

struct input_state
{
	float value = 0;
	float pending = 0;
	bool has_pending = false;
	XrTime last_change = 0;
};
} // namespace

struct virtual_headset::impl
{
	headset_config config;
	actuation_limits limits;
	crypto::key keypair;

	std::unique_ptr<control_socket_t> control;
	std::unique_ptr<stream_socket_t> stream;

	std::atomic<bool> running = false;
	std::atomic<bool> closing = false;
	mutable std::mutex error_mutex;
	std::string error_message;

	std::jthread net_thread;
	std::jthread tracking_thread;
	std::jthread mic_thread;

	// --- commanded state (targets) and governed state -----------------------------------------------------------
	std::mutex state_mutex;
	pose head_target{.position = {0, 1.6f, 0}};
	pose head_actual{.position = {0, 1.6f, 0}};
	std::optional<XrQuaternionf> gaze = XrQuaternionf{0, 0, 0, 1};
	std::array<std::optional<pose>, 2> controller_target;
	std::array<std::optional<pose>, 2> controller_actual;
	std::array<std::optional<std::array<pose, XR_HAND_JOINT_COUNT_EXT>>, 2> hand_target;
	std::array<std::optional<std::array<pose, XR_HAND_JOINT_COUNT_EXT>>, 2> hand_actual;
	std::vector<std::optional<pose>> tracker_target;
	std::vector<std::optional<pose>> tracker_actual;
	std::array<float, XR_FACE_EXPRESSION2_COUNT_FB> face{};
	bool present = true;
	bool present_sent = false;
	std::map<device_id, input_state> inputs;
	bool inputs_dirty = true;
	XrTime inputs_sent_at = 0; // when the inputs last went; they go again once inputs_refresh has passed (send_tracking)
	static constexpr XrDuration inputs_refresh = 100'000'000;

	// --- server-driven settings ------------------------------------------------------------------------------
	std::mutex control_mutex;
	std::vector<to_headset::tracking_control::sample> pattern;
	std::atomic<float> refresh_rate = 0;
	std::optional<to_headset::video_stream_description> video_desc;
	std::optional<to_headset::audio_stream_description> audio_desc;
	std::atomic<bool> mic_enabled = false;

	// --- outputs ------------------------------------------------------------------------------------------------
	std::mutex video_mutex;
	std::array<std::unique_ptr<video_receiver>, 2> receivers;
	std::array<std::optional<video_frame>, 2> latest;
	std::function<void(const video_frame &)> frame_callback;
	mutable std::mutex view_mutex;
	std::shared_ptr<vr_view> view;

	std::mutex audio_mutex;
	std::deque<int16_t> speaker;
	std::mutex mic_mutex;
	std::deque<int16_t> mic;

	std::mutex haptics_mutex;
	std::vector<haptics_event> haptics;

	std::atomic<uint64_t> bytes_received = 0;
	std::atomic<uint64_t> bytes_sent = 0;
	std::atomic<uint64_t> tracking_packets = 0;
	std::atomic<uint64_t> speaker_samples = 0;
	std::atomic<uint64_t> mic_samples_sent = 0;

	impl(headset_config c, actuation_limits l) :
	        config(std::move(c)), limits(l), keypair(load_or_create_key(config.key_file))
	{
		tracker_target.resize(std::clamp(config.body_trackers, 0, int(from_headset::htc_body::max_tracked_poses)));
		tracker_actual.resize(tracker_target.size());
		for (int hand = 0; hand < 2; ++hand)
		{
			// Default controller pose: hands relaxed at the sides
			controller_target[hand] = pose{.position = {hand == 0 ? -0.25f : 0.25f, 0.9f, -0.1f}};
			controller_actual[hand] = controller_target[hand];
		}
	}

	void fail(const std::string & message)
	{
		{
			std::lock_guard lock(error_mutex);
			if (error_message.empty())
				error_message = message;
		}
		running = false;
	}

	template <typename T>
	void send_control(T && packet)
	{
		bytes_sent += control->send(std::forward<T>(packet));
	}

	// the bytes sent; 0 for a datagram the system dropped because its buffers were full (Windows)
	template <typename T>
	size_t send_stream(T && packet)
	{
		size_t sent = stream ? stream->send(std::forward<T>(packet)) : control->send(std::forward<T>(packet));
		bytes_sent += sent;
		return sent;
	}

	// --- connection ---------------------------------------------------------------------------------------------
	to_headset::packets receive_control(std::chrono::milliseconds timeout)
	{
		auto deadline = std::chrono::steady_clock::now() + timeout;
		while (true)
		{
			if (auto packet = control->receive_pending(&bytes_received))
				return std::move(*packet);

			pollfd fd{};
			fd.fd = control->get_fd();
			fd.events = POLLIN;
			int r = ::poll(&fd, 1, 100);
			if (r < 0)
				throw wivrn::socket_error("poll");
			if (r > 0 and (fd.revents & (POLLHUP | POLLERR)) and not(fd.revents & POLLIN))
				throw std::runtime_error("connection closed by the server");
			if (r > 0 and (fd.revents & POLLIN))
			{
				if (auto packet = control->receive(&bytes_received))
					return std::move(*packet);
			}
			if (std::chrono::steady_clock::now() > deadline)
				throw std::runtime_error("timeout waiting for the server");
		}
	}

	template <typename T>
	T expect(std::chrono::milliseconds timeout)
	{
		auto packet = receive_control(timeout);
		if (auto p = std::get_if<T>(&packet))
			return std::move(*p);
		throw std::runtime_error("unexpected packet during handshake");
	}

	void connect()
	{
		auto address = resolve(config.host, config.port);
		control = std::make_unique<control_socket_t>(address);

		send_control(from_headset::crypto_handshake{
		        .protocol_version = wivrn::protocol_version,
		        .public_key = keypair.public_key(),
		        .name = config.name,
		});

		auto crypto = expect<to_headset::crypto_handshake>(10s);
		std::string pin = "000000";
		switch (crypto.state)
		{
			case to_headset::crypto_handshake::crypto_state::encryption_disabled: {
				send_control(from_headset::crypto_handshake{});
				auto h = expect<to_headset::handshake>(10s);
				if (h.stream_port > 0 and not config.tcp_only)
				{
					stream = std::make_unique<stream_socket_t>();
					auto stream_address = address;
					stream_address.sin6_port = htons(h.stream_port);
					stream->connect(stream_address);
					stream->set_receive_buffer_size(16 * 1024 * 1024);
				}
				break;
			}

			case to_headset::crypto_handshake::crypto_state::pin_needed:
				if (config.pin.empty())
					throw std::runtime_error("the server is in pairing mode: give the PIN it shows (--pin)");
				pin = config.pin;
				try
				{
					crypto::smp pin_check;
					auto msg1 = pin_check.step1(pin);
					send_control(from_headset::pin_check_1{msg1});
					auto msg2 = expect<to_headset::pin_check_2>(10s).message;
					auto msg3 = pin_check.step3(msg2);
					send_control(from_headset::pin_check_3{msg3});
					auto msg4 = expect<to_headset::pin_check_4>(10s).message;
					if (not pin_check.step5(msg4))
						throw std::runtime_error("incorrect PIN");
				}
				catch (crypto::smp_cheated &)
				{
					throw std::runtime_error("unable to check the PIN");
				}
				[[fallthrough]];

			case to_headset::crypto_handshake::crypto_state::client_already_paired: {
				crypto::key server_key = crypto::key::from_public_key(crypto.public_key);
				secrets s{keypair, server_key, pin};
				control->set_aes_key_and_ivs(s.control_key, s.control_iv_to_headset, s.control_iv_from_headset);
				send_control(from_headset::crypto_handshake{});
				auto h = expect<to_headset::handshake>(10s);
				if (h.stream_port > 0 and not config.tcp_only)
				{
					stream = std::make_unique<stream_socket_t>();
					stream->set_aes_key_and_ivs(s.stream_key, s.stream_iv_header_to_headset, s.stream_iv_header_from_headset);
					auto stream_address = address;
					stream_address.sin6_port = htons(h.stream_port);
					stream->connect(stream_address);
					stream->set_receive_buffer_size(16 * 1024 * 1024);
				}
				break;
			}

			case to_headset::crypto_handshake::crypto_state::pairing_disabled:
				throw std::runtime_error("pairing is disabled on the server and this headset is not known");
			case to_headset::crypto_handshake::crypto_state::incompatible_version:
				throw std::runtime_error("incompatible protocol version (server and agent must be built from the same WiVRn)");
		}

		// Second handshake: on the stream socket when there is one (the server learns our UDP port from it)
		send_stream(from_headset::handshake{});
		auto deadline = std::chrono::steady_clock::now() + 10s;
		bool done = false;
		while (not done)
		{
			if (std::chrono::steady_clock::now() > deadline)
				throw std::runtime_error("timeout during the stream handshake");
			try
			{
				auto packet = receive_control(100ms);
				done = std::holds_alternative<to_headset::handshake>(packet);
			}
			catch (std::runtime_error &)
			{
				// the UDP handshake may have been lost
				if (stream)
					stream->send(from_headset::handshake{});
			}
		}

		send_control(headset_info());
		send_control(from_headset::session_state_changed{.state = XR_SESSION_STATE_FOCUSED});
		send_control(from_headset::user_presence_changed{.present = true, .change_time = now()});
		present_sent = true;

		running = true;
		net_thread = std::jthread([this](std::stop_token stop) { network_loop(stop); });
		mic_thread = std::jthread([this](std::stop_token stop) { microphone_loop(stop); });
	}

	from_headset::headset_info_packet headset_info()
	{
		from_headset::headset_info_packet info{};
		info.render_eye_width = config.eye_width;
		info.render_eye_height = config.eye_height;
		info.stream_eye_width = config.stream_width ? config.stream_width : config.eye_width;
		info.stream_eye_height = config.stream_height ? config.stream_height : config.eye_height;
		info.available_refresh_rates = config.refresh_rates;
		info.settings.preferred_refresh_rate = config.preferred_refresh_rate;
		info.settings.minimum_refresh_rate = 0;
		info.settings.fps_divider = 1;
		info.settings.bitrate_bps = config.bitrate_bps;
		info.settings.mirror_gamepad = false;
		info.settings.enabled_body_parts = 0xff;
		if (config.speaker)
			info.speaker = {{.num_channels = config.speaker_channels, .sample_rate = config.audio_sample_rate}};
		if (config.microphone)
			info.microphone = {{.num_channels = config.microphone_channels, .sample_rate = config.audio_sample_rate}};
		float h = std::tan(config.fov_horizontal_deg * float(M_PI) / 360.f);
		float v = std::tan(config.fov_vertical_deg * float(M_PI) / 360.f);
		for (auto & fov: info.fov)
			fov = {.angleLeft = -std::atan(h), .angleRight = std::atan(h), .angleUp = std::atan(v), .angleDown = -std::atan(v)};
		info.hand_tracking = config.hand_tracking;
		info.eye_gaze = config.eye_gaze;
		info.palm_pose = false;
		info.user_presence = true;
		info.passthrough = false;
		info.face_tracking = config.face_tracking ? from_headset::face_type::fb2 : from_headset::face_type::none;
		info.body_tracking = tracker_target.empty() ? from_headset::body_type::none : from_headset::body_type::htc;
		info.num_generic_trackers = tracker_target.size();
		for (auto codec: config.codecs)
		{
			auto supported = video_decoder::supported_codecs();
			if (std::ranges::contains(supported, codec))
				info.supported_codecs.push_back(codec);
		}
		if (info.supported_codecs.empty())
			info.supported_codecs = {raw};
		info.system_name = config.name;
		info.language = "en";
		info.country = "CA";
		return info;
	}

	// --- network ------------------------------------------------------------------------------------------------
	void network_loop(std::stop_token stop)
	{
		try
		{
			while (not stop.stop_requested() and running)
			{
				if (stream)
					while (auto packet = stream->receive_pending(&bytes_received))
						std::visit([this](auto && p) { handle(std::move(p)); }, std::move(*packet));
				while (auto packet = control->receive_pending(&bytes_received))
					std::visit([this](auto && p) { handle(std::move(p)); }, std::move(*packet));

				pollfd fds[2] = {};
				fds[0].fd = stream ? stream->get_fd() : -1;
				fds[0].events = stream ? POLLIN : 0;
				fds[1].fd = control->get_fd();
				fds[1].events = POLLIN;
				int r = ::poll(fds, 2, 100);
				if (r < 0)
					throw wivrn::socket_error("poll");

				if (stream and (fds[0].revents & POLLIN))
					if (auto packet = stream->receive(&bytes_received))
						std::visit([this](auto && p) { handle(std::move(p)); }, std::move(*packet));
				if (fds[1].revents & (POLLHUP | POLLERR) and not(fds[1].revents & POLLIN))
					throw std::runtime_error("connection closed by the server");
				if (fds[1].revents & POLLIN)
					if (auto packet = control->receive(&bytes_received))
						std::visit([this](auto && p) { handle(std::move(p)); }, std::move(*packet));
			}
		}
		catch (wivrn::socket_shutdown &)
		{
#ifdef _WIN32
			if (closing) // close() shut the control socket itself: not the server's doing
				return;
#endif
			fail("the server closed the connection");
		}
		catch (std::exception & e)
		{
			if (not closing)
				fail(e.what());
		}
	}

	void handle(to_headset::timesync_query && query)
	{
		send_stream(from_headset::timesync_response{.query = query.query, .response = now()});
	}

	void handle(to_headset::tracking_control && packet)
	{
		std::lock_guard lock(control_mutex);
		pattern = std::move(packet.pattern);
	}

	void handle(to_headset::video_stream_description && desc)
	{
		{
			std::lock_guard lock(video_mutex);
			for (uint8_t eye = 0; eye < 2; ++eye)
			{
				receivers[eye] = std::make_unique<video_receiver>(
				        eye,
				        desc.width,
				        desc.height,
				        desc.codec[eye],
				        [this](from_headset::feedback f) {
					        try
					        {
						        send_control(std::move(f));
					        }
					        catch (std::exception &)
					        {}
				        },
				        [this](video_frame && frame) { publish(std::move(frame)); });
			}
		}
		refresh_rate = desc.refresh_rate;
		std::cerr << "wivrn-agent: video " << desc.width << "x" << desc.height << " per eye, "
		          << magic_enum::enum_name(desc.codec[0]) << ", " << desc.refresh_rate << " Hz" << std::endl;
		{
			std::lock_guard lock(control_mutex);
			video_desc = desc;
		}
		if (not tracking_thread.joinable())
			tracking_thread = std::jthread([this](std::stop_token stop) { tracking_loop(stop); });
	}

	void handle(to_headset::video_stream_data_shard && shard)
	{
		std::lock_guard lock(video_mutex);
		if (shard.stream_item_idx < 2 and receivers[shard.stream_item_idx])
			receivers[shard.stream_item_idx]->push(std::move(shard));
	}

	void publish(video_frame && frame)
	{
		// called with video_mutex held
		if (frame_callback)
			frame_callback(frame);
		std::shared_ptr<vr_view> v;
		{
			std::lock_guard lock(view_mutex);
			v = view;
		}
		if (v)
			v->submit(frame);
		latest[frame.eye] = std::move(frame);
	}

	void handle(to_headset::audio_stream_description && desc)
	{
		std::lock_guard lock(control_mutex);
		audio_desc = desc;
	}

	void handle(audio_data && data)
	{
		std::lock_guard lock(audio_mutex);
		auto samples = reinterpret_cast<const int16_t *>(data.payload.data());
		size_t count = data.payload.size() / sizeof(int16_t);
		speaker.insert(speaker.end(), samples, samples + count);
		speaker_samples += count;
		size_t max = size_t(speaker_sample_rate_locked()) * speaker_channels_locked() * max_speaker_seconds;
		while (speaker.size() > max)
			speaker.pop_front();
	}

	void handle(to_headset::feature_control && control_packet)
	{
		if (control_packet.f == to_headset::feature_control::microphone)
			mic_enabled = control_packet.state;
	}

	void handle(to_headset::refresh_rate_change && rate)
	{
		refresh_rate = rate.hz;
		send_control(from_headset::refresh_rate_changed{.from = refresh_rate, .to = rate.hz});
	}

	void handle(to_headset::haptics && h)
	{
		std::lock_guard lock(haptics_mutex);
		if (haptics.size() < 256)
			haptics.push_back({.device = h.id, .duration_ns = h.duration.count(), .frequency = h.frequency, .amplitude = h.amplitude});
	}

	void handle(to_headset::server_message && message)
	{
		std::cerr << "wivrn-agent: server says: " << message.msg << std::endl;
	}

	// Handshake packets after the handshake, application lists, GUI tabs: nothing to do
	template <typename T>
	void handle(T &&)
	{}

	uint32_t speaker_sample_rate_locked()
	{
		std::lock_guard lock(control_mutex);
		return audio_desc and audio_desc->speaker ? audio_desc->speaker->sample_rate : config.audio_sample_rate;
	}
	uint8_t speaker_channels_locked()
	{
		std::lock_guard lock(control_mutex);
		return audio_desc and audio_desc->speaker ? audio_desc->speaker->num_channels : config.speaker_channels;
	}

	// --- tracking -----------------------------------------------------------------------------------------------
	void tracking_loop(std::stop_token stop)
	{
		XrTime last = now();
		while (not stop.stop_requested() and running)
		{
			float rate = refresh_rate > 0 ? refresh_rate.load() : config.preferred_refresh_rate;
			auto period = std::chrono::nanoseconds(int64_t(1e9 / std::max(rate, 10.f)));
			auto next = std::chrono::steady_clock::now() + period;

			XrTime t0 = now();
			float dt = std::clamp((t0 - last) / 1e9f, 1e-4f, 0.1f);
			last = t0;

			try
			{
				send_tracking(t0, dt);
			}
			catch (std::exception & e)
			{
				if (not closing)
					fail(std::string("tracking: ") + e.what());
				return;
			}
			std::this_thread::sleep_until(next);
		}
	}

	void send_tracking(XrTime t0, float dt)
	{
		std::vector<XrDuration> predictions;
		{
			std::lock_guard lock(control_mutex);
			for (const auto & sample: pattern)
				if (not std::ranges::contains(predictions, sample.prediction_ns))
					predictions.push_back(sample.prediction_ns);
		}
		if (predictions.empty())
			predictions.push_back(0);

		std::lock_guard lock(state_mutex);

		// Safety governor: the avatar moves toward the commanded poses within the speed limits
		head_actual = govern(head_actual, head_target, dt, limits);
		for (int hand = 0; hand < 2; ++hand)
		{
			if (controller_target[hand])
				controller_actual[hand] = controller_actual[hand] ? govern(*controller_actual[hand], *controller_target[hand], dt, limits) : *controller_target[hand];
			else
				controller_actual[hand].reset();

			if (hand_target[hand])
			{
				if (not hand_actual[hand])
					hand_actual[hand] = hand_target[hand];
				else
				{
					// Limit the wrist speed and move the whole hand with it
					const auto & target = *hand_target[hand];
					auto & actual = *hand_actual[hand];
					auto governed = govern(actual[XR_HAND_JOINT_WRIST_EXT], target[XR_HAND_JOINT_WRIST_EXT], dt, limits);
					auto shift = governed.position - target[XR_HAND_JOINT_WRIST_EXT].position;
					for (size_t j = 0; j < actual.size(); ++j)
						actual[j] = {.position = target[j].position + shift, .orientation = target[j].orientation};
				}
			}
			else
				hand_actual[hand].reset();
		}
		for (size_t i = 0; i < tracker_target.size(); ++i)
		{
			if (tracker_target[i])
				tracker_actual[i] = tracker_actual[i] ? govern(*tracker_actual[i], *tracker_target[i], dt, limits) : *tracker_target[i];
			else
				tracker_actual[i].reset();
		}

		for (auto prediction: predictions)
		{
			XrTime t = t0 + prediction;
			from_headset::tracking tracking{};
			bool controllers = controller_actual[0] or controller_actual[1];
			tracking.interaction_profiles = {
			        controllers ? interaction_profile::oculus_touch_controller : interaction_profile::none,
			        controllers ? interaction_profile::oculus_touch_controller : interaction_profile::none,
			        interaction_profile::none,
			};
			tracking.production_timestamp = t0;
			tracking.timestamp = t;
			tracking.view_flags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
			                      XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
			auto info_fov = headset_fov();
			for (int eye = 0; eye < 2; ++eye)
			{
				tracking.views[eye].pose = {
				        .orientation = {0, 0, 0, 1},
				        .position = {(eye == 0 ? -0.5f : 0.5f) * config.ipd, 0, 0},
				};
				tracking.views[eye].fov = info_fov;
			}

			tracking.device_poses.push_back({.pose = to_xr(head_actual), .device = device_id::HEAD, .flags = tracked_flags});

			if (config.eye_gaze and gaze)
				tracking.device_poses.push_back({
				        .pose = {.orientation = normalize(*gaze), .position = {0, 0, 0}},
				        .device = device_id::EYE_GAZE,
				        .flags = uint8_t(from_headset::pose_flags::orientation_valid | from_headset::pose_flags::orientation_tracked),
				});

			for (int hand = 0; hand < 2; ++hand)
			{
				if (not controller_actual[hand])
					continue;
				const auto & grip = *controller_actual[hand];
				// Aim ray: tilted down from the grip like a Touch controller
				XrQuaternionf tilt = {std::sin(-0.35f), 0, 0, std::cos(-0.35f)};
				pose aim{.position = grip.position + rotate(grip.orientation, {0, -0.01f, -0.05f}), .orientation = multiply(grip.orientation, tilt)};
				tracking.device_poses.push_back({.pose = to_xr(grip), .device = hand == 0 ? device_id::LEFT_GRIP : device_id::RIGHT_GRIP, .flags = tracked_flags});
				tracking.device_poses.push_back({.pose = to_xr(aim), .device = hand == 0 ? device_id::LEFT_AIM : device_id::RIGHT_AIM, .flags = tracked_flags});
			}

			if (config.face_tracking)
			{
				from_headset::tracking::fb_face2 fb{};
				fb.time = t;
				fb.weights = face;
				fb.confidences.fill(1.f);
				fb.is_valid = true;
				fb.is_eye_following_blendshapes_valid = true;
				tracking.face = fb;
			}

			send_stream(std::move(tracking));
			++tracking_packets;

			if (config.hand_tracking)
			{
				for (int hand = 0; hand < 2; ++hand)
				{
					from_headset::hand_tracking packet{
					        .production_timestamp = t0,
					        .timestamp = t,
					        .hand = hand == 0 ? from_headset::hand_tracking::left : from_headset::hand_tracking::right,
					};
					if (hand_actual[hand])
					{
						packet.joints.emplace();
						for (size_t j = 0; j < XR_HAND_JOINT_COUNT_EXT; ++j)
						{
							const auto & joint = (*hand_actual[hand])[j];
							(*packet.joints)[j] = {
							        .position = joint.position,
							        .orientation = packed_quaternion::from_quaternion(normalize(joint.orientation)),
							        .linear_velocity = {},
							        .angular_velocity = {},
							        .radius = 100, // 1 cm
							        .flags = tracked_flags,
							};
						}
					}
					send_stream(std::move(packet));
				}
			}

			if (not tracker_actual.empty())
			{
				from_headset::htc_body body{.production_timestamp = t0, .timestamp = t};
				for (size_t i = 0; i < tracker_actual.size(); ++i)
					if (tracker_actual[i])
						body.poses[i] = {.pose = to_xr(*tracker_actual[i]), .flags = tracked_flags};
				send_stream(std::move(body));
			}
		}

		// Inputs: rate-limited changes become effective here. The full state goes when it changes, and again at the
		// next frame once inputs_refresh has passed since it last went, so that a datagram lost on the way (UDP may lose
		// it) can't leave an input such as a trigger or a grip held for longer; the server applies each packet as the
		// whole state, so a repeat changes nothing. One the system reports as dropped (0 bytes sent) goes again with the
		// next frame
		if (flush_inputs(t0) or inputs_dirty or t0 - inputs_sent_at >= inputs_refresh)
		{
			from_headset::inputs packet;
			for (const auto & [id, state]: inputs)
				packet.values.push_back({.id = id, .value = state.value, .last_change_time = state.last_change});
			inputs_dirty = send_stream(std::move(packet)) == 0;
			inputs_sent_at = t0;
		}

		if (not present_sent)
		{
			send_control(from_headset::user_presence_changed{.present = present, .change_time = t0});
			present_sent = true;
		}
	}

	XrFovf headset_fov() const
	{
		float h = std::atan(std::tan(config.fov_horizontal_deg * float(M_PI) / 360.f));
		float v = std::atan(std::tan(config.fov_vertical_deg * float(M_PI) / 360.f));
		return {.angleLeft = -h, .angleRight = h, .angleUp = v, .angleDown = -v};
	}

	bool flush_inputs(XrTime t)
	{
		bool changed = false;
		XrDuration min_interval = XrDuration(1e9 / std::max(limits.max_input_changes_per_second, 1.f));
		for (auto & [id, state]: inputs)
		{
			if (state.has_pending and t - state.last_change >= min_interval)
			{
				state.value = state.pending;
				state.has_pending = false;
				state.last_change = t;
				changed = true;
			}
		}
		return changed;
	}

	// --- microphone ---------------------------------------------------------------------------------------------
	void microphone_loop(std::stop_token stop)
	{
		auto next = std::chrono::steady_clock::now();
		std::vector<int16_t> chunk;
		while (not stop.stop_requested() and running)
		{
			next += 10ms;
			std::this_thread::sleep_until(next);
			if (std::chrono::steady_clock::now() - next > 200ms)
				next = std::chrono::steady_clock::now(); // we fell behind (debugger, suspend): do not burst

			uint32_t rate;
			uint8_t channels;
			{
				std::lock_guard lock(control_mutex);
				if (not(audio_desc and audio_desc->microphone))
					continue;
				rate = audio_desc->microphone->sample_rate;
				channels = audio_desc->microphone->num_channels;
			}

			size_t count = size_t(rate) / 100 * channels;
			{
				std::lock_guard lock(mic_mutex);
				if (mic.size() < count)
					continue;
				chunk.assign(mic.begin(), mic.begin() + count);
				mic.erase(mic.begin(), mic.begin() + count);
			}
			if (not mic_enabled)
				continue;

			// Loudness bound: scale the chunk down if its peak exceeds the limit
			int peak = 0;
			for (auto s: chunk)
				peak = std::max(peak, std::abs(int(s)));
			float max_peak = limits.max_mic_peak * 32767;
			if (peak > max_peak)
			{
				float gain = max_peak / peak;
				for (auto & s: chunk)
					s = int16_t(s * gain);
			}

			try
			{
				send_control(audio_data{
				        .timestamp = now(),
				        .payload = std::span(reinterpret_cast<uint8_t *>(chunk.data()), chunk.size() * sizeof(int16_t)),
				});
				mic_samples_sent += chunk.size();
			}
			catch (std::exception & e)
			{
				if (not closing)
					fail(std::string("microphone: ") + e.what());
				return;
			}
		}
	}

	void neutralize()
	{
		{
			std::lock_guard lock(state_mutex);
			face.fill(0);
			gaze = XrQuaternionf{0, 0, 0, 1};
			for (auto & h: hand_target)
				h.reset();
			for (auto & t: tracker_target)
				t.reset();
			for (auto & [id, state]: inputs)
			{
				state.pending = 0;
				state.has_pending = state.value != 0;
			}
		}
		std::lock_guard lock(mic_mutex);
		mic.clear();
	}
};

virtual_headset::virtual_headset(headset_config config, actuation_limits limits) :
        p(std::make_unique<impl>(std::move(config), limits))
{}

virtual_headset::~virtual_headset()
{
	close();
}

XrTime virtual_headset::now()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void virtual_headset::connect()
{
	if (p->running)
		return;
	p->closing = false;
	{
		std::lock_guard lock(p->error_mutex);
		p->error_message.clear();
	}
	p->connect();
}

void virtual_headset::close()
{
	if (not p->control)
		return;
	if (p->running)
	{
		neutralize();
		// Let one tracking tick carry the neutral state
		std::this_thread::sleep_for(50ms);
	}
	p->closing = true;
	p->running = false;
#ifdef _WIN32
	// A TCP send that finds the system's buffers full is tried again for up to 5 s: the control socket is
	// shut first, so that a microphone send waiting that way fails at once and no join below waits for it
	::shutdown(p->control->get_fd(), SHUT_RDWR);
#endif
	p->tracking_thread = {};
	p->mic_thread = {};
	p->net_thread = {};
	p->stream.reset();
	p->control.reset();
}

bool virtual_headset::connected() const
{
	return p->running;
}

std::string virtual_headset::error() const
{
	std::lock_guard lock(p->error_mutex);
	return p->error_message;
}

void virtual_headset::set_head(const pose & head)
{
	std::lock_guard lock(p->state_mutex);
	p->head_target = clamp_to_play_space(head, p->limits);
}

void virtual_headset::set_gaze(const std::optional<XrQuaternionf> & gaze)
{
	std::optional<XrQuaternionf> g = gaze ? std::optional(normalize(*gaze)) : std::nullopt;
	{
		std::lock_guard lock(p->state_mutex);
		p->gaze = g;
	}
	if (auto v = view())
		v->set_gaze(g);
}

void virtual_headset::open_view(const std::string & title)
{
	auto v = std::make_shared<vr_view>(title);
	{
		std::lock_guard lock(p->state_mutex);
		v->set_gaze(p->gaze);
	}
	std::lock_guard lock(p->view_mutex);
	p->view = std::move(v);
}

void virtual_headset::close_view()
{
	std::shared_ptr<vr_view> v;
	{
		std::lock_guard lock(p->view_mutex);
		v = std::move(p->view);
	}
	// the window closes when the last reference goes
}

std::shared_ptr<vr_view> virtual_headset::view() const
{
	std::lock_guard lock(p->view_mutex);
	return p->view;
}

void virtual_headset::set_controller(int hand, const std::optional<pose> & grip)
{
	if (hand < 0 or hand > 1)
		throw std::out_of_range("hand must be 0 (left) or 1 (right)");
	std::lock_guard lock(p->state_mutex);
	p->controller_target[hand] = grip ? std::optional(clamp_to_play_space(*grip, p->limits)) : std::nullopt;
}

void virtual_headset::set_input(device_id id, float value)
{
	value = std::clamp(value, -1.f, 1.f);
	std::lock_guard lock(p->state_mutex);
	auto & state = p->inputs[id];
	if (state.value == value and not state.has_pending)
		return;
	state.pending = value;
	state.has_pending = true;
}

void virtual_headset::set_hand(int hand, const std::optional<std::array<pose, XR_HAND_JOINT_COUNT_EXT>> & joints)
{
	if (hand < 0 or hand > 1)
		throw std::out_of_range("hand must be 0 (left) or 1 (right)");
	std::lock_guard lock(p->state_mutex);
	if (not joints)
	{
		p->hand_target[hand].reset();
		return;
	}
	auto clamped = *joints;
	for (auto & joint: clamped)
		joint = clamp_to_play_space(joint, p->limits);
	p->hand_target[hand] = clamped;
}

void virtual_headset::set_tracker(int index, const std::optional<pose> & tracker)
{
	std::lock_guard lock(p->state_mutex);
	if (index < 0 or index >= int(p->tracker_target.size()))
		throw std::out_of_range("no such tracker");
	p->tracker_target[index] = tracker ? std::optional(clamp_to_play_space(*tracker, p->limits)) : std::nullopt;
}

void virtual_headset::set_face(std::span<const float> weights)
{
	std::lock_guard lock(p->state_mutex);
	size_t n = std::min(weights.size(), p->face.size());
	for (size_t i = 0; i < n; ++i)
		p->face[i] = std::clamp(weights[i], 0.f, 1.f);
}

void virtual_headset::set_present(bool present)
{
	std::lock_guard lock(p->state_mutex);
	if (p->present != present)
	{
		p->present = present;
		p->present_sent = false;
	}
}

void virtual_headset::push_microphone(std::span<const int16_t> samples)
{
	std::lock_guard lock(p->mic_mutex);
	p->mic.insert(p->mic.end(), samples.begin(), samples.end());
	size_t max = size_t(p->config.audio_sample_rate) * p->config.microphone_channels * max_mic_seconds;
	while (p->mic.size() > max)
		p->mic.pop_front();
}

void virtual_headset::clear_microphone()
{
	std::lock_guard lock(p->mic_mutex);
	p->mic.clear();
}

void virtual_headset::neutralize()
{
	p->neutralize();
}

std::optional<video_frame> virtual_headset::latest_frame(int eye, uint64_t after_index)
{
	if (eye < 0 or eye > 1)
		throw std::out_of_range("eye must be 0 (left) or 1 (right)");
	std::lock_guard lock(p->video_mutex);
	if (p->latest[eye] and p->latest[eye]->frame_index > after_index)
		return p->latest[eye];
	return std::nullopt;
}

void virtual_headset::on_frame(std::function<void(const video_frame &)> callback)
{
	std::lock_guard lock(p->video_mutex);
	p->frame_callback = std::move(callback);
}

std::vector<int16_t> virtual_headset::pop_speaker_audio()
{
	std::lock_guard lock(p->audio_mutex);
	std::vector<int16_t> out(p->speaker.begin(), p->speaker.end());
	p->speaker.clear();
	return out;
}

uint32_t virtual_headset::speaker_sample_rate() const
{
	return p->speaker_sample_rate_locked();
}

uint8_t virtual_headset::speaker_channels() const
{
	return p->speaker_channels_locked();
}

uint32_t virtual_headset::microphone_sample_rate() const
{
	std::lock_guard lock(p->control_mutex);
	return p->audio_desc and p->audio_desc->microphone ? p->audio_desc->microphone->sample_rate : p->config.audio_sample_rate;
}

uint8_t virtual_headset::microphone_channels() const
{
	std::lock_guard lock(p->control_mutex);
	return p->audio_desc and p->audio_desc->microphone ? p->audio_desc->microphone->num_channels : p->config.microphone_channels;
}

bool virtual_headset::microphone_enabled() const
{
	return p->mic_enabled;
}

std::vector<haptics_event> virtual_headset::pop_haptics()
{
	std::lock_guard lock(p->haptics_mutex);
	return std::exchange(p->haptics, {});
}

statistics virtual_headset::stats() const
{
	statistics s;
	s.bytes_received = p->bytes_received;
	s.bytes_sent = p->bytes_sent;
	s.tracking_packets = p->tracking_packets;
	s.speaker_samples = p->speaker_samples;
	s.mic_samples_sent = p->mic_samples_sent;
	s.refresh_rate = p->refresh_rate;
	std::lock_guard lock(p->video_mutex);
	for (int eye = 0; eye < 2; ++eye)
	{
		if (p->receivers[eye])
		{
			s.frames_received[eye] = p->receivers[eye]->received;
			s.frames_dropped[eye] = p->receivers[eye]->dropped;
		}
	}
	std::lock_guard lock2(p->control_mutex);
	if (p->video_desc)
	{
		s.stream_width = p->video_desc->width;
		s.stream_height = p->video_desc->height;
		s.codec = std::string(magic_enum::enum_name(p->video_desc->codec[0]));
	}
	return s;
}
} // namespace wivrn::agent
