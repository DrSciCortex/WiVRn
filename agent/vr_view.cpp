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

#include "vr_view.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <future>
#include <mutex>
#include <numbers>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace wivrn::agent
{
namespace
{
// BT.709 full range, fixed point (x1024)
inline void yuv_to_rgb(int Y, int cb, int cr, int & r, int & g, int & b)
{
	r = std::clamp(Y + ((1613 * cr) >> 10), 0, 255);
	g = std::clamp(Y - ((192 * cb + 479 * cr) >> 10), 0, 255);
	b = std::clamp(Y + ((1900 * cb) >> 10), 0, 255);
}

bool valid(const video_frame & frame)
{
	return frame.width > 0 and frame.height > 0 and frame.nv12.size() >= size_t(frame.width) * frame.height * 3 / 2;
}

// NV12 to 0xAARRGGBB pixels (BGRA in memory, as GDI expects)
void to_bgra(const video_frame & frame, uint32_t * dst, size_t dst_stride)
{
	const int w = frame.width, h = frame.height;
	const uint8_t * y_plane = frame.nv12.data();
	const uint8_t * uv_plane = y_plane + size_t(w) * h;
	for (int y = 0; y < h; ++y)
	{
		const uint8_t * yrow = y_plane + size_t(y) * w;
		const uint8_t * uvrow = uv_plane + size_t(y / 2) * w;
		uint32_t * out = dst + size_t(y) * dst_stride;
		for (int x = 0; x < w; ++x)
		{
			int r, g, b;
			yuv_to_rgb(yrow[x], uvrow[x & ~1] - 128, uvrow[(x & ~1) + 1] - 128, r, g, b);
			out[x] = 0xff000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
		}
	}
}

// Where a head-relative gaze lands in an eye image rendered with `fov` (eyes parallel to the head, as the virtual
// headset renders them): normalised coordinates, origin top left
std::optional<std::pair<float, float>> gaze_point(const XrQuaternionf & q, const XrFovf & fov)
{
	// (0, 0, -1) rotated by q
	const float dx = -2 * (q.w * q.y + q.z * q.x);
	const float dy = 2 * (q.w * q.x - q.z * q.y);
	const float dz = -1 + 2 * (q.x * q.x + q.y * q.y);
	if (dz > -1e-3f)
		return std::nullopt;
	const float tx = dx / -dz, ty = dy / -dz;
	const float l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight);
	const float u = std::tan(fov.angleUp), d = std::tan(fov.angleDown);
	if (r <= l or u <= d)
		return std::nullopt;
	return std::pair{(tx - l) / (r - l), (u - ty) / (u - d)};
}

constexpr uint8_t ring_rgb[3] = {80, 255, 120};

int ring_radius(int eye_width)
{
	return std::max(6, eye_width / 25);
}

void draw_ring(rgb_image & img, int cx, int cy, int radius)
{
	auto plot = [&](int x, int y) {
		if (x < 0 or y < 0 or x >= img.width or y >= img.height)
			return;
		uint8_t * px = &img.rgb[(size_t(y) * img.width + x) * 3];
		std::copy(ring_rgb, ring_rgb + 3, px);
	};
	const int steps = std::max(64, radius * 8);
	for (int i = 0; i < steps; ++i)
	{
		float t = 2 * std::numbers::pi_v<float> * i / steps;
		for (float rr = radius - 1.f; rr <= radius + 1.f; rr += 1.f)
			plot(cx + int(std::lround(rr * std::cos(t))), cy + int(std::lround(rr * std::sin(t))));
	}
	for (int i = -radius / 3; i <= radius / 3; ++i)
	{
		plot(cx + i, cy);
		plot(cx, cy + i);
	}
}

#ifdef _WIN32
std::wstring widen(const std::string & s)
{
	if (s.empty())
		return {};
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
	std::wstring w(n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
	return w;
}
#endif
} // namespace

rgb_image to_rgb(const video_frame & frame)
{
	rgb_image img;
	if (not valid(frame))
		return img;
	img.width = frame.width;
	img.height = frame.height;
	img.rgb.resize(size_t(img.width) * img.height * 3);
	const uint8_t * y_plane = frame.nv12.data();
	const uint8_t * uv_plane = y_plane + size_t(img.width) * img.height;
	for (int y = 0; y < img.height; ++y)
	{
		const uint8_t * yrow = y_plane + size_t(y) * img.width;
		const uint8_t * uvrow = uv_plane + size_t(y / 2) * img.width;
		uint8_t * out = &img.rgb[size_t(y) * img.width * 3];
		for (int x = 0; x < img.width; ++x)
		{
			int r, g, b;
			yuv_to_rgb(yrow[x], uvrow[x & ~1] - 128, uvrow[(x & ~1) + 1] - 128, r, g, b);
			out[3 * x] = uint8_t(r);
			out[3 * x + 1] = uint8_t(g);
			out[3 * x + 2] = uint8_t(b);
		}
	}
	return img;
}

struct vr_view::impl
{
	std::string title;
	std::atomic<bool> open = false;

	// Shared with the producer threads
	mutable std::mutex mutex;
	std::array<std::optional<video_frame>, 2> pending;
	std::array<std::optional<XrFovf>, 2> fov;
	std::optional<XrQuaternionf> gaze = XrQuaternionf{0, 0, 0, 1};
	std::string status;

	// The picture: both eyes side by side, written by the window thread, read by capture()
	mutable std::mutex canvas_mutex;
	int eye_width = 0;
	int eye_height = 0;
	std::vector<uint32_t> canvas;

	// Window thread only
	std::chrono::steady_clock::time_point fps_start = std::chrono::steady_clock::now();
	int fps_frames = 0;
	float fps = 0;

	// Convert the pending frames into the canvas; true if anything changed
	bool update()
	{
		std::array<std::optional<video_frame>, 2> frames;
		{
			std::lock_guard lock(mutex);
			for (int eye = 0; eye < 2; ++eye)
			{
				frames[eye] = std::move(pending[eye]);
				pending[eye].reset();
			}
		}
		bool changed = false;
		std::lock_guard lock(canvas_mutex);
		for (int eye = 0; eye < 2; ++eye)
		{
			if (not frames[eye] or not valid(*frames[eye]))
				continue;
			const auto & frame = *frames[eye];
			if (frame.width != eye_width or frame.height != eye_height)
			{
				eye_width = frame.width;
				eye_height = frame.height;
				canvas.assign(size_t(2) * eye_width * eye_height, 0xff000000u);
			}
			to_bgra(frame, canvas.data() + size_t(eye) * eye_width, size_t(2) * eye_width);
			changed = true;
			if (eye == 0)
				++fps_frames;
		}
		auto now = std::chrono::steady_clock::now();
		float elapsed = std::chrono::duration<float>(now - fps_start).count();
		if (elapsed >= 1)
		{
			fps = fps_frames / elapsed;
			fps_frames = 0;
			fps_start = now;
		}
		return changed;
	}

#ifdef _WIN32
	std::atomic<HWND> hwnd = nullptr;
	std::thread thread;

	void paint(HWND window)
	{
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(window, &ps);
		RECT rc;
		GetClientRect(window, &rc);
		const int cw = std::max<int>(1, rc.right - rc.left), ch = std::max<int>(1, rc.bottom - rc.top);
		HDC mem = CreateCompatibleDC(dc);
		HBITMAP bitmap = CreateCompatibleBitmap(dc, cw, ch);
		HGDIOBJ old_bitmap = SelectObject(mem, bitmap);
		FillRect(mem, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));

		std::optional<XrQuaternionf> g;
		std::array<std::optional<XrFovf>, 2> eye_fov;
		std::string extra;
		{
			std::lock_guard lock(mutex);
			g = gaze;
			eye_fov = fov;
			extra = status;
		}

		constexpr int status_height = 22;
		std::string line;
		{
			std::lock_guard lock(canvas_mutex);
			if (canvas.empty())
			{
				line = std::format("{}  |  waiting for frames", title);
			}
			else
			{
				const int iw = 2 * eye_width, ih = eye_height;
				const int avail = std::max(1, ch - status_height);
				const double scale = std::min(double(cw) / iw, double(avail) / ih);
				const int dw = std::max(1, int(iw * scale)), dh = std::max(1, int(ih * scale));
				const int dx = (cw - dw) / 2, dy = status_height + (avail - dh) / 2;

				BITMAPINFO bmi{};
				bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
				bmi.bmiHeader.biWidth = iw;
				bmi.bmiHeader.biHeight = -ih; // top-down rows
				bmi.bmiHeader.biPlanes = 1;
				bmi.bmiHeader.biBitCount = 32;
				bmi.bmiHeader.biCompression = BI_RGB;
				SetStretchBltMode(mem, HALFTONE);
				SetBrushOrgEx(mem, 0, 0, nullptr);
				StretchDIBits(mem, dx, dy, dw, dh, 0, 0, iw, ih, canvas.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);

				if (g)
				{
					HPEN pen = CreatePen(PS_SOLID, 2, RGB(ring_rgb[0], ring_rgb[1], ring_rgb[2]));
					HGDIOBJ old_pen = SelectObject(mem, pen);
					HGDIOBJ old_brush = SelectObject(mem, GetStockObject(NULL_BRUSH));
					const int r = std::max(4, int(ring_radius(eye_width) * scale));
					for (int eye = 0; eye < 2; ++eye)
					{
						if (not eye_fov[eye])
							continue;
						auto pt = gaze_point(*g, *eye_fov[eye]);
						if (not pt)
							continue;
						int px = dx + int((eye + pt->first) * eye_width * scale);
						int py = dy + int(pt->second * eye_height * scale);
						Ellipse(mem, px - r, py - r, px + r, py + r);
						MoveToEx(mem, px - r / 3, py, nullptr);
						LineTo(mem, px + r / 3 + 1, py);
						MoveToEx(mem, px, py - r / 3, nullptr);
						LineTo(mem, px, py + r / 3 + 1);
					}
					SelectObject(mem, old_brush);
					SelectObject(mem, old_pen);
					DeleteObject(pen);
				}
				line = std::format("{}  |  {}x{} per eye  |  {:.0f} fps shown{}{}", title, eye_width, eye_height, fps, extra.empty() ? "" : "  |  ", extra);
			}
		}

		std::wstring text = widen(line);
		SetBkMode(mem, TRANSPARENT);
		SetTextColor(mem, RGB(225, 225, 225));
		HGDIOBJ old_font = SelectObject(mem, GetStockObject(DEFAULT_GUI_FONT));
		TextOutW(mem, 8, 4, text.c_str(), int(text.size()));
		SelectObject(mem, old_font);

		BitBlt(dc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
		SelectObject(mem, old_bitmap);
		DeleteObject(bitmap);
		DeleteDC(mem);
		EndPaint(window, &ps);
	}

	static LRESULT CALLBACK window_proc(HWND window, UINT msg, WPARAM wparam, LPARAM lparam)
	{
		auto self = reinterpret_cast<impl *>(GetWindowLongPtrW(window, GWLP_USERDATA));
		switch (msg)
		{
			case WM_NCCREATE:
				SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW *>(lparam)->lpCreateParams));
				break;
			case WM_TIMER:
				if (self and self->update())
					InvalidateRect(window, nullptr, FALSE);
				return 0;
			case WM_ERASEBKGND:
				return 1;
			case WM_PAINT:
				if (self)
				{
					self->paint(window);
					return 0;
				}
				break;
			case WM_DESTROY:
				PostQuitMessage(0);
				return 0;
		}
		return DefWindowProcW(window, msg, wparam, lparam);
	}

	void run(std::promise<void> & started)
	{
		const wchar_t * window_class = L"WiVRnAgentVrView";
		HINSTANCE instance = GetModuleHandleW(nullptr);
		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.style = CS_HREDRAW | CS_VREDRAW;
		wc.lpfnWndProc = window_proc;
		wc.hInstance = instance;
		wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW (the macro is narrow without UNICODE)
		wc.lpszClassName = window_class;
		RegisterClassExW(&wc); // fails harmlessly if already registered by an earlier view

		std::wstring wtitle = widen(title);
		HWND window = CreateWindowExW(0, window_class, wtitle.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1060, 580, nullptr, nullptr, instance, this);
		if (not window)
		{
			started.set_exception(std::make_exception_ptr(std::runtime_error(std::format("VR view: CreateWindow failed ({})", GetLastError()))));
			return;
		}
		hwnd = window;
		open = true;
		ShowWindow(window, SW_SHOWNOACTIVATE); // do not steal the keyboard focus
		SetTimer(window, 1, 15, nullptr);
		started.set_value();

		MSG msg;
		while (GetMessageW(&msg, nullptr, 0, 0) > 0)
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		open = false;
		hwnd = nullptr;
	}
