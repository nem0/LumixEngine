#define NOGDI
#define NOCRYPT
#include <windows.h>
#include <objbase.h>

#include "core/allocator.h"
#include "core/atomic.h"
#include "core/crt.h"
#include "core/log.h"
#include "core/math.h"
#include "core/profiler.h"
#include "core/string.h"

#include "audio_device.h"

#pragma comment(lib, "ole32.lib")

namespace Lumix {

// Hand-written subset of the XAudio2 2.8 / 2.9 ABI (xaudio2.h, xapofx.h). XAudio2 is loaded at runtime,
// so neither the SDK headers nor xaudio2.lib are needed.
// The layout must match the SDK exactly: every interface declares all of its methods in vtable order,
// including the unused ones, and structs are packed to 1 byte like in the SDK.
namespace xa {

#pragma pack(push, 1)

struct IXAudio2Voice;
struct IXAudio2SourceVoice;
struct IXAudio2SubmixVoice;
struct IXAudio2MasteringVoice;
struct IXAudio2VoiceCallback;
struct FilterParameters;	// only passed by pointer to methods we never call
struct PerformanceData;		// ditto
struct DebugConfiguration;	// ditto

constexpr u32 COMMIT_NOW = 0;
constexpr u32 LOOP_INFINITE = 255;
constexpr u32 VOICE_NOSAMPLESPLAYED = 0x100;
constexpr u32 PROCESSOR1 = 0x1;
constexpr u32 AUDIO_CATEGORY_GAME_EFFECTS = 6;
constexpr float MIN_FREQ_RATIO = 1 / 1024.f;

struct VoiceDetails { u32 creation_flags, active_flags, input_channels, input_sample_rate; };
struct SendDescriptor { u32 flags; IXAudio2Voice* output_voice; };
struct VoiceSends { u32 send_count; SendDescriptor* sends; };
struct EffectDescriptor { IUnknown* effect; BOOL initial_state; u32 output_channels; };
struct EffectChain { u32 effect_count; EffectDescriptor* effects; };

struct Buffer {
	u32 flags;
	u32 audio_bytes;
	const u8* audio_data;
	u32 play_begin;		// in samples
	u32 play_length;	// 0 = to the end of the buffer
	u32 loop_begin;
	u32 loop_length;	// 0 = to the end of the buffer
	u32 loop_count;		// 0 = no loop, LOOP_INFINITE
	void* context;
};

struct BufferWMA { const u32* decoded_packet_cumulative_bytes; u32 packet_count; };

struct VoiceState {
	void* current_buffer_context;
	u32 buffers_queued;
	u64 samples_played;
};

struct EchoInitData { float max_delay; };
struct EchoParameters { float wet_dry_mix, feedback, delay; };

struct __declspec(novtable) IXAudio2EngineCallback {
	virtual void STDMETHODCALLTYPE OnProcessingPassStart() = 0;
	virtual void STDMETHODCALLTYPE OnProcessingPassEnd() = 0;
	virtual void STDMETHODCALLTYPE OnCriticalError(HRESULT error) = 0;
};

struct __declspec(novtable) IXAudio2 : IUnknown {
	virtual HRESULT STDMETHODCALLTYPE RegisterForCallbacks(IXAudio2EngineCallback* callback) = 0;
	virtual void STDMETHODCALLTYPE UnregisterForCallbacks(IXAudio2EngineCallback* callback) = 0;
	virtual HRESULT STDMETHODCALLTYPE CreateSourceVoice(IXAudio2SourceVoice** voice, const WAVEFORMATEX* format, u32 flags, float max_frequency_ratio, IXAudio2VoiceCallback* callback, const VoiceSends* sends, const EffectChain* effects) = 0;
	virtual HRESULT STDMETHODCALLTYPE CreateSubmixVoice(IXAudio2SubmixVoice** voice, u32 input_channels, u32 input_sample_rate, u32 flags, u32 processing_stage, const VoiceSends* sends, const EffectChain* effects) = 0;
	virtual HRESULT STDMETHODCALLTYPE CreateMasteringVoice(IXAudio2MasteringVoice** voice, u32 input_channels, u32 input_sample_rate, u32 flags, LPCWSTR device_id, const EffectChain* effects, u32 stream_category) = 0;
	virtual HRESULT STDMETHODCALLTYPE StartEngine() = 0;
	virtual void STDMETHODCALLTYPE StopEngine() = 0;
	virtual HRESULT STDMETHODCALLTYPE CommitChanges(u32 operation_set) = 0;
	virtual void STDMETHODCALLTYPE GetPerformanceData(PerformanceData* data) = 0;
	virtual void STDMETHODCALLTYPE SetDebugConfiguration(const DebugConfiguration* config, void* reserved) = 0;
};

// not derived from IUnknown, voices are freed with DestroyVoice
struct __declspec(novtable) IXAudio2Voice {
	virtual void STDMETHODCALLTYPE GetVoiceDetails(VoiceDetails* details) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetOutputVoices(const VoiceSends* sends) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetEffectChain(const EffectChain* effects) = 0;
	virtual HRESULT STDMETHODCALLTYPE EnableEffect(u32 effect_index, u32 operation_set) = 0;
	virtual HRESULT STDMETHODCALLTYPE DisableEffect(u32 effect_index, u32 operation_set) = 0;
	virtual void STDMETHODCALLTYPE GetEffectState(u32 effect_index, BOOL* enabled) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetEffectParameters(u32 effect_index, const void* params, u32 params_size, u32 operation_set) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetEffectParameters(u32 effect_index, void* params, u32 params_size) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetFilterParameters(const FilterParameters* params, u32 operation_set) = 0;
	virtual void STDMETHODCALLTYPE GetFilterParameters(FilterParameters* params) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetOutputFilterParameters(IXAudio2Voice* destination, const FilterParameters* params, u32 operation_set) = 0;
	virtual void STDMETHODCALLTYPE GetOutputFilterParameters(IXAudio2Voice* destination, FilterParameters* params) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetVolume(float volume, u32 operation_set) = 0;
	virtual void STDMETHODCALLTYPE GetVolume(float* volume) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetChannelVolumes(u32 channels, const float* volumes, u32 operation_set) = 0;
	virtual void STDMETHODCALLTYPE GetChannelVolumes(u32 channels, float* volumes) = 0;
	// levels[src + src_channels * dst]
	virtual HRESULT STDMETHODCALLTYPE SetOutputMatrix(IXAudio2Voice* destination, u32 src_channels, u32 dst_channels, const float* levels, u32 operation_set) = 0;
	virtual void STDMETHODCALLTYPE GetOutputMatrix(IXAudio2Voice* destination, u32 src_channels, u32 dst_channels, float* levels) = 0;
	virtual void STDMETHODCALLTYPE DestroyVoice() = 0;
};

struct __declspec(novtable) IXAudio2SourceVoice : IXAudio2Voice {
	virtual HRESULT STDMETHODCALLTYPE Start(u32 flags, u32 operation_set) = 0;
	virtual HRESULT STDMETHODCALLTYPE Stop(u32 flags, u32 operation_set) = 0;
	virtual HRESULT STDMETHODCALLTYPE SubmitSourceBuffer(const Buffer* buffer, const BufferWMA* buffer_wma) = 0;
	virtual HRESULT STDMETHODCALLTYPE FlushSourceBuffers() = 0;
	virtual HRESULT STDMETHODCALLTYPE Discontinuity() = 0;
	virtual HRESULT STDMETHODCALLTYPE ExitLoop(u32 operation_set) = 0;
	virtual void STDMETHODCALLTYPE GetState(VoiceState* state, u32 flags) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetFrequencyRatio(float ratio, u32 operation_set) = 0;
	virtual void STDMETHODCALLTYPE GetFrequencyRatio(float* ratio) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetSourceSampleRate(u32 sample_rate) = 0;
};

struct __declspec(novtable) IXAudio2MasteringVoice : IXAudio2Voice {
	virtual HRESULT STDMETHODCALLTYPE GetChannelMask(DWORD* channel_mask) = 0;
};

using XAudio2CreateFn = HRESULT(WINAPI*)(IXAudio2** xaudio, u32 flags, u32 processor);
using CreateFXFn = HRESULT(__cdecl*)(REFCLSID clsid, IUnknown** effect, const void* init_data, u32 init_data_size);

static const GUID CLSID_FX_ECHO = { 0x5039D740, 0xF736, 0x449A, { 0x84, 0xD3, 0xA5, 0x62, 0x02, 0x55, 0x7B, 0x87 } };

#pragma pack(pop)

#ifdef _WIN64
	static_assert(sizeof(Buffer) == 44);
	static_assert(sizeof(VoiceState) == 20);
	static_assert(sizeof(EffectDescriptor) == 16);
	static_assert(sizeof(EffectChain) == 12);
#endif

} // namespace xa


namespace {

constexpr u32 OUTPUT_CHANNELS = 2;				// stereo mastering voice, like the primary buffer of the DirectSound device
constexpr float MAX_FREQUENCY_RATIO = 4.f;		// passed to CreateSourceVoice, setFrequency can not go above it
constexpr float MIN_DISTANCE = 2.f;				// 3D attenuation, same as the DirectSound device
constexpr float MAX_DISTANCE = 10000.f;
constexpr float MAX_ECHO_DELAY_MS = 2000.f;
constexpr float RETRY_INTERVAL = 1.f;			// seconds between attempts to recreate a lost device

// AudioDevice volume 0..1 maps linearly to -100..0 dB, the same curve the DirectSound device uses
float volumeToGain(float volume) {
	if (volume <= 0) return 0;
	if (volume >= 1) return 1;
	return powf(10.f, -5.f * (1 - volume));
}

// XAudio2 calls this from its own thread
struct EngineCallback final : xa::IXAudio2EngineCallback {
	// one profiler block per mixing pass (~10ms), on XAudio2's thread
	void STDMETHODCALLTYPE OnProcessingPassStart() override {
		if (!thread_named) {
			profiler::setThreadName("XAudio2");
			thread_named = true;
		}
		profiler::beginBlock("XAudio2 mix");
		in_pass = true;
	}

