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
 * @brief  wivrn-agent: the safety governor, which moves each governed pose toward the commanded one within the speed
 *         limits.
 *
 * The virtual headset (virtual_headset.cpp) governs the head, the controllers' grips, every joint of a hand-tracked hand
 * and the body trackers. The gaze (the eyes' orientation) is not governed. Header-only, needing nothing but the OpenXR
 * headers, so that a test can compile it alone (AvatarAgentFramework tests/cpp/test_governor.cpp).
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>
#include <stdexcept>

#include <openxr/openxr.h>

namespace wivrn::agent
{
// Safety bounds, enforced on every command (see AvatarAgentFramework AGENTS.md, "Bounded actuation")
struct actuation_limits
{
	float max_linear_speed = 3.0f;        // m/s for the head and the body trackers
	// The hands may move faster than the head, for throws: from hand height, an underarm release at about 4 m/s
	// carries about 2.5 m, and 5 m/s about 3.5 m. No throw mode: every hand movement has this limit.
	float max_hand_speed = 5.0f;          // m/s for the hands (the controllers' grips and every hand-tracking joint)
	float max_angular_speed = 12.0f;      // rad/s
	// How far a hand-tracking joint's place may be from the governed wrist: from the wrist to the fingertips is about
	// 0.2 m on a large adult hand. The joint itself, governed toward its place, can lag farther for a moment (0.39 m
	// in a probe). Without this bound, a joint kept any offset from the wrist that its target gave it.
	float max_hand_reach = 0.25f;         // m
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

// --- small quaternion / vector helpers --------------------------------------------------------------------------
inline XrVector3f operator-(const XrVector3f & a, const XrVector3f & b)
{
	return {a.x - b.x, a.y - b.y, a.z - b.z};
}
inline XrVector3f operator+(const XrVector3f & a, const XrVector3f & b)
{
	return {a.x + b.x, a.y + b.y, a.z + b.z};
}
inline XrVector3f operator*(const XrVector3f & a, float s)
{
	return {a.x * s, a.y * s, a.z * s};
}
inline float length(const XrVector3f & a)
{
	return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
}

inline XrQuaternionf normalize(XrQuaternionf q)
{
	// in double: a finite component above about 1.8e19 overflowed the float sum of squares, and the quaternion came out
	// (0, 0, 0, 0)
	double n = std::sqrt(double(q.x) * q.x + double(q.y) * q.y + double(q.z) * q.z + double(q.w) * q.w);
	if (n < 1e-6)
		return {0, 0, 0, 1};
	return {float(q.x / n), float(q.y / n), float(q.z / n), float(q.w / n)};
}

inline float dot(const XrQuaternionf & a, const XrQuaternionf & b)
{
	return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
}

inline XrQuaternionf slerp(XrQuaternionf a, XrQuaternionf b, float t)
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

inline float angle_between(const XrQuaternionf & a, const XrQuaternionf & b)
{
	return 2 * std::acos(std::clamp(std::abs(dot(a, b)), 0.f, 1.f));
}

inline XrQuaternionf multiply(const XrQuaternionf & a, const XrQuaternionf & b)
{
	return {
	        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
	        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
	        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
	        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
	};
}

inline XrQuaternionf conjugate(const XrQuaternionf & q)
{
	return {-q.x, -q.y, -q.z, q.w};
}

inline XrVector3f rotate(const XrQuaternionf & q, const XrVector3f & v)
{
	XrQuaternionf p{v.x, v.y, v.z, 0};
	auto r = multiply(multiply(q, p), conjugate(q));
	return {r.x, r.y, r.z};
}

// A NaN or an infinity passes every clamp built on comparisons (std::clamp, `distance > max_step`), so each command is
// checked for them first (otherwise a NaN pose passes the play space's clamp and the governor, and the next finite
// target is then taken at once)
inline bool finite(const XrVector3f & v)
{
	return std::isfinite(v.x) and std::isfinite(v.y) and std::isfinite(v.z);
}
inline bool finite(const XrQuaternionf & q)
{
	return std::isfinite(q.x) and std::isfinite(q.y) and std::isfinite(q.z) and std::isfinite(q.w);
}
inline bool finite(const pose & p)
{
	return finite(p.position) and finite(p.orientation);
}

// Every commanded pose passes here before it becomes a target: a non-finite one is refused, and the target stays as it was
inline const pose & require_finite(const pose & p)
{
	if (not finite(p))
		throw std::invalid_argument("a pose's position and orientation must be finite numbers");
	return p;
}

// Moves `current` toward `target` within the speed limits, over dt seconds: the position by at most max_speed * dt,
// where max_speed is the linear limit of the pose's channel (limits.max_linear_speed for the head and the body
// trackers, limits.max_hand_speed for the hands), and the orientation by at most limits.max_angular_speed * dt. A
// non-finite target is not taken: the pose stays where it is (a backstop; the setters refuse such commands).
inline pose govern(const pose & current, const pose & target, float dt, float max_speed, const actuation_limits & limits)
{
	if (not finite(target))
		return current;
	pose out;
	auto delta = target.position - current.position;
	float distance = length(delta);
	float max_step = max_speed * dt;
	out.position = distance > max_step ? current.position + delta * (max_step / distance) : target.position;

	float angle = angle_between(current.orientation, target.orientation);
	float max_angle = limits.max_angular_speed * dt;
	out.orientation = angle > max_angle ? slerp(current.orientation, target.orientation, max_angle / angle) : normalize(target.orientation);
	return out;
}

// The time a tracking tick credits to the governor: exactly the time that passed since the last tick, and at most 0.1 s,
// so that after a stall a part moves no more than 0.1 s's worth in one tick. A loop that spins is credited only the time
// that passed, never a minimum per tick (a minimum of 0.1 ms per tick, while four sends take about
// 15 us, would let a spinning loop move parts several times faster than their limits).
inline float tick_seconds(XrTime now, XrTime last)
{
	return std::clamp(float(now - last) / 1e9f, 0.0f, 0.1f);
}

// The tracking loop's rate, whatever the server or the caller asks for: 10 to 120 Hz (the same N2)
inline float tracking_rate(float asked)
{
	return std::isfinite(asked) ? std::clamp(asked, 10.0f, 120.0f) : 45.0f;
}

// Where a part moves from: where it is, else where it last was (it has just come back), else `origin` (it was never
// tracked); a non-finite pose counts as none (a backstop for a NaN target)
inline pose start_of(const std::optional<pose> & actual, const std::optional<pose> & last, const pose & origin)
{
	if (actual and finite(*actual))
		return *actual;
	if (last and finite(*last))
		return *last;
	return origin;
}

// One tracking step of a part that can be untracked (a controller, a body tracker), within its channel's linear limit
// and the angular limit. With a target, it moves toward it from where it is or, when it has just come back, from where
// it last was, or from `origin` if it was never tracked: within its channel, it never jumps. Without a target it is
// untracked, and its last pose is kept for its return. (Otherwise a target cleared for one step and set
// again would be taken as it was, at any distance.)
inline void step_part(std::optional<pose> & actual, std::optional<pose> & last, const std::optional<pose> & target, const pose & origin, float dt, float max_speed, const actuation_limits & limits)
{
	if (not target)
	{
		actual.reset();
		return;
	}
	actual = govern(start_of(actual, last, origin), *target, dt, max_speed, limits);
	last = actual;
}

// One tracking step of a hand-tracked hand. Its wrist moves and turns toward the target wrist within max_speed and
// limits.max_angular_speed. Each other joint's place is its pose in the target hand relative to the target wrist (at
// most limits.max_hand_reach away), carried with the governed wrist and turned with it; the joint is then governed
// toward that place within the same limits. So every joint, the palm included (the pose OpenComposite gives an app as
// the hand when no controller is tracked), moves within max_speed and turns within max_angular_speed. Each joint
// starts from where it is, where it last was, or `origin` (as in step_part), and every joint's last pose is kept for
// the hand's return. (Otherwise the joints would take their target orientations and offsets from the
// wrist, and a hand-tracked hand's joints would move and turn at any rate.)
template <size_t N>
inline void step_hand(std::optional<std::array<pose, N>> & actual, std::optional<std::array<pose, N>> & last, const std::optional<std::array<pose, N>> & target, size_t wrist, const pose & origin, float dt, float max_speed, const actuation_limits & limits)
{
	if (not target)
	{
		actual.reset();
		return;
	}
	const auto & t = *target;
	auto start = [&](size_t j) {
		return start_of(actual ? std::optional((*actual)[j]) : std::nullopt, last ? std::optional((*last)[j]) : std::nullopt, origin);
	};
	pose governed = govern(start(wrist), t[wrist], dt, max_speed, limits);
	// the turn that takes the target wrist onto the governed one, applied to the whole hand about the wrist
	XrQuaternionf turn = multiply(governed.orientation, conjugate(normalize(t[wrist].orientation)));
	std::array<pose, N> out;
	for (size_t j = 0; j < N; ++j)
	{
		if (j == wrist)
		{
			out[j] = governed;
			continue;
		}
		XrVector3f offset = t[j].position - t[wrist].position;
		float reach = length(offset);
		if (reach > limits.max_hand_reach)
			offset = offset * (limits.max_hand_reach / reach);
		pose place{.position = governed.position + rotate(turn, offset), .orientation = normalize(multiply(turn, t[j].orientation))};
		out[j] = govern(start(j), place, dt, max_speed, limits);
	}
	actual = out;
	last = out;
}
} // namespace wivrn::agent