#endif
};

vr_view::vr_view(const std::string & title) :
        p(std::make_unique<impl>())
{
	p->title = title;
#ifdef _WIN32
	std::promise<void> started;
	auto ready = started.get_future();
	impl * self = p.get();
	p->thread = std::thread([self, &started] { self->run(started); });
	try
	{
		ready.get();
	}
	catch (...)
	{
		p->thread.join();
		throw;
	}
#else
	throw std::runtime_error("VR view: no window backend on this platform yet (PNG snapshots still work)");
#endif
}

vr_view::~vr_view()
{
#ifdef _WIN32
	if (HWND window = p->hwnd)
		PostMessageW(window, WM_CLOSE, 0, 0);
	if (p->thread.joinable())
		p->thread.join();
#endif
}

bool vr_view::is_open() const
{
	return p->open;
}

void vr_view::submit(const video_frame & frame)
{
	if (frame.eye > 1 or not p->open)
		return;
	std::lock_guard lock(p->mutex);
	p->fov[frame.eye] = frame.fov;
	if (not p->pending[frame.eye])
		p->pending[frame.eye] = frame;
}

void vr_view::set_gaze(const std::optional<XrQuaternionf> & gaze)
{
	std::lock_guard lock(p->mutex);
	p->gaze = gaze;
}