	void STDMETHODCALLTYPE OnProcessingPassEnd() override {
		// registering in the middle of a pass gives an end without a start
		if (!in_pass) return;
		profiler::endBlock();
		in_pass = false;
	}

	void STDMETHODCALLTYPE OnCriticalError(HRESULT) override { lost = 1; }

	// call before registering, while no XAudio2 thread uses this
	void reset() {
		lost = 0;
		thread_named = false;
		in_pass = false;
	}

	AtomicI32 lost = 0;
	// only touched on XAudio2's thread once registered
	bool thread_named = false;
	bool in_pass = false;
};

struct XAudio2Device final : AudioDevice {
	// one source voice per buffer, BufferHandle is the index into m_voices
	struct Voice {
		xa::IXAudio2SourceVoice* handle = nullptr;	// null while the engine is lost
		const u8* data = nullptr;					// owned by the caller, must stay alive until stop()
		u32 total_samples = 0;
		u32 channels = 0;
		u32 sample_rate = 0;
		bool used = false;
		bool is_3d = false;
		bool looped = false;			// as requested by the last play()
		bool playing = false;			// play() was called, pause() / stop() was not
		bool submitted = false;			// the data is queued on handle
		bool submitted_looped = false;
		bool ended = false;				// finished before the engine was recreated
		bool echo_enabled = false;
		u32 play_begin = 0;				// first sample of the submitted buffer, or where the next submit starts
		u64 samples_base = 0;			// SamplesPlayed at the time of the submit
		float gain = 1;
		float frequency_ratio = 1;
		xa::EchoParameters echo = {};
		DVec3 position = DVec3(0);
	};

