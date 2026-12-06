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

#include "video_decoder.h"

#include <cstring>
#include <stdexcept>
#include <string>

#if WIVRN_AGENT_HAVE_FFMPEG
extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#endif

namespace wivrn::agent
{
namespace
{
class raw_decoder : public video_decoder
{
public:
	bool decode(std::span<const uint8_t> access_unit, uint16_t width, uint16_t height, std::vector<uint8_t> & nv12) override
	{
		size_t expected = size_t(width) * height * 3 / 2;
		if (access_unit.size() < expected)
			return false;
		nv12.assign(access_unit.begin(), access_unit.begin() + expected);
		return true;
	}
};

#if WIVRN_AGENT_HAVE_FFMPEG
class ffmpeg_decoder : public video_decoder
{
	AVCodecContext * ctx = nullptr;
	AVPacket * packet = nullptr;
	AVFrame * frame = nullptr;
	SwsContext * sws = nullptr;

public:
	explicit ffmpeg_decoder(video_codec codec)
	{
		AVCodecID id;
		switch (codec)
		{
			case h264:
				id = AV_CODEC_ID_H264;
				break;
			case h265:
				id = AV_CODEC_ID_HEVC;
				break;
			case av1:
				id = AV_CODEC_ID_AV1;
				break;
			default:
				throw std::runtime_error("codec not supported by the agent decoder");
		}
		const AVCodec * decoder = codec == av1 ? avcodec_find_decoder_by_name("libdav1d") : avcodec_find_decoder(id);
		if (not decoder)
			throw std::runtime_error("FFmpeg decoder not available");
		ctx = avcodec_alloc_context3(decoder);
		ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
		ctx->flags2 |= AV_CODEC_FLAG2_FAST;
		// Slice threads add no latency, frame threads would add one frame per thread
		ctx->thread_type = FF_THREAD_SLICE;
		ctx->thread_count = 2;
		if (avcodec_open2(ctx, decoder, nullptr) < 0)
			throw std::runtime_error("avcodec_open2 failed");
		packet = av_packet_alloc();
		frame = av_frame_alloc();
	}

	~ffmpeg_decoder() override
	{
		sws_freeContext(sws);
		av_frame_free(&frame);
		av_packet_free(&packet);
		avcodec_free_context(&ctx);
	}

	bool decode(std::span<const uint8_t> access_unit, uint16_t width, uint16_t height, std::vector<uint8_t> & nv12) override
	{
		packet->data = const_cast<uint8_t *>(access_unit.data());
		packet->size = static_cast<int>(access_unit.size());
		if (avcodec_send_packet(ctx, packet) < 0)
			return false;

		bool got = false;
		while (avcodec_receive_frame(ctx, frame) == 0)
		{
			int w = std::min<int>(width, frame->width);
			int h = std::min<int>(height, frame->height);
			sws = sws_getCachedContext(sws, w, h, AVPixelFormat(frame->format), w, h, AV_PIX_FMT_NV12, SWS_POINT, nullptr, nullptr, nullptr);
			nv12.assign(size_t(width) * height * 3 / 2, 0);
			uint8_t * dst[2] = {nv12.data(), nv12.data() + size_t(width) * height};
			int dst_stride[2] = {width, width};
			sws_scale(sws, frame->data, frame->linesize, 0, h, dst, dst_stride);
			got = true;
		}
		return got;
	}
};
#endif
} // namespace

std::unique_ptr<video_decoder> video_decoder::create(video_codec codec)
{
	if (codec == raw)
		return std::make_unique<raw_decoder>();
#if WIVRN_AGENT_HAVE_FFMPEG
	return std::make_unique<ffmpeg_decoder>(codec);
#else
	throw std::runtime_error("wivrn-agent was built without FFmpeg: only the raw codec is available");
#endif
}

std::vector<video_codec> video_decoder::supported_codecs()
{
#if WIVRN_AGENT_HAVE_FFMPEG
	if (avcodec_find_decoder_by_name("libdav1d"))
		return {h264, h265, av1, raw};
	return {h264, h265, raw};
#else
	return {raw};
#endif
}
} // namespace wivrn::agent
