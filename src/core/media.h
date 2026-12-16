#pragma once

#include <windows.h>
#include <objidl.h>
#include <wincodec.h>

#include <atomic>
#include <functional>
#include <string>

#include "formats.h"

namespace iris {

// Reports how far one file has got, from 0 to 1, and asks whether to stop.
struct MediaProgress {
    const std::atomic<bool>* cancel = nullptr;
    std::function<void(double)> report;

    bool Canceled() const { return cancel && cancel->load(); }
    void Report(double fraction) const {
        if (report) report(fraction);
    }
};

// Video and audio settings, chosen once so every conversion looks the same.
inline constexpr UINT32 kAudioBytesPerSecond = 192000 / 8;  // 192 kbps AAC and MP3.
inline constexpr UINT kGifMaxSide = 480;
inline constexpr UINT kGifFramesPerSecond = 10;
inline constexpr LONGLONG kGifMaxDuration = 60LL * 10000000;  // 100 ns units.

// Converts a video or audio file with Media Foundation into the stream:
//  - MP4: H.264 video and AAC audio, at the source size (up to 4K).
//  - M4A: AAC audio. MP3: MP3 audio. WAV: 16-bit PCM, at most two channels.
// Only the first video and audio streams are kept.
HRESULT ConvertMedia(const std::wstring& sourcePath, Format target, IStream* output,
                     const MediaProgress& progress);

// Turns a video of up to a minute into a looping animated GIF, at most 480
// pixels on its longest side and 10 frames per second. Longer videos fail with
// kErrorTooLongForGif instead of being cut silently.
HRESULT ConvertVideoToGif(IWICImagingFactory* factory, const std::wstring& sourcePath, IStream* output,
                          const MediaProgress& progress);

}  // namespace iris