	~XAudio2Device() {
		destroyEngine();
		if (m_library) FreeLibrary(m_library);
		if (m_com_initialized) CoUninitialize();
	}

	bool init() {
		PROFILE_FUNCTION();
		// RPC_E_CHANGED_MODE means COM is already initialized differently on this thread, which works too
		m_com_initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));

		m_library = LoadLibraryExA("xaudio2_9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!m_library) m_library = LoadLibraryExA("xaudio2_8.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!m_library) {
			logError("Failed to load xaudio2_9.dll or xaudio2_8.dll.");
			return false;
		}

		m_create = (xa::XAudio2CreateFn)(void*)GetProcAddress(m_library, "XAudio2Create");
		m_create_fx = (xa::CreateFXFn)(void*)GetProcAddress(m_library, "CreateFX");
		if (!m_create) {
			logError("Failed to get XAudio2Create from the XAudio2 dll.");
			return false;
		}

		return createEngine(true);
	}

	bool createEngine(bool log_errors) {
		HRESULT hr = m_create(&m_xaudio, 0, xa::PROCESSOR1);
		if (FAILED(hr)) {
			if (log_errors) logError("Failed to create XAudio2. Error code: ", (u32)hr);
			m_xaudio = nullptr;
			return false;
		}

		m_callback.reset();
		m_xaudio->RegisterForCallbacks(&m_callback);

		hr = m_xaudio->CreateMasteringVoice(&m_master, OUTPUT_CHANNELS, 0, 0, nullptr, nullptr, xa::AUDIO_CATEGORY_GAME_EFFECTS);
		if (FAILED(hr)) {
			if (log_errors) logError("Failed to create XAudio2 mastering voice. Error code: ", (u32)hr);
			m_master = nullptr;
			destroyEngine();
			return false;
		}
		m_master->SetVolume(m_master_volume, xa::COMMIT_NOW);
		return true;
	}

