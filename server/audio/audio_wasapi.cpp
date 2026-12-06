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

#include "audio_wasapi.h"

#include "driver/configuration.h"
#include "driver/wivrn_session.h"
#include "os/os_time.h"
#include "util/u_logging.h"
#include "utils/ring_buffer.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <initguid.h>

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <propkeydef.h> // DEFINE_PROPERTYKEY, dropped by WIN32_LEAN_AND_MEAN
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>
#include <windows.h>
#include <wrl/client.h>
#include <wrl/implements.h>

using Microsoft::WRL::ComPtr;

namespace wivrn
{
namespace
{
std::atomic<uint32_t> capture_process_id = 0;

// Buffer requested from the audio engine, in 100 ns units
constexpr REFERENCE_TIME buffer_duration = 200'000; // 20 ms

struct com_scope
{
	HRESULT hr;
	com_scope() :
	        hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
	~com_scope()
	{
		if (SUCCEEDED(hr))
			CoUninitialize();
	}
};

void check(HRESULT hr, const char * what)
{
	if (FAILED(hr))
		throw std::system_error(hr, std::system_category(), what);
}

std::wstring widen(const std::string & s)
{
	if (s.empty())
		return {};
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	std::wstring w(n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
	return w;
}

std::string narrow(const std::wstring & w)
{
	if (w.empty())
		return {};
	int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
	std::string s(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
	return s;
}

std::wstring lower(std::wstring s)
{
	std::ranges::transform(s, s.begin(), ::towlower);
	return s;
}

std::wstring friendly_name(IMMDevice * device)
{
	ComPtr<IPropertyStore> props;
	if (FAILED(device->OpenPropertyStore(STGM_READ, &props)))
		return {};
	PROPVARIANT value;
	PropVariantInit(&value);
	std::wstring name;
	if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &value)) and value.vt == VT_LPWSTR)
		name = value.pwszVal;
	PropVariantClear(&value);
	return name;
}

// First active endpoint whose friendly name contains `part` (case insensitive)
ComPtr<IMMDevice> find_device(EDataFlow flow, const std::string & part, std::vector<std::string> * all_names = nullptr)
{
	ComPtr<IMMDeviceEnumerator> enumerator;
	check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)), "MMDeviceEnumerator");
	ComPtr<IMMDeviceCollection> collection;
	check(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &collection), "EnumAudioEndpoints");

	UINT count = 0;
	collection->GetCount(&count);
	auto needle = lower(widen(part));
	ComPtr<IMMDevice> found;
	for (UINT i = 0; i < count; ++i)
	{
		ComPtr<IMMDevice> device;
		if (FAILED(collection->Item(i, &device)))
			continue;
		auto name = friendly_name(device.Get());
		if (all_names)
			all_names->push_back(narrow(name));
		if (not found and not needle.empty() and lower(name).find(needle) != std::wstring::npos)
			found = device;
	}
	return found;
}

WAVEFORMATEX pcm16_format(uint8_t channels, uint32_t sample_rate)
{
	WAVEFORMATEX format{};
	format.wFormatTag = WAVE_FORMAT_PCM;
	format.nChannels = channels;
	format.nSamplesPerSec = sample_rate;
	format.wBitsPerSample = 16;
	format.nBlockAlign = channels * sizeof(int16_t);
	format.nAvgBytesPerSec = sample_rate * format.nBlockAlign;
	return format;
}

// Completion handler for ActivateAudioInterfaceAsync; FtmBase makes it agile, which the API requires
class activation_handler : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                               Microsoft::WRL::FtmBase,
                                                               IActivateAudioInterfaceCompletionHandler>
{
public:
	HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	HRESULT result = E_FAIL;
	ComPtr<IAudioClient> client;

	~activation_handler()
	{
		CloseHandle(done);
	}

	STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation * operation) override
	{
		ComPtr<IUnknown> unknown;
		HRESULT activate_result = E_FAIL;
		result = operation->GetActivateResult(&activate_result, &unknown);
		if (SUCCEEDED(result))
			result = activate_result;
		if (SUCCEEDED(result))
			result = unknown.As(&client);
		SetEvent(done);
		return S_OK;
	}
};

// Loopback of one process tree (Windows 10 2004 and later)
ComPtr<IAudioClient> process_loopback_client(uint32_t pid)
{
	AUDIOCLIENT_ACTIVATION_PARAMS params{};
	params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
	params.ProcessLoopbackParams.TargetProcessId = pid;
	params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

	PROPVARIANT activate_params{};
	activate_params.vt = VT_BLOB;
	activate_params.blob.cbSize = sizeof(params);
	activate_params.blob.pBlobData = reinterpret_cast<BYTE *>(&params);

	auto handler = Microsoft::WRL::Make<activation_handler>();
	ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
	check(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &activate_params, handler.Get(), &operation),
	      "ActivateAudioInterfaceAsync");
	if (WaitForSingleObject(handler->done, 5000) != WAIT_OBJECT_0)
		throw std::runtime_error("process loopback activation timed out");
	check(handler->result, "process loopback activation");
	return handler->client;
}

