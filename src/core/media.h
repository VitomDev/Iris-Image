#pragma once

#include <windows.h>
#include <objidl.h>
#include <wincodec.h>

#include <atomic>
#include <functional>
#include <string>
#include <vector>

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

struct FrameRate {
    UINT32 numerator = 30;
    UINT32 denominator = 1;
};

// Picks the frame rate of the converted video, which must match the frames: the
// reader drops or repeats frames to reach it. The rate Media Foundation reports
// can be half the real one (most MKV and WebM files: it halves DefaultDuration
// when the file does not say the video is progressive) or always 30 (WMV files
// that do not store it), so it is checked against samples: the times, in 100 ns
// units, of consecutive frames in one or more places of the video. When whole is
// set there is one sample with every frame, and the rate chosen loses none of
// them if a reasonable one can (repeating frames is harmless).
FrameRate ChooseFrameRate(FrameRate reported, std::vector<std::vector<LONGLONG>> samples, bool whole);

// Converts a video or audio file with Media Foundation into the stream:
//  - MP4: H.264 video and AAC audio, at the source size (up to 4K).
//  - M4A: AAC audio. MP3: MP3 audio. WAV: 16-bit PCM, at most two channels.
// Only the first video and audio streams are kept. warning, when given, is set to
// what is missing from a file that was converted: kErrorUnreadableAudio for an MP4
// without the sound of its source.
HRESULT ConvertMedia(const std::wstring& sourcePath, Format target, IStream* output,
                     const MediaProgress& progress, HRESULT* warning = nullptr);

// Turns a video of up to a minute into a looping animated GIF, at most 480
// pixels on its longest side and 10 frames per second. Longer videos fail with
// kErrorTooLongForGif instead of being cut silently.
HRESULT ConvertVideoToGif(IWICImagingFactory* factory, const std::wstring& sourcePath, IStream* output,
                          const MediaProgress& progress);

}  // namespace iris