	void destroyEngine() {
		for (Voice& v : m_voices) {
			if (!v.handle) continue;
			v.handle->DestroyVoice();
			v.handle = nullptr;
			v.submitted = false;
		}
		if (m_master) {
			m_master->DestroyVoice();
			m_master = nullptr;
		}
		if (m_xaudio) {
			m_xaudio->UnregisterForCallbacks(&m_callback);
			m_xaudio->Release();
			m_xaudio = nullptr;
		}
	}

	// the device stops working when the output device is unplugged or the default device changes
	void recreateEngine() {
		for (Voice& v : m_voices) {
			if (!v.handle) continue;
			const u32 pos = currentSample(v);
			v.ended = v.submitted && pos >= v.total_samples;
			v.play_begin = pos >= v.total_samples ? 0 : pos;
		}

		const bool was_lost = m_callback.lost != 0;
		m_callback.lost = 0;
		destroyEngine();
		if (!createEngine(was_lost)) {
			if (was_lost) logError("Failed to recreate the audio device, retrying.");
			m_retry_timer = RETRY_INTERVAL;
			return;
		}
		logInfo("Audio device recreated.");

		for (Voice& v : m_voices) {
			if (!v.used) continue;
			if (!createVoice(v)) continue;
			if (v.ended) continue;
			if (!submit(v, v.play_begin)) continue;
			if (v.playing) v.handle->Start(0, xa::COMMIT_NOW);
		}
	}

	bool createVoice(Voice& v) {
		WAVEFORMATEX format = {};
		format.wFormatTag = WAVE_FORMAT_PCM;
		format.nChannels = (WORD)v.channels;
		format.nSamplesPerSec = v.sample_rate;
		format.wBitsPerSample = 16;
		format.nBlockAlign = WORD(v.channels * 2);
		format.nAvgBytesPerSec = v.sample_rate * format.nBlockAlign;

		if (FAILED(m_xaudio->CreateSourceVoice(&v.handle, &format, 0, MAX_FREQUENCY_RATIO, nullptr, nullptr, nullptr))) {
			v.handle = nullptr;
			return false;
		}
		v.submitted = false;
		v.handle->SetVolume(v.gain, xa::COMMIT_NOW);
		v.handle->SetFrequencyRatio(v.frequency_ratio, xa::COMMIT_NOW);
		if (v.echo_enabled) v.echo_enabled = attachEcho(v);
		updateOutputMatrix(v);
		return true;
	}