class wasapi_device : public audio_device
{
	wivrn_session & session;
	to_headset::audio_stream_description desc;

	std::string speaker_mode;
	std::string mic_device;

	utils::ring_buffer<audio_data, 100> mic_samples;
	std::atomic<size_t> mic_buffer_size_bytes = 0;
	std::atomic<bool> mic_active = false;

	std::jthread speaker_thread;
	std::jthread mic_thread;

public:
	wasapi_device(const from_headset::headset_info_packet & info, wivrn_session & session) :
	        session(session)
	{
		auto config = configuration();
		speaker_mode = config.audio_speaker_capture;
		mic_device = config.audio_mic_device;

		com_scope com;
		std::vector<std::string> render_names;
		if (info.microphone and not mic_device.empty())
		{
			if (find_device(eRender, mic_device, &render_names))
				desc.microphone = {.num_channels = info.microphone->num_channels, .sample_rate = info.microphone->sample_rate};
			else
			{
				U_LOG_W("Microphone output device \"%s\" not found; the headset microphone is disabled", mic_device.c_str());
				for (auto & name: render_names)
					U_LOG_W("    available output device: %s", name.c_str());
			}
		}
		else if (info.microphone)
		{
			U_LOG_I("No audio-mic-device configured: the headset microphone is disabled. Set it to a virtual cable input (e.g. \"CABLE Input\")");
		}

		if (info.speaker and speaker_mode != "none")
			desc.speaker = {.num_channels = info.speaker->num_channels, .sample_rate = info.speaker->sample_rate};

		if (desc.speaker)
			speaker_thread = std::jthread([this](std::stop_token stop) { run_speaker(stop); });
		if (desc.microphone)
			mic_thread = std::jthread([this](std::stop_token stop) { run_microphone(stop); });
	}

	~wasapi_device() override
	{
		speaker_thread = {};
		mic_thread = {};
	}

	void process_mic_data(audio_data && sample) override
	{
		auto size = sample.payload.size_bytes();
		if (mic_samples.write(std::move(sample)))
			mic_buffer_size_bytes += size;
	}

	void pause() override {}

