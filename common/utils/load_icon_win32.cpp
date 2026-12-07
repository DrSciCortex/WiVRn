// SPDX-License-Identifier: GPL-3.0-or-later
#include "load_icon.h"

#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <unordered_map>

namespace wivrn
{
namespace
{
struct imaging
{
	ULONG_PTR token{};
	imaging()
	{
		Gdiplus::GdiplusStartupInput input;
		Gdiplus::GdiplusStartup(&token, &input, nullptr);
	}
	~imaging() { if (token) Gdiplus::GdiplusShutdown(token); }
};

std::vector<icon> make_icon(const std::filesystem::path & path)
{
	using namespace Gdiplus;
	static imaging gdiplus;
	if (!gdiplus.token) return {};
	std::unique_ptr<Bitmap> input;
	SHFILEINFOW info{};
	if (_wcsicmp(path.extension().c_str(), L".exe") == 0)
	{
		if (!SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info), SHGFI_ICON | SHGFI_LARGEICON)) return {};
		input.reset(Bitmap::FromHICON(info.hIcon));
		DestroyIcon(info.hIcon);
	}
	else input.reset(Bitmap::FromFile(path.c_str()));
	if (!input || input->GetLastStatus() != Ok || !input->GetWidth() || !input->GetHeight()) return {};

	// Bound the PNG so even an incompressible icon fits in one control packet.
	double scale = std::min(1., 112. / std::max(input->GetWidth(), input->GetHeight()));
	int w = std::max(1, int(std::round(input->GetWidth() * scale)));
	int h = std::max(1, int(std::round(input->GetHeight() * scale)));
	Bitmap thumbnail(w, h, PixelFormat32bppARGB);
	{
		Graphics g(&thumbnail);
		g.Clear(Color(0, 0, 0, 0));
		g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
		if (g.DrawImage(input.get(), 0, 0, w, h) != Ok) return {};
	}
	const CLSID png_encoder{0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0, 0, 0xf8, 0x1e, 0xf3, 0x2e}};
	Microsoft::WRL::ComPtr<IStream> stream;
	if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || thumbnail.Save(stream.Get(), &png_encoder) != Ok) return {};
	STATSTG stat{};
	if (FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart > 64 * 1024) return {};
	icon result{w, h, 32, std::vector<std::byte>(stat.cbSize.LowPart)};
	ULONG read{};
	if (FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr)) ||
	    FAILED(stream->Read(result.png_data.data(), stat.cbSize.LowPart, &read)) || read != stat.cbSize.LowPart) return {};
	return {std::move(result)};
}
} // namespace

const std::vector<icon> & load_icon(const std::filesystem::path & file)
{
	struct cached_icon { std::filesystem::file_time_type stamp; std::vector<icon> icons; };
	static thread_local std::unordered_map<std::filesystem::path, cached_icon> cache;
	std::error_code ec;
	auto stamp = std::filesystem::last_write_time(file, ec);
	auto it = cache.find(file);
	if (it != cache.end() && it->second.stamp == stamp) return it->second.icons;
	if (cache.size() >= 256) cache.clear();
	return cache.insert_or_assign(file, cached_icon{stamp, make_icon(file)}).first->second.icons;
}
} // namespace wivrn