	// stops the voice and replaces whatever is queued with the whole data, starting at `start`
	bool submit(Voice& v, u32 start) {
		v.handle->Stop(0, xa::COMMIT_NOW);
		v.handle->FlushSourceBuffers();

		xa::Buffer buffer = {};
		buffer.audio_bytes = v.total_samples * v.channels * 2;
		buffer.audio_data = v.data;
		buffer.play_begin = start;
		buffer.loop_count = v.looped ? xa::LOOP_INFINITE : 0;
		if (FAILED(v.handle->SubmitSourceBuffer(&buffer, nullptr))) {
			v.submitted = false;
			return false;
		}

		xa::VoiceState state;
		v.handle->GetState(&state, 0);
		v.samples_base = state.samples_played;
		v.play_begin = start;
		v.submitted = true;
		v.submitted_looped = v.looped;
		v.ended = false;
		return true;
	}

	u32 currentSample(Voice& v) {
		if (!v.handle || !v.submitted) return v.ended ? v.total_samples : v.play_begin;

		xa::VoiceState state;
		v.handle->GetState(&state, 0);
		if (state.buffers_queued == 0) return v.total_samples;

		const u64 pos = v.play_begin + (state.samples_played - v.samples_base);
		if (v.submitted_looped) return u32(pos % v.total_samples);
		return (u32)minimum(pos, (u64)v.total_samples);
	}

	u32 queuedBuffers(Voice& v) {
		xa::VoiceState state;
		v.handle->GetState(&state, xa::VOICE_NOSAMPLESPLAYED);
		return state.buffers_queued;
	}

	bool attachEcho(Voice& v) {
		if (!m_create_fx) return false;

		IUnknown* effect = nullptr;
		const xa::EchoInitData init_data = { MAX_ECHO_DELAY_MS };
		if (FAILED(m_create_fx(xa::CLSID_FX_ECHO, &effect, &init_data, sizeof(init_data)))) return false;

		xa::EffectDescriptor desc = { effect, TRUE, v.channels };
		const xa::EffectChain chain = { 1, &desc };
		const HRESULT hr = v.handle->SetEffectChain(&chain);
		effect->Release(); // the voice holds its own reference
		if (FAILED(hr)) return false;

		v.handle->SetEffectParameters(0, &v.echo, sizeof(v.echo), xa::COMMIT_NOW);
		return true;
	}

	void updateOutputMatrix(Voice& v) {
		if (!v.handle || !m_master) return;

		if (v.is_3d) {
			// distance attenuation like DirectSound 3D with rolloff 1, panning on the listener's right axis
			const Vec3 rel = Vec3(v.position - m_listener_pos);
			const float dist = length(rel);
			const float attenuation = dist <= MIN_DISTANCE ? 1 : MIN_DISTANCE / minimum(dist, MAX_DISTANCE);
			// DirectSound 3D gets right as up x front, keep that so left and right do not swap
			const Vec3 right = cross(m_listener_up, m_listener_front);
			const float right_len = length(right);
			float pan = 0;
			if (dist > 1e-4f && right_len > 1e-4f) pan = clamp(dot(rel, right) / (dist * right_len), -1.f, 1.f);
			// constant power, scaled so a centered source plays at full volume in both channels
			const float angle = (pan + 1) * 0.25f * 3.14159265f;
			const float levels[2] = {
				minimum(1.f, 1.41421356f * cosf(angle)) * attenuation,
				minimum(1.f, 1.41421356f * sinf(angle)) * attenuation,
			};
			v.handle->SetOutputMatrix(m_master, 1, OUTPUT_CHANNELS, levels, xa::COMMIT_NOW);
		}
		else if (v.channels == 1) {
			const float levels[2] = { 1, 1 };
			v.handle->SetOutputMatrix(m_master, 1, OUTPUT_CHANNELS, levels, xa::COMMIT_NOW);
		}
		// stereo goes 1:1 to the stereo mastering voice by default
	}