	void resume() override
	{
		session.send_control(to_headset::audio_stream_description{desc});
		session.send_control(to_headset::feature_control{to_headset::feature_control::microphone, mic_active.load()});
	}

private:
	ComPtr<IAudioClient> open_speaker_source(const WAVEFORMATEX & format, DWORD & flags)
	{
		flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

		if (speaker_mode == "process")
		{
			// Wait a little for the application started by the server
			for (int i = 0; i < 50 and capture_process_id == 0; ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
			if (uint32_t pid = capture_process_id)
			{
				try
				{
					auto client = process_loopback_client(pid);
					flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
					U_LOG_I("Speaker: capturing the audio of process %u and its children", pid);
					return client;
				}
				catch (std::exception & e)
				{
					U_LOG_W("Process loopback failed (%s), capturing the default output device instead", e.what());
				}
			}
			else
				U_LOG_I("Speaker: no application process known, capturing the default output device");
		}

		ComPtr<IMMDeviceEnumerator> enumerator;
		check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)), "MMDeviceEnumerator");
		ComPtr<IMMDevice> device;
		if (speaker_mode == "process" or speaker_mode == "system")
		{
			check(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device), "GetDefaultAudioEndpoint");
			flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
			U_LOG_I("Speaker: loopback of \"%s\"", narrow(friendly_name(device.Get())).c_str());
		}
		else
		{
			device = find_device(eCapture, speaker_mode);
			if (not device)
				throw std::runtime_error("capture device \"" + speaker_mode + "\" not found");
			U_LOG_I("Speaker: capturing \"%s\"", narrow(friendly_name(device.Get())).c_str());
		}

		ComPtr<IAudioClient> client;
		check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client), "IMMDevice::Activate");
		return client;
	}

	void run_speaker(std::stop_token stop)
	{
		com_scope com;
		try
		{
			auto format = pcm16_format(desc.speaker->num_channels, desc.speaker->sample_rate);
			DWORD flags = 0;
			auto client = open_speaker_source(format, flags);
			check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, buffer_duration, 0, &format, nullptr), "IAudioClient::Initialize (speaker)");

			ComPtr<IAudioCaptureClient> capture;
			check(client->GetService(IID_PPV_ARGS(&capture)), "IAudioCaptureClient");
			check(client->Start(), "IAudioClient::Start (speaker)");

			const size_t frame_size = format.nBlockAlign;
			std::vector<uint8_t> chunk;
			while (not stop.stop_requested())
			{
				// Loopback streams do not reliably signal events: poll at twice the engine period
				std::this_thread::sleep_for(std::chrono::milliseconds(5));

				UINT32 packet_frames = 0;
				while (SUCCEEDED(capture->GetNextPacketSize(&packet_frames)) and packet_frames > 0)
				{
					BYTE * data = nullptr;
					UINT32 frames = 0;
					DWORD buffer_flags = 0;
					if (FAILED(capture->GetBuffer(&data, &frames, &buffer_flags, nullptr, nullptr)))
						break;

					chunk.resize(frames * frame_size);
					if (buffer_flags & AUDCLNT_BUFFERFLAGS_SILENT)
						std::ranges::fill(chunk, 0);
					else
						memcpy(chunk.data(), data, chunk.size());
					capture->ReleaseBuffer(frames);

					try
					{
						session.send_control(audio_data{
						        .timestamp = session.get_offset().to_headset(os_monotonic_get_ns()),
						        .payload = std::span(chunk),
						});
					}
					catch (std::exception & e)
					{
						U_LOG_D("Failed to send audio data: %s", e.what());
					}
				}
			}
			client->Stop();
		}
		catch (std::exception & e)
		{
			U_LOG_E("Speaker capture stopped: %s", e.what());
		}
	}

	void run_microphone(std::stop_token stop)
	{
		com_scope com;
		try
		{
			auto device = find_device(eRender, mic_device);
			if (not device)
				throw std::runtime_error("output device \"" + mic_device + "\" not found");

			auto format = pcm16_format(desc.microphone->num_channels, desc.microphone->sample_rate);
			ComPtr<IAudioClient> client;
			check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client), "IMMDevice::Activate");
			check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
			                         AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
			                         buffer_duration,
			                         0,
			                         &format,
			                         nullptr),
			      "IAudioClient::Initialize (microphone)");

			HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			client->SetEventHandle(event);
			UINT32 buffer_frames = 0;
			client->GetBufferSize(&buffer_frames);
			ComPtr<IAudioRenderClient> render;
			check(client->GetService(IID_PPV_ARGS(&render)), "IAudioRenderClient");
			check(client->Start(), "IAudioClient::Start (microphone)");
			U_LOG_I("Microphone: playing the headset microphone into \"%s\"", narrow(friendly_name(device.Get())).c_str());

			mic_active = true;
			session.send_control(to_headset::feature_control{to_headset::feature_control::microphone, true});

			const size_t frame_size = format.nBlockAlign;
			audio_data current;
			while (not stop.stop_requested())
			{
				WaitForSingleObject(event, 50);

				UINT32 padding = 0;
				if (FAILED(client->GetCurrentPadding(&padding)))
					break;
				UINT32 available = buffer_frames - padding;
				if (available == 0)
					continue;

				BYTE * out = nullptr;
				if (FAILED(render->GetBuffer(available, &out)))
					continue;

				size_t written = 0;
				const size_t wanted = available * frame_size;
				while (written < wanted)
				{
					if (current.payload.empty())
					{
						auto next = mic_samples.read();
						if (not next)
							break;
						current = std::move(*next);
					}
					size_t n = std::min(wanted - written, current.payload.size_bytes());
					memcpy(out + written, current.payload.data(), n);
					current.payload = current.payload.subspan(n);
					written += n;
					mic_buffer_size_bytes -= n;
				}
				// Underrun: the rest is silence
				if (written < wanted)
					memset(out + written, 0, wanted - written);
				render->ReleaseBuffer(available, 0);

				// Drop excess data so that latency does not accumulate (same 80 ms target as the pipewire backend)
				size_t target = frame_size * desc.microphone->sample_rate * 8 / 100;
				while (mic_buffer_size_bytes > target and mic_samples.size() > 1)
				{
					auto dropped = mic_samples.read();
					if (not dropped)
						break;
					mic_buffer_size_bytes -= dropped->payload.size_bytes();
				}
			}

			mic_active = false;
			client->Stop();
			CloseHandle(event);
		}
		catch (std::exception & e)
		{
			mic_active = false;
			U_LOG_E("Microphone playback stopped: %s", e.what());
		}
	}
};
} // namespace

void set_audio_capture_process(uint32_t pid)
{
	capture_process_id = pid;
}

std::unique_ptr<audio_device> create_wasapi_handle(
        const from_headset::headset_info_packet & info,
        wivrn_session & session)
{
	try
	{
		return std::make_unique<wasapi_device>(info, session);
	}
	catch (std::exception & e)
	{
		U_LOG_W("WASAPI backend creation failed: %s", e.what());
		return nullptr;
	}
}
} // namespace wivrn