void vr_view::set_status(const std::string & text)
{
	std::lock_guard lock(p->mutex);
	p->status = text;
}

rgb_image vr_view::capture() const
{
	std::optional<XrQuaternionf> g;
	std::array<std::optional<XrFovf>, 2> eye_fov;
	{
		std::lock_guard lock(p->mutex);
		g = p->gaze;
		eye_fov = p->fov;
	}

	rgb_image img;
	std::lock_guard lock(p->canvas_mutex);
	if (p->canvas.empty())
		return img;
	img.width = 2 * p->eye_width;
	img.height = p->eye_height;
	img.rgb.resize(size_t(img.width) * img.height * 3);
	for (size_t i = 0; i < p->canvas.size(); ++i)
	{
		uint32_t c = p->canvas[i];
		img.rgb[3 * i] = uint8_t(c >> 16);
		img.rgb[3 * i + 1] = uint8_t(c >> 8);
		img.rgb[3 * i + 2] = uint8_t(c);
	}
	if (g)
	{
		for (int eye = 0; eye < 2; ++eye)
		{
			if (not eye_fov[eye])
				continue;
			if (auto pt = gaze_point(*g, *eye_fov[eye]))
				draw_ring(img, int((eye + pt->first) * p->eye_width), int(pt->second * p->eye_height), ring_radius(p->eye_width));
		}
	}
	return img;
}
} // namespace wivrn::agent
