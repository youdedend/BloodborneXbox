#include "host/xbox_audio.h"
#include "log.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <xaudio2.h>

#include <cstring>
#include <new>
#include <system_error>
#include <thread>
#include <utility>

struct XboxAudioEngine {
    IXAudio2* engine = nullptr;
    IXAudio2MasteringVoice* master = nullptr;

    ~XboxAudioEngine() {
        if (master) master->DestroyVoice();
        if (engine) engine->Release();
    }
};

namespace {

std::mutex warmup_mutex;
std::shared_ptr<XboxAudioEngine> warmed_engine;
bool warmup_released = false;

template <class Work>
void with_mta(Work work) {
    const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(apartment)) {
        host_log("audio: Xbox XAudio2 COM initialization failed: 0x%08lx", static_cast<unsigned long>(apartment));
        return;
    }
    try {
        work();
    } catch (const std::bad_alloc&) {
        host_log("audio: Xbox XAudio2 setup ran out of memory");
    }
    CoUninitialize();
}

std::shared_ptr<XboxAudioEngine> open_engine() {
    static std::mutex mutex;
    static std::weak_ptr<XboxAudioEngine> previous;
    // Only thread-pool workers acquire this lock. Opening the endpoint can
    // take time while the Windows audio service starts or changes devices.
    std::lock_guard lock(mutex);
    if (auto reused = previous.lock()) return reused;

    auto audio = std::make_shared<XboxAudioEngine>();
    // The OS selects its audio CPU. MinGW's DEFAULT_PROCESSOR alias
    // selects every processor and differs from the Windows SDK definition.
    constexpr auto system_processor = static_cast<XAUDIO2_PROCESSOR>(0);
    auto hr = XAudio2Create(&audio->engine, 0, system_processor);
    if (SUCCEEDED(hr)) {
        // Ask for the real default endpoint without the virtual WASAPI
        // client. The Windows SDK defines this flag for XAudio2 2.9.
        constexpr UINT32 no_virtual_client = 0x10000;
        host_log("audio: opening the Xbox XAudio2 playback endpoint");
        hr = audio->engine->CreateMasteringVoice(&audio->master, XAUDIO2_DEFAULT_CHANNELS, 48000,
                                                 no_virtual_client, nullptr, nullptr, AudioCategory_GameMedia);
        if (hr == E_INVALIDARG) {
            hr = audio->engine->CreateMasteringVoice(&audio->master, XAUDIO2_DEFAULT_CHANNELS, 48000,
                                                     0, nullptr, nullptr, AudioCategory_GameMedia);
        }
    }
    if (FAILED(hr)) {
        host_log("audio: Xbox XAudio2 playback endpoint failed: 0x%08lx", static_cast<unsigned long>(hr));
        return {};
    }
    previous = audio;
    return audio;
}

}  // namespace

bool XboxAudioStream::enabled() {
    static const bool xbox = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"BBHOST_UWP_XBOX_OPTIONS", value, 2) == 1 && value[0] == L'1';
    }();
    return xbox;
}

void XboxAudioStream::warmup() {
    if (!enabled()) return;
    static const bool scheduled = [] {
        try {
            std::thread([] {
                with_mta([] {
                    auto engine = open_engine();
                    std::lock_guard lock(warmup_mutex);
                    if (!warmup_released) warmed_engine = std::move(engine);
                });
            }).detach();
            return true;
        } catch (const std::system_error& error) {
            host_log("audio: Xbox XAudio2 pre-initialization could not start: %s", error.what());
            return false;
        }
    }();
    (void)scheduled;
}

void XboxAudioStream::release_warmup() {
    std::shared_ptr<XboxAudioEngine> engine;
    {
        std::lock_guard lock(warmup_mutex);
        warmup_released = true;
        engine.swap(warmed_engine);
    }
}

XboxAudioStream::XboxAudioStream(unsigned freq, unsigned channels, bool is_float, unsigned frames)
    : rate_(freq), channels_(channels), is_float_(is_float),
      packet_bytes_(frames * channels * (is_float ? 4u : 2u)), packets_(packet_bytes_ * slots) {}

