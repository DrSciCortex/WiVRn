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

// Python bindings of the wivrn-agent virtual headset: `import wivrn_agent`.
// Poses are 7 floats (x, y, z, qx, qy, qz, qw) in the play space: metres, Y up, -Z forward.

#include "virtual_headset.h"
#include "vr_view.h"

#include <nanobind/nanobind.h>
#include <nanobind/ndarray.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/vector.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace nb = nanobind;
using namespace nb::literals;
using namespace wivrn::agent;

namespace
{
pose to_pose(const std::vector<float> & v)
{
	if (v.size() != 7)
		throw std::invalid_argument("a pose is 7 floats: x, y, z, qx, qy, qz, qw");
	return {.position = {v[0], v[1], v[2]}, .orientation = {v[3], v[4], v[5], v[6]}};
}

std::vector<float> from_pose(const XrPosef & p)
{
	return {p.position.x, p.position.y, p.position.z, p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
}

template <typename T, typename... Shape>
nb::ndarray<nb::numpy, T> owned_array(std::vector<T> && data, std::initializer_list<size_t> shape)
{
	auto heap = new std::vector<T>(std::move(data));
	nb::capsule owner(heap, [](void * p) noexcept { delete static_cast<std::vector<T> *>(p); });
	return nb::ndarray<nb::numpy, T>(heap->data(), shape.size(), shape.begin(), owner);
}

// BT.709 full range, as used by the WiVRn raw codec
std::vector<uint8_t> nv12_to_rgb(const video_frame & frame)
{
	const int w = frame.width, h = frame.height;
	std::vector<uint8_t> rgb(size_t(w) * h * 3);
	const uint8_t * y_plane = frame.nv12.data();
	const uint8_t * uv_plane = y_plane + size_t(w) * h;
	for (int y = 0; y < h; ++y)
	{
		const uint8_t * y_row = y_plane + size_t(y) * w;
		const uint8_t * uv_row = uv_plane + size_t(y / 2) * w;
		uint8_t * out = &rgb[size_t(y) * w * 3];
		for (int x = 0; x < w; ++x)
		{
			float Y = y_row[x];
			float cb = uv_row[(x & ~1)] - 128.f;
			float cr = uv_row[(x & ~1) + 1] - 128.f;
			out[3 * x + 0] = uint8_t(std::clamp(Y + 1.5748f * cr, 0.f, 255.f));
			out[3 * x + 1] = uint8_t(std::clamp(Y - 0.1873f * cb - 0.4681f * cr, 0.f, 255.f));
			out[3 * x + 2] = uint8_t(std::clamp(Y + 1.8556f * cb, 0.f, 255.f));
		}
	}
	return rgb;
}

nb::dict frame_info(const video_frame & f)
{
	nb::dict info;
	info["eye"] = f.eye;
	info["frame_index"] = f.frame_index;
	info["width"] = f.width;
	info["height"] = f.height;
	info["display_time_ns"] = f.display_time;
	info["pose"] = from_pose(f.pose);
	info["fov"] = std::vector<float>{f.fov.angleLeft, f.fov.angleRight, f.fov.angleUp, f.fov.angleDown};
	info["foveated"] = not f.foveation.x.empty();
	info["foveation_x"] = std::vector<uint16_t>(f.foveation.x.begin(), f.foveation.x.end());
	info["foveation_y"] = std::vector<uint16_t>(f.foveation.y.begin(), f.foveation.y.end());
	return info;
}

wivrn::device_id parse_input(const std::string & name)
{
	auto id = magic_enum::enum_cast<wivrn::device_id>(name);
	if (not id)
		throw std::invalid_argument("unknown input " + name + " (use wivrn device_id names, e.g. RIGHT_TRIGGER_VALUE)");
	return *id;
}
} // namespace

NB_MODULE(wivrn_agent, m)
{
	m.doc() = "wivrn-agent: a virtual WiVRn headset for AI agents";

	nb::class_<virtual_headset>(m, "VirtualHeadset")
	        .def(
	                "__init__",
	                [](virtual_headset * self,
	                   std::string host,
	                   int port,
	                   std::string name,
	                   std::string key_file,
	                   std::string pin,
	                   std::string codec,
	                   int eye_width,
	                   int eye_height,
	                   int stream_width,
	                   int stream_height,
	                   float refresh_rate,
	                   int body_trackers,
	                   bool microphone,
	                   bool tcp_only) {
		                headset_config config;
		                config.host = host;
		                config.port = port;
		                if (not name.empty())
			                config.name = name;
		                config.key_file = key_file;
		                config.pin = pin;
		                config.codecs = codec == "h264" ? std::vector{wivrn::h264} : codec == "h265" ? std::vector{wivrn::h265}
		                                                                                              : std::vector{wivrn::raw};
		                config.eye_width = eye_width;
		                config.eye_height = eye_height;
		                config.stream_width = stream_width;
		                config.stream_height = stream_height;
		                config.preferred_refresh_rate = refresh_rate;
		                config.body_trackers = body_trackers;
		                config.microphone = microphone;
		                config.tcp_only = tcp_only;
		                new (self) virtual_headset(config);
	                },
	                "host"_a = "127.0.0.1",
	                "port"_a = 9757,
	                "name"_a = "",
	                "key_file"_a = "",
	                "pin"_a = "",
	                "codec"_a = "raw",
	                "eye_width"_a = 1024,
	                "eye_height"_a = 1024,
	                "stream_width"_a = 0,
	                "stream_height"_a = 0,
	                "refresh_rate"_a = 45.f,
	                "body_trackers"_a = 3,
	                "microphone"_a = true,
	                "tcp_only"_a = false)
	        .def("connect", &virtual_headset::connect, nb::call_guard<nb::gil_scoped_release>(), "Blocking: handshake with the server and start streaming")
	        .def("close", &virtual_headset::close, nb::call_guard<nb::gil_scoped_release>(), "Neutral pose, mute, disconnect")
	        .def_prop_ro("connected", &virtual_headset::connected)
	        .def_prop_ro("error", &virtual_headset::error)
	        .def_static("now", &virtual_headset::now, "Headset clock in nanoseconds")
	        .def(
	                "set_head", [](virtual_headset & h, const std::vector<float> & p) { h.set_head(to_pose(p)); }, "pose"_a)
	        .def(
	                "set_gaze", [](virtual_headset & h, std::optional<std::vector<float>> q) {
		                if (not q)
			                return h.set_gaze(std::nullopt);
		                if (q->size() != 4)
			                throw std::invalid_argument("gaze is a quaternion qx, qy, qz, qw relative to the head");
		                h.set_gaze(XrQuaternionf{(*q)[0], (*q)[1], (*q)[2], (*q)[3]}); }, "quaternion"_a.none())
	        .def(
	                "set_controller", [](virtual_headset & h, int hand, std::optional<std::vector<float>> p) { h.set_controller(hand, p ? std::optional(to_pose(*p)) : std::nullopt); }, "hand"_a, "grip_pose"_a.none())
	        .def(
	                "set_input", [](virtual_headset & h, const std::string & name, float value) { h.set_input(parse_input(name), value); }, "name"_a, "value"_a)
	        .def(
	                "set_hand", [](virtual_headset & h, int hand, std::optional<std::vector<std::vector<float>>> joints) {
		                if (not joints)
			                return h.set_hand(hand, std::nullopt);
		                if (joints->size() != XR_HAND_JOINT_COUNT_EXT)
			                throw std::invalid_argument("26 joint poses expected (XR_EXT_hand_tracking order)");
		                std::array<pose, XR_HAND_JOINT_COUNT_EXT> j;
		                for (size_t i = 0; i < j.size(); ++i)
			                j[i] = to_pose((*joints)[i]);
		                h.set_hand(hand, j); }, "hand"_a, "joints"_a.none())
	        .def(
	                "set_tracker", [](virtual_headset & h, int index, std::optional<std::vector<float>> p) { h.set_tracker(index, p ? std::optional(to_pose(*p)) : std::nullopt); }, "index"_a, "pose"_a.none())
	        .def(
	                "set_face", [](virtual_headset & h, const std::vector<float> & w) { h.set_face(w); }, "weights"_a, "XR_FB_face_tracking2 weights (70), 0..1")
	        .def("set_present", &virtual_headset::set_present, "present"_a)
	        .def(
	                "push_microphone", [](virtual_headset & h, nb::ndarray<const int16_t, nb::ndim<1>, nb::c_contig, nb::device::cpu> samples) { h.push_microphone(std::span(samples.data(), samples.size())); }, "samples"_a, "Interleaved int16 at microphone_sample_rate")
	        .def("clear_microphone", &virtual_headset::clear_microphone)
	        .def("neutralize", &virtual_headset::neutralize)
	        .def(
	                "latest_frame", [](virtual_headset & h, int eye, uint64_t after, bool rgb) -> nb::object {
		                std::optional<video_frame> frame;
		                std::vector<uint8_t> pixels;
		                {
			                nb::gil_scoped_release release;
			                frame = h.latest_frame(eye, after);
			                if (frame and rgb)
				                pixels = nv12_to_rgb(*frame);
		                }
		                if (not frame)
			                return nb::none();
		                auto info = frame_info(*frame);
		                if (rgb)
			                return nb::make_tuple(owned_array(std::move(pixels), {frame->height, frame->width, 3}), info);
		                return nb::make_tuple(owned_array(std::move(frame->nv12), {size_t(frame->height) * 3 / 2, frame->width}), info); },
	                "eye"_a,
	                "after"_a = 0,
	                "rgb"_a = true,
	                "Most recent frame of an eye newer than `after`: (image, info) or None. image is HxWx3 RGB, or NV12 rows if rgb=False")
	        .def(
	                "pop_speaker_audio", [](virtual_headset & h) {
		                auto samples = h.pop_speaker_audio();
		                size_t n = samples.size();
		                return owned_array(std::move(samples), {n}); }, "Application audio received since the last call (interleaved int16)")
	        .def_prop_ro("speaker_sample_rate", &virtual_headset::speaker_sample_rate)
	        .def_prop_ro("speaker_channels", &virtual_headset::speaker_channels)
	        .def_prop_ro("microphone_sample_rate", &virtual_headset::microphone_sample_rate)
	        .def_prop_ro("microphone_channels", &virtual_headset::microphone_channels)
	        .def_prop_ro("microphone_enabled", &virtual_headset::microphone_enabled)
	        .def("pop_haptics", [](virtual_headset & h) {
		        nb::list out;
		        for (const auto & e: h.pop_haptics())
		        {
			        nb::dict d;
			        d["device"] = std::string(magic_enum::enum_name(e.device));
			        d["duration_ns"] = e.duration_ns;
			        d["frequency"] = e.frequency;
			        d["amplitude"] = e.amplitude;
			        out.append(d);
		        }
		        return out;
	        })
	        .def("open_view", &virtual_headset::open_view, "title"_a = "VR view",
	             "Open the VR view window: what the headset receives, gaze marked. Closing it never stops the headset.")
	        .def("close_view", &virtual_headset::close_view, nb::call_guard<nb::gil_scoped_release>())
	        .def_prop_ro("view_open", [](virtual_headset & h) {
		        auto v = h.view();
		        return v and v->is_open(); })
	        .def(
	                "capture_view", [](virtual_headset & h) -> nb::object {
		                auto v = h.view();
		                if (not v)
			                return nb::none();
		                rgb_image img;
		                {
			                nb::gil_scoped_release release;
			                img = v->capture();
		                }
		                if (img.rgb.empty())
			                return nb::none();
		                return nb::cast(owned_array(std::move(img.rgb), {size_t(img.height), size_t(img.width), 3})); },
	                "What the VR view shows (HxWx3 RGB, both eyes side by side with the gaze rings), or None")
	        .def("stats", [](virtual_headset & h) {
		        statistics s;
		        {
			        // the headset's video lock can be held through a TCP send that blocks while the server doesn't read
			        // (its frame feedback goes out under it, as in a paused session): wait for it without Python's
			        // lock, as latest_frame does, so the agent's other threads (a stop watcher among them) go on
			        nb::gil_scoped_release release;
			        s = h.stats();
		        }
		        nb::dict d;
		        d["bytes_received"] = s.bytes_received;
		        d["bytes_sent"] = s.bytes_sent;
		        d["frames_received"] = std::vector<uint64_t>{s.frames_received[0], s.frames_received[1]};
		        d["frames_dropped"] = std::vector<uint64_t>{s.frames_dropped[0], s.frames_dropped[1]};
		        d["tracking_packets"] = s.tracking_packets;
		        d["speaker_samples"] = s.speaker_samples;
		        d["mic_samples_sent"] = s.mic_samples_sent;
		        d["refresh_rate"] = s.refresh_rate;
		        d["stream_width"] = s.stream_width;
		        d["stream_height"] = s.stream_height;
		        d["codec"] = s.codec;
		        return d;
	        });
}
