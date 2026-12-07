// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "video_encoder_raw.h"

namespace wivrn
{
struct amf_adapter
{
	std::string id, name;
	std::vector<video_codec> codecs;
};

const std::vector<amf_adapter> & probe_amf_encoders();

class video_encoder_amf final : public video_encoder_readback
{
	class session;
	std::unique_ptr<session> hardware;
	friend const std::vector<amf_adapter> & probe_amf_encoders();

public:
	video_encoder_amf(vk_bundle &, const encoder_settings &, uint8_t stream);
	~video_encoder_amf() override;
	std::optional<data> encode(uint8_t slot, uint64_t frame_id) override;
};
}