	BufferHandle createBuffer(const void* data, int size_bytes, int channels, int sample_rate, int flags) override {
		if (!m_xaudio || !data || size_bytes <= 0 || channels <= 0 || sample_rate <= 0) return INVALID_BUFFER_HANDLE;

		const u32 total_samples = u32(size_bytes) / u32(channels * 2);
		if (total_samples == 0) return INVALID_BUFFER_HANDLE;

		for (Voice& v : m_voices) {
			if (v.used) continue;

			v = Voice();
			v.used = true;
			v.data = (const u8*)data;
			v.total_samples = total_samples;
			v.channels = channels;
			v.sample_rate = sample_rate;
			v.is_3d = (flags & (int)BufferFlags::IS3D) && channels == 1;
			if (!createVoice(v)) {
				v = Voice();
				return INVALID_BUFFER_HANDLE;
			}
			return BufferHandle(&v - m_voices);
		}
		return INVALID_BUFFER_HANDLE;
	}

	void setEcho(BufferHandle handle, float wet_dry_mix, float feedback, float left_delay, float right_delay) override {
		Voice& v = m_voices[handle];
		// FXEcho has one delay for all channels
		v.echo = { clamp(wet_dry_mix, 0.f, 1.f), clamp(feedback, 0.f, 1.f), clamp(left_delay, 1.f, MAX_ECHO_DELAY_MS) };
		if (!v.handle) {
			v.echo_enabled = true;
			return;
		}

		if (v.echo_enabled) {
			v.handle->SetEffectParameters(0, &v.echo, sizeof(v.echo), xa::COMMIT_NOW);
			return;
		}

		if (v.playing) v.handle->Stop(0, xa::COMMIT_NOW);
		v.echo_enabled = attachEcho(v);
		if (v.playing) v.handle->Start(0, xa::COMMIT_NOW);
	}

	void setChorus(BufferHandle handle, float wet_dry_mix, float depth, float feedback, float frequency, float delay, i32 phase) override {
		// XAudio2 has no chorus effect
		if (!m_chorus_warned) {
			logWarning("Chorus is not supported by the XAudio2 audio device.");
			m_chorus_warned = true;
		}
	}

	void play(BufferHandle handle, bool looped) override {
		Voice& v = m_voices[handle];
		v.looped = looped;
		v.playing = true;
		if (!v.handle) return;

		if (!v.submitted || queuedBuffers(v) == 0) {
			if (!submit(v, v.submitted ? 0 : v.play_begin)) return;
		}
		else if (looped != v.submitted_looped) {
			if (looped) {
				if (!submit(v, currentSample(v))) return;
			}
			else {
				v.handle->ExitLoop(xa::COMMIT_NOW);
			}
		}
		v.handle->Start(0, xa::COMMIT_NOW);
	}

	bool isPlaying(BufferHandle handle) override {
		Voice& v = m_voices[handle];
		if (!v.handle) return v.playing;
		return v.playing && v.submitted && queuedBuffers(v) > 0;
	}

	bool isEnd(BufferHandle handle) override {
		Voice& v = m_voices[handle];
		if (v.ended) return true;
		if (!v.handle) return !v.looped;
		return v.submitted && queuedBuffers(v) == 0;
	}

	void stop(BufferHandle handle) override {
		Voice& v = m_voices[handle];
		if (v.handle) v.handle->DestroyVoice();
		v = Voice();
	}

