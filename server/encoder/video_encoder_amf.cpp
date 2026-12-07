// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_encoder_amf.h"
#include "encoder_settings.h"
#include "util/u_logging.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <wil/resource.h>
#include <AMF/core/Factory.h>
#include <AMF/components/ColorSpace.h>
#include <AMF/components/VideoEncoderVCE.h>
#include <AMF/components/VideoEncoderHEVC.h>
#include <AMF/components/VideoEncoderAV1.h>
#include <chrono>
#include <format>
#include <thread>

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

namespace wivrn
{
namespace
{
void check(AMF_RESULT result, const char * operation)
{
	if (result != AMF_OK)
		throw std::runtime_error(std::format("AMD AMF {} failed ({})", operation, int(result)));
}

struct adapter_info
{
	std::string id, name;
	ComPtr<IDXGIAdapter1> adapter;
};

std::vector<adapter_info> adapters()
{
	ComPtr<IDXGIFactory1> factory;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		return {};
	std::vector<adapter_info> result;
	for (UINT i = 0;; ++i)
	{
		ComPtr<IDXGIAdapter1> adapter;
		if (FAILED(factory->EnumAdapters1(i, &adapter)))
			break;
		DXGI_ADAPTER_DESC1 desc{};
		if (FAILED(adapter->GetDesc1(&desc)) || desc.VendorId != 0x1002 || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
			continue;
		char utf8[512]{};
		WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8, sizeof(utf8), nullptr, nullptr);
		result.push_back({std::format("{:08x}{:08x}", uint32_t(desc.AdapterLuid.HighPart), desc.AdapterLuid.LowPart), utf8, adapter});
	}
	return result;
}

amf::AMFFactory * amf_factory()
{
	static wil::unique_hmodule dll{LoadLibraryExW(AMF_DLL_NAME, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
	static auto * factory = [] {
		auto init = dll ? reinterpret_cast<AMFInit_Fn>(GetProcAddress(dll.get(), AMF_INIT_FUNCTION_NAME)) : nullptr;
		if (!init)
			throw std::runtime_error("AMD AMF runtime is unavailable");
		amf::AMFFactory * result = nullptr;
		check(init(AMF_FULL_VERSION, &result), "initialization");
		return result;
	}();
	return factory;
}

struct codec_properties
{
	const wchar_t * component, * usage, * bitrate, * fps, * force, * header, * full_range, * query_timeout;
	const wchar_t * profile, * primaries, * transfer;
	amf_int64 low_latency, keyframe;
};
codec_properties properties(video_codec codec)
{
	switch (codec)
	{
	case h264:
		return {AMFVideoEncoderVCE_AVC, AMF_VIDEO_ENCODER_USAGE, AMF_VIDEO_ENCODER_TARGET_BITRATE, AMF_VIDEO_ENCODER_FRAMERATE,
		        AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_INSERT_SPS, AMF_VIDEO_ENCODER_FULL_RANGE_COLOR,
		        AMF_VIDEO_ENCODER_QUERY_TIMEOUT, AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE, AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES,
		        AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC, AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY, AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR};
	case h265:
		return {AMFVideoEncoder_HEVC, AMF_VIDEO_ENCODER_HEVC_USAGE, AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, AMF_VIDEO_ENCODER_HEVC_FRAMERATE,
		        AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR,
		        AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE, AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES,
		        AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC, AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY, AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR};
	case av1:
		return {AMFVideoEncoder_AV1, AMF_VIDEO_ENCODER_AV1_USAGE, AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE, AMF_VIDEO_ENCODER_AV1_FRAMERATE,
		        AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE, AMF_VIDEO_ENCODER_AV1_FORCE_INSERT_SEQUENCE_HEADER, AMF_VIDEO_ENCODER_AV1_OUTPUT_FULL_RANGE_COLOR,
		        AMF_VIDEO_ENCODER_AV1_QUERY_TIMEOUT, AMF_VIDEO_ENCODER_AV1_OUTPUT_COLOR_PROFILE, AMF_VIDEO_ENCODER_AV1_OUTPUT_COLOR_PRIMARIES,
		        AMF_VIDEO_ENCODER_AV1_OUTPUT_TRANSFER_CHARACTERISTIC, AMF_VIDEO_ENCODER_AV1_USAGE_ULTRA_LOW_LATENCY, AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE_KEY};
	default:
		throw std::runtime_error("Unsupported AMD AMF codec");
	}
}
} // namespace

class video_encoder_amf::session
{
	video_codec codec;
	codec_properties props;
	uint32_t width, height;
	ComPtr<ID3D11Device> device;
	amf::AMFContextPtr context;
	amf::AMFComponentPtr component;

public:
	session(const adapter_info & adapter, video_codec codec, uint32_t w, uint32_t h, float fps, uint32_t bitrate) :
	        codec(codec), props(properties(codec)), width(w), height(h)
	{
		if (FAILED(D3D11CreateDevice(adapter.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
		                             D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)))
			throw std::runtime_error("Cannot create AMD D3D11 video device");
		auto factory = amf_factory();
		check(factory->CreateContext(&context), "context creation");
		check(context->InitDX11(device.Get()), "D3D11 initialization");
		check(factory->CreateComponent(context, props.component, &component), "encoder creation");
		amf::AMFCapsPtr caps;
		check(component->GetCaps(&caps), "encoder capabilities");
		if (caps->GetAccelerationType() != amf::AMF_ACCEL_HARDWARE)
			throw std::runtime_error("AMF did not report a hardware encoder");
		check(component->SetProperty(props.usage, props.low_latency), "low latency mode");
		check(component->SetProperty(props.profile, amf_int64(AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_709)), "BT.709 color profile");
		check(component->SetProperty(props.primaries, amf_int64(AMF_COLOR_PRIMARIES_BT709)), "BT.709 primaries");
		check(component->SetProperty(props.transfer, amf_int64(AMF_COLOR_TRANSFER_CHARACTERISTIC_IEC61966_2_1)), "sRGB transfer function");
		check(component->SetProperty(props.full_range, true), "full range video");
		update(fps, bitrate);
		check(component->Init(amf::AMF_SURFACE_NV12, width, height), "NV12 encoder initialization");
		// Drivers with blocking QueryOutput can wake as soon as the frame is ready.
		component->SetProperty(props.query_timeout, amf_int64(10));
	}
	~session()
	{
		component->Terminate();
		context->Terminate();
	}
	void update(float fps, uint32_t bitrate)
	{
		if (fps > 0)
			check(component->SetProperty(props.fps, AMFConstructRate(uint32_t(fps * 1000), 1000)), "frame rate");
		if (bitrate)
			check(component->SetProperty(props.bitrate, amf_int64(bitrate)), "bitrate");
	}
	std::shared_ptr<std::vector<uint8_t>> encode(std::span<const uint8_t> pixels, bool keyframe)
	{
		amf::AMFSurfacePtr surface;
		check(context->AllocSurface(amf::AMF_MEMORY_HOST, amf::AMF_SURFACE_NV12, width, height, &surface), "input surface");
		size_t y_size = size_t(width) * height;
		for (int plane = 0; plane < 2; ++plane)
		{
			auto p = surface->GetPlaneAt(plane);
			auto dst = static_cast<uint8_t *>(p->GetNative());
			for (uint32_t row = 0; row < (plane ? height / 2 : height); ++row, dst += p->GetHPitch())
			{
				if (plane && pixels.size() == y_size)
					memset(dst, 128, width); // the alpha stream only carries luma
				else
					memcpy(dst, pixels.data() + (plane ? y_size : 0) + size_t(row) * width, width);
			}
		}
		check(surface->Convert(amf::AMF_MEMORY_DX11), "NV12 upload");
		if (keyframe)
		{
			check(surface->SetProperty(props.force, props.keyframe), "request keyframe");
			check(surface->SetProperty(props.header, true), "request sequence header");
			if (codec == h264)
				check(surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true), "request PPS");
		}
		check(component->SubmitInput(surface), "submit frame");
		auto deadline = std::chrono::steady_clock::now() + 1s;
		do
		{
			amf::AMFDataPtr data;
			auto result = component->QueryOutput(&data);
			if (result != AMF_REPEAT)
				check(result, "receive frame");
			if (data)
			{
				amf::AMFBufferPtr buffer(data);
				auto begin = static_cast<uint8_t *>(buffer->GetNative());
				if (!buffer->GetSize())
					throw std::runtime_error("AMF returned an empty frame");
				return std::make_shared<std::vector<uint8_t>>(begin, begin + buffer->GetSize());
			}
			std::this_thread::sleep_for(250us);
		} while (std::chrono::steady_clock::now() < deadline);
		component->Flush();
		throw std::runtime_error("AMD AMF timed out encoding a frame");
	}
};

const std::vector<amf_adapter> & probe_amf_encoders()
{
	static auto supported = [] {
		std::vector<amf_adapter> result;
		std::vector<uint8_t> pixels(640 * 480 * 3 / 2, 128);
		for (const auto & adapter : adapters())
		{
			amf_adapter entry{adapter.id, adapter.name, {}};
			for (auto codec : {h264, h265, av1})
			{
				try
				{
					video_encoder_amf::session encoder(adapter, codec, 640, 480, 72, 8'000'000);
					encoder.encode(pixels, true);
					entry.codecs.push_back(codec);
				}
				catch (const std::exception & e)
				{
					U_LOG_I("AMF probe on %s for codec %d: %s", adapter.name.c_str(), int(codec), e.what());
				}
			}
			if (!entry.codecs.empty())
				result.push_back(std::move(entry));
		}
		return result;
	}();
	return supported;
}

video_encoder_amf::video_encoder_amf(vk_bundle & vk, const encoder_settings & settings, uint8_t stream) :
        video_encoder_readback(vk, settings, stream, std::make_unique<default_idr_handler>())
{
	for (const auto & adapter : adapters())
	{
		if (settings.device && *settings.device != adapter.id)
			continue;
		const auto & supported = probe_amf_encoders();
		auto found = std::ranges::find(supported, adapter.id, &amf_adapter::id);
		if (found != supported.end() && std::ranges::contains(found->codecs, settings.codec))
		{
			hardware = std::make_unique<session>(adapter, settings.codec, settings.width, settings.height, settings.fps, settings.bitrate);
			return;
		}
	}
	throw std::runtime_error("Selected AMD adapter is unavailable");
}
video_encoder_amf::~video_encoder_amf() = default;

std::optional<video_encoder::data> video_encoder_amf::encode(uint8_t slot, uint64_t frame_id)
{
	auto pixels = read_frame(slot);
	if (pixels.empty())
		return {};
	auto & handler = static_cast<default_idr_handler &>(*idr);
	try
	{
		hardware->update(pending_framerate.exchange(0), pending_bitrate.exchange(0));
		bool keyframe = handler.get_type(frame_id, stream_idx) == default_idr_handler::frame_type::i;
		auto bytes = hardware->encode(pixels, keyframe);
		return data{.encoder = this, .span = *bytes, .mem = bytes, .prefer_control = keyframe};
	}
	catch (const std::exception & e)
	{
		U_LOG_E("AMD encoder stream %d: %s", stream_idx, e.what());
		idr->reset();
		return {};
	}
}
}
