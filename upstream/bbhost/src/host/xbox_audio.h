#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

struct IXAudio2SourceVoice;

struct XboxAudioEngine;

// Opens the system device off the guest thread. Once a voice is ready,
// each submit copies into a bounded FIFO owned by the voice until playback.
class XboxAudioStream {
public:
    static bool enabled();
    static void warmup();
    static void release_warmup();
    static std::shared_ptr<XboxAudioStream> request(unsigned freq, unsigned channels, bool is_float, unsigned frames);
    ~XboxAudioStream();

    // Returns queued bytes, or -1 while the device is unavailable.
    int queued_bytes() const;
    int submit(const void* data, unsigned bytes);
    void gain(float value);
    void pause();
    void close();

private:
    static constexpr unsigned slots = 12;

    XboxAudioStream(unsigned freq, unsigned channels, bool is_float, unsigned frames);
    void open();

    const unsigned rate_;
    const unsigned channels_;
    const bool is_float_;
    const unsigned packet_bytes_;
    std::vector<std::uint8_t> packets_;
    mutable std::mutex mutex_;
    std::shared_ptr<XboxAudioEngine> engine_;
    IXAudio2SourceVoice* voice_ = nullptr;
    unsigned next_ = 0;
    float volume_ = 1.0f;
    bool paused_ = false;
    bool closed_ = false;
};