	void pause(BufferHandle handle) override {
		Voice& v = m_voices[handle];
		v.playing = false;
		if (v.handle) v.handle->Stop(0, xa::COMMIT_NOW);
	}

	void setMasterVolume(float volume) override {
		m_master_volume = volume < 0.0001f ? 0 : minimum(volume, 1.f);
		if (m_master) m_master->SetVolume(m_master_volume, xa::COMMIT_NOW);
	}

	void setVolume(BufferHandle handle, float volume) override {
		Voice& v = m_voices[handle];
		v.gain = volumeToGain(volume);
		if (v.handle) v.handle->SetVolume(v.gain, xa::COMMIT_NOW);
	}

	void setFrequency(BufferHandle handle, u32 frequency_hz) override {
		Voice& v = m_voices[handle];
		const float hz = (float)clamp(frequency_hz, 100u, 200000u); // DirectSound's limits
		v.frequency_ratio = clamp(hz / v.sample_rate, xa::MIN_FREQ_RATIO, MAX_FREQUENCY_RATIO);
		if (v.handle) v.handle->SetFrequencyRatio(v.frequency_ratio, xa::COMMIT_NOW);
	}

	float getCurrentTime(BufferHandle handle) override {
		Voice& v = m_voices[handle];
		return currentSample(v) / (float)v.sample_rate;
	}

	void setCurrentTime(BufferHandle handle, float time_seconds) override {
		Voice& v = m_voices[handle];
		u32 sample = time_seconds > 0 ? u32(time_seconds * v.sample_rate) : 0;
		if (sample >= v.total_samples) sample = 0;

		if (!v.handle || !v.submitted) {
			v.play_begin = sample;
			v.ended = false;
			return;
		}
		if (!submit(v, sample)) return;
		if (v.playing) v.handle->Start(0, xa::COMMIT_NOW);
	}

	void setListenerPosition(const DVec3& pos) override { m_listener_pos = pos; }

	void setListenerOrientation(float front_x, float front_y, float front_z, float up_x, float up_y, float up_z) override {
		m_listener_front = Vec3(front_x, front_y, front_z);
		m_listener_up = Vec3(up_x, up_y, up_z);
	}

	void setSourcePosition(BufferHandle handle, const DVec3& pos) override {
		Voice& v = m_voices[handle];
		v.position = pos;
		if (v.is_3d) updateOutputMatrix(v);
	}

	void update(float time_delta) override {
		PROFILE_FUNCTION();
		if (m_callback.lost) {
			logWarning("Audio device lost, recreating it.");
			recreateEngine();
		}
		else if (!m_xaudio) {
			m_retry_timer -= time_delta;
			if (m_retry_timer <= 0) recreateEngine();
		}
		if (!m_xaudio) return;

		// the listener moves too, so recompute all of them
		for (Voice& v : m_voices) {
			if (v.is_3d && v.handle) updateOutputMatrix(v);
		}
	}

	HMODULE m_library = nullptr;
	xa::XAudio2CreateFn m_create = nullptr;
	xa::CreateFXFn m_create_fx = nullptr;
	xa::IXAudio2* m_xaudio = nullptr;
	xa::IXAudio2MasteringVoice* m_master = nullptr;
	EngineCallback m_callback;
	bool m_com_initialized = false;
	bool m_chorus_warned = false;
	float m_master_volume = 1;
	float m_retry_timer = 0;
	DVec3 m_listener_pos = DVec3(0);
	Vec3 m_listener_front = Vec3(0, 0, 1);
	Vec3 m_listener_up = Vec3(0, 1, 0);
	Voice m_voices[MAX_PLAYING_SOUNDS];
};

} // anonymous namespace


// returns null if XAudio2 is not available
AudioDevice* createXAudio2Device(IAllocator& allocator) {
	XAudio2Device* device = LUMIX_NEW(allocator, XAudio2Device)();
	if (!device->init()) {
		LUMIX_DELETE(allocator, device);
		return nullptr;
	}
	return device;
}


} // namespace Lumix