std::shared_ptr<XboxAudioStream> XboxAudioStream::request(unsigned freq, unsigned channels, bool is_float,
                                                         unsigned frames) {
    if (freq < XAUDIO2_MIN_SAMPLE_RATE || freq > XAUDIO2_MAX_SAMPLE_RATE ||
        (channels != 1 && channels != 2 && channels != 8) || !frames || frames > 8192) return {};
    try {
        auto stream = std::shared_ptr<XboxAudioStream>(new XboxAudioStream(freq, channels, is_float, frames));
        std::thread([pending = stream]() mutable {
            with_mta([&] {
                pending->open();
                pending.reset();
            });
        }).detach();
        return stream;
    } catch (const std::system_error& error) {
        host_log("audio: Xbox XAudio2 setup thread could not start: %s", error.what());
        return {};
    } catch (const std::bad_alloc&) {
        host_log("audio: Xbox XAudio2 output ran out of memory");
        return {};
    }
}

void XboxAudioStream::open() {
    {
        std::lock_guard lock(mutex_);
        if (closed_) return;
    }
    auto engine = open_engine();
    if (!engine) return;

    const WORD bits = is_float_ ? 32 : 16;
    const WORD channels = static_cast<WORD>(channels_);
    const WORD block = static_cast<WORD>(channels * bits / 8);
    WAVEFORMATEXTENSIBLE format{};
    format.Format = {WAVE_FORMAT_EXTENSIBLE, channels, rate_, rate_ * block, block, bits,
                     sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)};
    format.Samples.wValidBitsPerSample = bits;
    format.dwChannelMask = channels_ == 8 ? KSAUDIO_SPEAKER_7POINT1_SURROUND :
                           channels_ == 2 ? KSAUDIO_SPEAKER_STEREO : KSAUDIO_SPEAKER_MONO;
    // PCM and IEEE_FLOAT use the corresponding WAVE_FORMAT_* ID as Data1.
    format.SubFormat = {static_cast<DWORD>(is_float_ ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM), 0, 0x0010,
                        {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
    IXAudio2SourceVoice* voice = nullptr;
    auto hr = engine->engine->CreateSourceVoice(&voice, &format.Format, XAUDIO2_VOICE_NOPITCH, 1.0f);
    if (SUCCEEDED(hr)) {
        std::lock_guard lock(mutex_);
        if (!closed_) {
            hr = voice->SetVolume(volume_);
            if (SUCCEEDED(hr) && !paused_) hr = voice->Start();
            if (SUCCEEDED(hr)) {
                engine_ = std::move(engine);
                voice_ = voice;
                host_log("audio: Xbox XAudio2 playback ready (%u Hz, %u channels, %u-bit)", rate_, channels_, bits);
                return;
            }
        }
    }
    if (voice) voice->DestroyVoice();
    if (FAILED(hr)) host_log("audio: Xbox XAudio2 voice failed: 0x%08lx", static_cast<unsigned long>(hr));
}

int XboxAudioStream::queued_bytes() const {
    std::lock_guard lock(mutex_);
    if (!voice_) return -1;
    XAUDIO2_VOICE_STATE state{};
    voice_->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
    return static_cast<int>(state.BuffersQueued * packet_bytes_);
}

int XboxAudioStream::submit(const void* data, unsigned bytes) {
    std::lock_guard lock(mutex_);
    if (!voice_ || paused_ || !data || bytes != packet_bytes_) return -1;
    XAUDIO2_VOICE_STATE state{};
    voice_->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
    if (state.BuffersQueued >= slots) return static_cast<int>(slots * packet_bytes_);

    auto* packet = packets_.data() + next_ * packet_bytes_;
    std::memcpy(packet, data, bytes);
    XAUDIO2_BUFFER buffer{};
    buffer.AudioBytes = bytes;
    buffer.pAudioData = packet;
    const auto hr = voice_->SubmitSourceBuffer(&buffer);
    if (FAILED(hr)) {
        host_log("audio: Xbox XAudio2 submit failed: 0x%08lx", static_cast<unsigned long>(hr));
        voice_->DestroyVoice();
        voice_ = nullptr;
        return -1;
    }
    next_ = (next_ + 1) % slots;
    return static_cast<int>((state.BuffersQueued + 1) * packet_bytes_);
}

void XboxAudioStream::gain(float value) {
    std::lock_guard lock(mutex_);
    volume_ = value;
    if (voice_) voice_->SetVolume(value);
}

void XboxAudioStream::pause() {
    std::lock_guard lock(mutex_);
    paused_ = true;
    if (voice_) voice_->Stop();
}

void XboxAudioStream::close() {
    std::lock_guard lock(mutex_);
    closed_ = true;
    if (voice_) std::exchange(voice_, nullptr)->DestroyVoice();
    engine_.reset();
}

XboxAudioStream::~XboxAudioStream() { close(); }
