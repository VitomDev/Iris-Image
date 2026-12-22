// Video and audio conversion with Media Foundation, which is part of Windows:
// the Source Reader decodes (and scales video when needed), the Sink Writer
// encodes H.264, AAC and MP3 into MP4, M4A and MP3 files. WAV files are
// written here from 16-bit PCM, and GIFs from video frames through WIC.

#include "media.h"

#include <strmif.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include "container.h"
#include "errors.h"
#include "output_file.h"

using Microsoft::WRL::ComPtr;

namespace iris {
namespace {

constexpr DWORD kNoStream = std::numeric_limits<DWORD>::max();
constexpr LONGLONG kSecond = 10000000;  // Media Foundation counts in 100 ns units.
// H.264 level 5.1 frame size limit: anything larger is scaled down to fit.
constexpr double kMaxVideoPixels = 4096.0 * 2304.0;
constexpr double kMaxVideoSide = 4096.0;
// A little slack so a clip that is "one minute" by its label still qualifies.
constexpr LONGLONG kGifDurationSlack = kSecond / 2;

class MediaFoundation {
public:
    MediaFoundation() : hr_(MFStartup(MF_VERSION, MFSTARTUP_LITE)) {}
    ~MediaFoundation() {
        if (SUCCEEDED(hr_)) MFShutdown();
    }
    MediaFoundation(const MediaFoundation&) = delete;
    MediaFoundation& operator=(const MediaFoundation&) = delete;
    HRESULT hr() const { return hr_; }

private:
    HRESULT hr_;
};

// Reads decoded samples one at a time without ever waiting for good: some files
// leave a decoder waiting for data that never comes, and then not even canceling
// would work.
class SampleReader final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                          IMFSourceReaderCallback> {
public:
    ~SampleReader() override {
        if (arrived_) CloseHandle(arrived_);
    }

    HRESULT Read(IMFSourceReader* reader, DWORD from, const MediaProgress& progress, DWORD& stream, DWORD& flags,
                 LONGLONG& time, ComPtr<IMFSample>& sample) {
        constexpr DWORD kPoll = 100;
        constexpr ULONGLONG kLongestWait = 60000;
        if (!arrived_) return E_OUTOFMEMORY;
        const HRESULT hr = reader->ReadSample(from, 0, nullptr, nullptr, nullptr, nullptr);
        if (FAILED(hr)) return hr;
        waiting_ = true;
        const ULONGLONG start = GetTickCount64();
        while (WaitForSingleObject(arrived_, kPoll) != WAIT_OBJECT_0) {
            if (progress.Canceled()) return kErrorCanceled;
            if (GetTickCount64() - start > kLongestWait) return kErrorStalled;
        }
        waiting_ = false;
        stream = stream_;
        flags = flags_;
        time = time_;
        sample = std::move(sample_);
        return hr_;
    }

    // A read was given up while it was under way.
    bool waiting() const { return waiting_; }

    IFACEMETHODIMP OnReadSample(HRESULT hr, DWORD stream, DWORD flags, LONGLONG time, IMFSample* sample) override {
        hr_ = hr;
        stream_ = stream;
        flags_ = flags;
        time_ = time;
        sample_ = sample;
        SetEvent(arrived_);
        return S_OK;
    }
    IFACEMETHODIMP OnFlush(DWORD) override { return S_OK; }
    IFACEMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }

private:
    // Only one read is under way at a time, and the event hands its result over.
    HANDLE arrived_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool waiting_ = false;
    HRESULT hr_ = S_OK;
    DWORD stream_ = 0;
    DWORD flags_ = 0;
    LONGLONG time_ = 0;
    ComPtr<IMFSample> sample_;
};

// What is changed in a file, only as the reader sees it, for Media Foundation to
// read it well.
struct FileView {
    std::vector<ULONGLONG> editLists;  // MOV and MP4: where the type of each "edts" box is, to hide them.
    TransportStream transport;         // MTS, M2TS and TS: with an AAC track to show, maybe.

    bool changed() const { return !editLists.empty() || transport.hiddenAacPid >= 0; }
};

struct Source {
    Source() = default;
    // Releasing a reader waits for its decoders. One that is stuck would never
    // finish, so it is left behind: this process ends soon after.
    ~Source() {
        if (samples && samples->waiting()) reader.Detach();
    }
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;

    ComPtr<IMFSourceReader> reader;
    ComPtr<SampleReader> samples;  // What "reader" gives its samples to.
    LONGLONG duration = 0;  // 0 when unknown.
    FileView view;

    DWORD videoStream = kNoStream;
    // Frame size as shown, after the rotation stored in the file (phones record
    // sideways and upside down and only note how to turn the picture). The
    // reader's video processor turns every frame upright, so the converted
    // file needs no rotation of its own and plays right everywhere.
    UINT32 width = 0;
    UINT32 height = 0;
    UINT32 rateNumerator = 30;
    UINT32 rateDenominator = 1;
    UINT32 aspectNumerator = 1;  // Pixel aspect ratio.
    UINT32 aspectDenominator = 1;
    std::vector<Edit> videoEdits;  // The parts that are shown; empty: all of it.
    std::vector<LONGLONG> frameTimes;  // Of every frame, when the file has a list of them.

    DWORD audioStream = kNoStream;
    UINT32 sampleRate = 0;
    UINT32 channels = 0;
    std::vector<Edit> audioEdits;
    bool unreadableAudio = false;  // There is audio, but Windows cannot read it.
    bool audioRead = false;        // Some sound, even if silent, has come out of the decoder.
};

// Remembers the first failure of the output file. Media Foundation writes in the
// background and can lose an error there (a disk that fills up and is freed a
// moment later), which would leave a hole in a file reported as complete. The
// file stream is buffered, so any call that may flush it can be the one failing.
class CheckedStream
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          Microsoft::WRL::ChainInterfaces<IStream, ISequentialStream>> {
public:
    explicit CheckedStream(IStream* stream) : stream_(stream) {}
    HRESULT failure() const { return failure_.load(); }

    IFACEMETHODIMP Read(void* data, ULONG size, ULONG* read) override {
        return Check(stream_->Read(data, size, read));
    }
    IFACEMETHODIMP Write(const void* data, ULONG size, ULONG* written) override {
        ULONG count = 0;
        const HRESULT hr = stream_->Write(data, size, &count);
        if (written) *written = count;
        return Check(SUCCEEDED(hr) && count != size ? STG_E_MEDIUMFULL : hr);
    }
    IFACEMETHODIMP Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* position) override {
        return Check(stream_->Seek(move, origin, position));
    }
    IFACEMETHODIMP SetSize(ULARGE_INTEGER size) override { return Check(stream_->SetSize(size)); }
    IFACEMETHODIMP CopyTo(IStream* target, ULARGE_INTEGER size, ULARGE_INTEGER* read,
                          ULARGE_INTEGER* written) override {
        return Check(stream_->CopyTo(target, size, read, written));
    }
    IFACEMETHODIMP Commit(DWORD flags) override { return Check(stream_->Commit(flags)); }
    IFACEMETHODIMP Revert() override { return stream_->Revert(); }
    IFACEMETHODIMP LockRegion(ULARGE_INTEGER offset, ULARGE_INTEGER size, DWORD type) override {
        return stream_->LockRegion(offset, size, type);
    }
    IFACEMETHODIMP UnlockRegion(ULARGE_INTEGER offset, ULARGE_INTEGER size, DWORD type) override {
        return stream_->UnlockRegion(offset, size, type);
    }
    IFACEMETHODIMP Stat(STATSTG* stat, DWORD flags) override { return Check(stream_->Stat(stat, flags)); }
    // A clone would write past the checks.
    IFACEMETHODIMP Clone(IStream** clone) override {
        *clone = nullptr;
        return E_NOTIMPL;
    }

protected:
    HRESULT Check(HRESULT hr) {
        HRESULT none = S_OK;
        if (FAILED(hr)) failure_.compare_exchange_strong(none, hr);
        return hr;
    }
    ComPtr<IStream> stream_;

private:
    std::atomic<HRESULT> failure_{S_OK};
};

// A video file with the changes of its view. Media Foundation follows only some
// edit lists of MOV and MP4 files, and gets most of those wrong; without them it
// always gives the tracks as they are stored, and the edits are applied here.
class ViewStream final : public CheckedStream {
public:
    ViewStream(IStream* file, const FileView& view) : CheckedStream(file), view_(view) {}

    IFACEMETHODIMP Read(void* data, ULONG size, ULONG* read) override {
        ULARGE_INTEGER position{};
        ULONG count = 0;
        HRESULT hr = stream_->Seek(LARGE_INTEGER{}, STREAM_SEEK_CUR, &position);
        if (SUCCEEDED(hr)) hr = stream_->Read(data, size, &count);
        if (read) *read = count;
        static constexpr char kUnused[] = {'f', 'r', 'e', 'e'};
        for (const ULONGLONG at : view_.editLists) {
            for (ULONGLONG i = 0; i < sizeof(kUnused); ++i) {
                const ULONGLONG byte = at + i - position.QuadPart;  // Huge when before the position.
                if (byte < count) static_cast<char*>(data)[byte] = kUnused[i];
            }
        }
        if (SUCCEEDED(hr) && count > 0 && view_.transport.hiddenAacPid >= 0) {
            hr = ShowAac(static_cast<BYTE*>(data), position.QuadPart, count);
        }
        return hr;
    }

private:
    // Changes the packets that are, at least in part, among the bytes just read.
    HRESULT ShowAac(BYTE* data, ULONGLONG position, ULONG count) {
        const TransportStream& transport = view_.transport;
        const ULONGLONG end = position + count;
        ULONGLONG at = transport.packetStart;
        if (position > at) at += (position - at) / transport.packetStep * transport.packetStep;
        bool moved = false;
        for (; at < end; at += transport.packetStep) {
            BYTE packet[kTransportPacketSize];
            const ULONGLONG from = std::max(at, position);
            const ULONGLONG to = std::min(at + sizeof(packet), end);
            if (from >= to) continue;
            if (to - from == sizeof(packet)) {
                std::memcpy(packet, data + (at - position), sizeof(packet));
            } else {
                LARGE_INTEGER start{};
                start.QuadPart = static_cast<LONGLONG>(at);
                ULONG read = 0;
                moved = true;
                HRESULT hr = stream_->Seek(start, STREAM_SEEK_SET, nullptr);
                if (SUCCEEDED(hr)) hr = stream_->Read(packet, sizeof(packet), &read);
                if (FAILED(hr)) return hr;
                if (read < sizeof(packet)) continue;  // The file is cut there.
            }
            ShowHiddenAac(transport, packet);
            std::memcpy(data + (from - position), packet + (from - at), static_cast<size_t>(to - from));
        }
        LARGE_INTEGER next{};
        next.QuadPart = static_cast<LONGLONG>(end);
        return moved ? stream_->Seek(next, STREAM_SEEK_SET, nullptr) : S_OK;
    }

    const FileView view_;
};

// Media Foundation does not take the \\?\ prefix in a URL, so files with a long
// path are opened here and handed over as a stream, with their name because the
// extension helps to recognize the format.
HRESULT CreateReader(const std::wstring& path, const FileView& view, IMFAttributes* attributes,
                     ComPtr<IMFSourceReader>& reader) {
    const std::wstring apiPath = ToApiPath(path);
    if (apiPath == path && !view.changed()) {
        return MFCreateSourceReaderFromURL(path.c_str(), attributes, &reader);
    }
    ComPtr<IMFByteStream> stream;
    ComPtr<IMFAttributes> origin;
    HRESULT hr = S_OK;
    if (!view.changed()) {
        hr = MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE, apiPath.c_str(),
                          &stream);
    } else {
        ComPtr<IStream> file;
        hr = SHCreateStreamOnFileEx(apiPath.c_str(), STGM_READ | STGM_SHARE_DENY_WRITE, FILE_ATTRIBUTE_NORMAL, FALSE,
                                    nullptr, &file);
        if (FAILED(hr)) return hr;
        const ComPtr<ViewStream> changed = Microsoft::WRL::Make<ViewStream>(file.Get(), view);
        hr = changed ? MFCreateMFByteStreamOnStream(changed.Get(), &stream) : E_OUTOFMEMORY;
    }
    if (SUCCEEDED(hr)) hr = stream.As(&origin);
    if (SUCCEEDED(hr)) {
        hr = origin->SetString(MF_BYTESTREAM_ORIGIN_NAME, path.substr(path.find_last_of(L"\\/") + 1).c_str());
    }
    if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromByteStream(stream.Get(), attributes, &reader);
    return hr;
}

// Reads the times of the next compressed frames, without decoding them, until
// there are enough or the time is up. True when it got to the end of the video.
bool ReadFrameTimes(IMFSourceReader* reader, DWORD stream, size_t frames, ULONGLONG deadline,
                    const MediaProgress& progress, std::vector<LONGLONG>& times) {
    while (times.size() < frames && GetTickCount64() < deadline && !progress.Canceled()) {
        DWORD flags = 0;
        LONGLONG time = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(stream, 0, nullptr, &flags, &time, &sample))) return false;
        if (sample) times.push_back(time);
        if (flags & MF_SOURCE_READERF_ERROR) return false;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return true;
    }
    return false;
}

// Chooses the frame rate of the video from the times of its frames.
HRESULT MatchFrameRate(const std::wstring& path, Source& source, const MediaProgress& progress) {
    // Reading a whole video takes a small part of what converting it does. The
    // limit is for slow disks and networks, where a look at three places must do.
    constexpr ULONGLONG kScanTime = 30000;
    constexpr size_t kFrames = 240;
    std::vector<std::vector<LONGLONG>> samples;
    bool whole = false;
    if (!source.frameTimes.empty()) {
        std::vector<LONGLONG> shown;
        for (const LONGLONG time : source.frameTimes) {
            const auto holds = [time](const Edit& edit) { return time >= edit.from && time < edit.to; };
            if (source.videoEdits.empty() || std::ranges::any_of(source.videoEdits, holds)) shown.push_back(time);
        }
        samples.push_back(std::move(shown));
        whole = true;
    } else {
        ComPtr<IMFSourceReader> reader;
        if (SUCCEEDED(CreateReader(path, source.view, nullptr, reader)) &&
            SUCCEEDED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE)) &&
            SUCCEEDED(reader->SetStreamSelection(source.videoStream, TRUE))) {
            samples.emplace_back();
            whole = ReadFrameTimes(reader.Get(), source.videoStream, std::numeric_limits<size_t>::max(),
                                   GetTickCount64() + kScanTime, progress, samples[0]);
        }
        for (int third = 1; third <= 2 && !whole && !samples.empty() && source.duration > 20 * kSecond; ++third) {
            PROPVARIANT position;
            PropVariantInit(&position);
            position.vt = VT_I8;
            position.hVal.QuadPart = source.duration * third / 3;
            if (FAILED(reader->SetCurrentPosition(GUID_NULL, position))) break;
            samples.emplace_back();
            ReadFrameTimes(reader.Get(), source.videoStream, kFrames, GetTickCount64() + kScanTime, progress,
                           samples.back());
        }
        if (progress.Canceled()) return kErrorCanceled;
    }
    const FrameRate rate = ChooseFrameRate({source.rateNumerator, source.rateDenominator}, std::move(samples), whole);
    source.rateNumerator = rate.numerator;
    source.rateDenominator = rate.denominator;
    return S_OK;
}

constexpr double kCommonRates[] = {10, 12, 12.5, 15, 20, 24000 / 1001.0, 24, 25, 30000 / 1001.0, 30, 48, 50,
                                   60000 / 1001.0, 60, 72, 75, 90, 100, 120000 / 1001.0, 120, 144, 165, 240};

// Exact for the NTSC rates (24000/1001...) and to the thousandth for the rest.
FrameRate ToFrameRate(double rate) {
    const double ntsc = rate * 1001 / 1000;
    const bool isNtsc = std::abs(ntsc - std::round(ntsc)) < 1e-6;
    return {static_cast<UINT32>(std::lround(std::clamp(isNtsc ? ntsc : rate, 1.0, 1000.0) * 1000)),
            isNtsc ? 1001u : 1000u};
}

double ToDouble(FrameRate rate) { return static_cast<double>(rate.numerator) / rate.denominator; }

// Frames of a video (their times, sorted) that are lost at a constant rate. The
// reader fills each instant of the new video with the frame closest to it, more
// or less: phase, 0.5 for the closest, allows for that.
size_t LostFrames(const std::vector<LONGLONG>& times, double rate, double phase = 0.5) {
    size_t lost = 0;
    double last = -1.0;
    for (const LONGLONG time : times) {
        const double instant = std::floor(static_cast<double>(time - times.front()) * rate / kSecond + phase);
        if (instant == last) ++lost;
        last = instant;
    }
    return lost;
}

// The same when some frames fall between two instants, where it is not known
// which one the reader takes them to.
size_t WorstLostFrames(const std::vector<LONGLONG>& times, double rate) {
    return std::max({LostFrames(times, rate), LostFrames(times, rate, 0.44), LostFrames(times, rate, 0.56)});
}

// The rate the frames themselves show, or the reported one if it is right.
FrameRate MeasureFrameRate(FrameRate reported, std::vector<std::vector<LONGLONG>> samples, bool whole) {
    constexpr LONGLONG kRounding = kSecond / 1000;  // MKV, WebM and WMV store whole milliseconds.

    std::vector<LONGLONG> gaps;
    double fastest = 0.0;  // Highest rate that several frames in a row have kept.
    for (std::vector<LONGLONG>& times : samples) {
        if (times.size() < 2) continue;
        std::sort(times.begin(), times.end());  // Compressed frames are not stored in the order they are shown.
        for (size_t i = 1; i < times.size(); ++i) {
            if (times[i] > times[i - 1]) gaps.push_back(times[i] - times[i - 1]);
        }
        const size_t run = std::min<size_t>(8, times.size() - 1);
        for (size_t i = run; i < times.size(); ++i) {
            const LONGLONG span = times[i] - times[i - run];
            if (span > 0) fastest = std::max(fastest, static_cast<double>(run) * kSecond / span);
        }
    }
    if (gaps.empty() || (gaps.size() < 2 && !whole)) return reported;

    // With a variable rate the closer frames set the pace, so that none is lost;
    // the longer gaps are filled by repeating a frame. Averaging the gaps around
    // that pace removes the rounding of the times.
    std::sort(gaps.begin(), gaps.end());
    const LONGLONG shortGap = gaps[gaps.size() / 5];
    const LONGLONG margin = std::max(shortGap / 4, kRounding * 3 / 2);
    LONGLONG similarSpan = 0;
    size_t similar = 0;
    for (const LONGLONG gap : gaps) {
        if (gap < shortGap - margin || gap > shortGap + margin) continue;
        similarSpan += gap;
        ++similar;
    }
    const bool steady = similar * 10 >= gaps.size() * 9;
    double rate = static_cast<double>(similar) * kSecond / similarSpan;
    // Pairs of frames with almost the same time are not a frame rate.
    if (!steady) rate = std::min(rate, 1.5 * fastest);

    const double reportedRate = ToDouble(reported);
    const double tolerance = steady ? 0.0005 + static_cast<double>(kRounding) / similarSpan : 0.05;
    double bestDistance = rate * tolerance;
    double best = rate;
    for (const double common : kCommonRates) {
        if (std::abs(rate - common) <= bestDistance) {
            best = common;
            bestDistance = std::abs(rate - common);
        }
    }
    FrameRate measured = ToFrameRate(best);
    if (steady && std::abs(rate - 2 * reportedRate) <= 2 * reportedRate * tolerance) {
        if (reported.denominator % 2 == 0) {
            measured = {reported.numerator, reported.denominator / 2};
        } else if (reported.numerator <= std::numeric_limits<UINT32>::max() / 2) {
            measured = {reported.numerator * 2, reported.denominator};
        }
    }

    // A reported rate about right is exact, and a higher one loses nothing: only
    // 30, which also stands for "unknown", and absurd rates are lowered, and 30
    // only when no other part of the video can be faster.
    const bool filler = reported.numerator == 30 && reported.denominator == 1;
    const bool doubtful = (filler && steady && whole) || reportedRate > 240.0;
    if (ToDouble(measured) <= reportedRate * 1.03 && !(doubtful && ToDouble(measured) < reportedRate * 0.97)) {
        measured = reported;
    }
    if (!whole) return measured;

    // With every time at hand, make sure that no frame is lost: neither where a
    // steady video speeds up for a while nor where the gaps keep changing.
    std::vector<LONGLONG>& times = samples.front();
    times.erase(std::unique(times.begin(), times.end()), times.end());
    size_t fewest = WorstLostFrames(times, ToDouble(measured));
    if (steady) {
        // A frame that comes late now and then takes the place of the next one. That
        // is not worth an uneven pace and more frames, unless the video does speed
        // up for a while.
        if (LostFrames(times, ToDouble(measured)) == 0) return measured;
        // The average that some files report falls behind the pace, frame by frame.
        if (const size_t lost = WorstLostFrames(times, best); lost < fewest) {
            fewest = lost;
            measured = ToFrameRate(best);
        }
        const bool speedsUp = fastest > 1.5 * ToDouble(measured);
        if (!speedsUp && fewest <= std::max<size_t>(1, times.size() / 200)) return measured;
    } else if (fewest == 0 && best != rate) {
        return measured;
    }
    // Two frames a few milliseconds apart by accident do not call for 120 frames
    // per second, only a stretch of them does.
    const double limit = std::max({60.0, 1.03 * fastest, ToDouble(measured)});
    if (LostFrames(times, reportedRate) == 0) return reported;
    // The pace the video has when it is not slowed down, if that is enough.
    for (const double common : kCommonRates) {
        if (common * 2 != std::round(common * 2)) continue;  // 30 is as good as 29.97 for this, and safer.
        if (std::abs(fastest - common) <= 0.01 * common && WorstLostFrames(times, common) == 0) {
            return ToFrameRate(common);
        }
    }
    // A multiple of the pace keeps the motion even: 60 for 30, 50 for 25.
    if (steady || best != rate) {
        const FrameRate pace = measured;
        for (UINT32 multiple = 2; ToDouble(pace) * multiple <= 1.01 * limit &&
                                  pace.numerator <= std::numeric_limits<UINT32>::max() / multiple;
             ++multiple) {
            const FrameRate faster = {pace.numerator * multiple, pace.denominator};
            const size_t lost = WorstLostFrames(times, ToDouble(faster));
            if (lost == 0) return faster;
            if (lost < fewest) {
                fewest = lost;
                measured = faster;
            }
        }
    }
    if (const size_t lost = WorstLostFrames(times, reportedRate); lost < fewest) {
        fewest = lost;
        measured = reported;
    }
    for (const double common : kCommonRates) {
        if (common > limit) break;
        if (common * 2 != std::round(common * 2)) continue;
        const size_t lost = WorstLostFrames(times, common);
        if (lost == 0) return ToFrameRate(common);
        if (lost < fewest) {
            fewest = lost;
            measured = ToFrameRate(common);
        }
    }
    return measured;
}

// Whether the edits of the tracks that are used can be followed, and which track
// is the first stream of its kind: the reader lists them from last to first.
HRESULT UseTrack(MovIndex& index, bool video, size_t streams, std::vector<Edit>& edits,
                 std::vector<LONGLONG>* frameTimes) {
    std::vector<MovTrack*> tracks;
    for (MovTrack& track : index.tracks) {
        if (track.video == video) tracks.push_back(&track);
    }
    if (tracks.empty() || streams == 0) return S_OK;
    MovTrack& used = *tracks.back();
    if (tracks.size() != streams) {
        // Some track is missing from the reader. That matters if they differ.
        for (const MovTrack* track : tracks) {
            if (track->edits != used.edits || track->complexEdits) return kErrorEditedVideo;
        }
    } else if (frameTimes) {
        *frameTimes = std::move(used.frameTimes);
    }
    if (used.complexEdits) return kErrorEditedVideo;
    edits = std::move(used.edits);
    return S_OK;
}

// Moves a video frame to the time it is shown at. False when it is cut out.
// frameTime is how long it lasts: less than half a frame is not worth showing.
bool MapFrame(const std::vector<Edit>& edits, LONGLONG frameTime, LONGLONG& time) {
    if (edits.empty()) return true;
    for (const Edit& edit : edits) {
        if (time < edit.from - frameTime / 2 || time >= edit.to - frameTime / 2) continue;
        time = std::max(time, edit.from) + edit.shift;
        return true;
    }
    return false;
}

LONGLONG EditedDuration(const std::vector<Edit>& edits, LONGLONG duration) {
    if (edits.empty() || duration == 0) return duration;
    return std::max<LONGLONG>(0, std::min(edits.back().to, duration) + edits.back().shift);
}

HRESULT OpenSource(const std::wstring& path, bool useVideo, bool useAudio, Source& source) {
    MovIndex index;
    const bool isMov = ReadMovIndex(path, index);
    source.view.editLists = std::move(index.editListOffsets);
    if (!isMov && useAudio) ReadTransportStream(path, source.view.transport);
    ComPtr<IMFAttributes> attributes;
    source.samples = Microsoft::WRL::Make<SampleReader>();
    if (!source.samples) return E_OUTOFMEMORY;
    HRESULT hr = MFCreateAttributes(&attributes, 2);
    if (SUCCEEDED(hr)) hr = attributes->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, source.samples.Get());
    // Lets the reader convert, deinterlace and scale video to the type asked for.
    if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    if (SUCCEEDED(hr)) hr = CreateReader(path, source.view, attributes.Get(), source.reader);
    if (FAILED(hr)) return hr;

    PROPVARIANT duration;
    PropVariantInit(&duration);
    if (SUCCEEDED(source.reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
                                                          MF_PD_DURATION, &duration)) &&
        duration.vt == VT_UI8) {
        source.duration = static_cast<LONGLONG>(duration.uhVal.QuadPart);
    }
    PropVariantClear(&duration);

    size_t videoStreams = 0;
    size_t audioStreams = 0;
    for (DWORD stream = 0;; ++stream) {
        ComPtr<IMFMediaType> type;
        hr = source.reader->GetNativeMediaType(stream, 0, &type);
        if (hr == MF_E_INVALIDSTREAMNUMBER) break;
        if (FAILED(hr)) continue;  // A stream Windows cannot describe is simply not used.
        GUID major{};
        if (FAILED(type->GetGUID(MF_MT_MAJOR_TYPE, &major))) continue;
        if (major == MFMediaType_Video) ++videoStreams;
        if (major == MFMediaType_Audio) ++audioStreams;

        if (major == MFMediaType_Video && source.videoStream == kNoStream) {
            UINT32 width = 0;
            UINT32 height = 0;
            if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height)) || width < 2 ||
                height < 2) {
                continue;
            }
            source.videoStream = stream;
            const UINT32 rotation = MFGetAttributeUINT32(type.Get(), MF_MT_VIDEO_ROTATION, 0) % 360;
            const bool sideways = rotation == 90 || rotation == 270;
            source.width = sideways ? height : width;
            source.height = sideways ? width : height;
            UINT32 numerator = 0;
            UINT32 denominator = 0;
            if (SUCCEEDED(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &numerator, &denominator)) &&
                numerator > 0 && denominator > 0 && numerator / denominator <= 1000) {
                source.rateNumerator = numerator;
                source.rateDenominator = denominator;
            }
            if (SUCCEEDED(MFGetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, &numerator, &denominator)) &&
                numerator > 0 && denominator > 0) {
                source.aspectNumerator = sideways ? denominator : numerator;
                source.aspectDenominator = sideways ? numerator : denominator;
            }
        } else if (major == MFMediaType_Audio && source.audioStream == kNoStream) {
            source.audioStream = stream;
            source.sampleRate = MFGetAttributeUINT32(type.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            source.channels = MFGetAttributeUINT32(type.Get(), MF_MT_AUDIO_NUM_CHANNELS, 2);
            if (source.sampleRate < 8000 || source.sampleRate > 192000) source.sampleRate = 48000;
            if (source.channels == 0) source.channels = 2;
        }
    }
    if (source.audioStream == kNoStream && useAudio) {
        source.unreadableAudio =
            isMov ? std::ranges::any_of(index.tracks, [](const MovTrack& track) { return !track.video; })
                  : source.view.transport.audio;
    }
    if (useVideo) {
        hr = UseTrack(index, true, videoStreams, source.videoEdits, &source.frameTimes);
        if (FAILED(hr)) return hr;
    }
    if (useAudio) {
        hr = UseTrack(index, false, audioStreams, source.audioEdits, nullptr);
        if (FAILED(hr)) return hr;
    }
    source.duration = std::max(useVideo ? EditedDuration(source.videoEdits, source.duration) : 0,
                               useAudio ? EditedDuration(source.audioEdits, source.duration) : 0);
    return source.reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
}

UINT32 EvenAtLeastTwo(double value) {
    const UINT32 rounded = static_cast<UINT32>(value) & ~1u;
    return std::max(2u, rounded);
}

// Scales a frame size down (never up) so it fits the given limits.
void FitSize(UINT32& width, UINT32& height, double maxPixels, double maxSide) {
    double scale = 1.0;
    const double pixels = static_cast<double>(width) * height;
    if (pixels > maxPixels) scale = std::sqrt(maxPixels / pixels);
    scale = std::min(scale, maxSide / std::max(width, height));
    width = EvenAtLeastTwo(width * scale);
    height = EvenAtLeastTwo(height * scale);
}

HRESULT SetReaderVideoType(const Source& source, const GUID& subtype, UINT32 width, UINT32 height,
                           UINT32 aspectNumerator, UINT32 aspectDenominator) {
    ComPtr<IMFMediaType> type;
    HRESULT hr = MFCreateMediaType(&type);
    if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_SUBTYPE, subtype);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, width, height);
    if (SUCCEEDED(hr)) {
        hr = MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, source.rateNumerator, source.rateDenominator);
    }
    if (SUCCEEDED(hr)) {
        hr = MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, aspectNumerator, aspectDenominator);
    }
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_VIDEO_ROTATION, MFVideoRotationFormat_0);  // Upright.
    if (SUCCEEDED(hr)) hr = source.reader->SetStreamSelection(source.videoStream, TRUE);
    if (SUCCEEDED(hr)) hr = source.reader->SetCurrentMediaType(source.videoStream, nullptr, type.Get());
    return hr;
}

HRESULT SetReaderPcmType(const Source& source, UINT32 sampleRate, UINT32 channels) {
    ComPtr<IMFMediaType> type;
    HRESULT hr = MFCreateMediaType(&type);
    if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampleRate);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, channels * 2);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sampleRate * channels * 2);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    if (SUCCEEDED(hr)) hr = source.reader->SetStreamSelection(source.audioStream, TRUE);
    if (SUCCEEDED(hr)) hr = source.reader->SetCurrentMediaType(source.audioStream, nullptr, type.Get());
    return hr;
}

// Picks the encoder output type with the given rate and channels whose bitrate
// is closest to kAudioBytesPerSecond.
HRESULT FindEncodedAudioType(const GUID& subtype, UINT32 sampleRate, UINT32 channels,
                             ComPtr<IMFMediaType>& result) {
    ComPtr<IMFCollection> types;
    HRESULT hr = MFTranscodeGetAudioOutputAvailableTypes(subtype, MFT_ENUM_FLAG_ALL & ~MFT_ENUM_FLAG_FIELDOFUSE,
                                                         nullptr, &types);
    DWORD count = 0;
    if (SUCCEEDED(hr)) hr = types->GetElementCount(&count);
    if (FAILED(hr)) return hr;

    UINT32 bestDistance = std::numeric_limits<UINT32>::max();
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IUnknown> element;
        ComPtr<IMFMediaType> type;
        if (FAILED(types->GetElement(i, &element)) || FAILED(element.As(&type))) continue;
        if (MFGetAttributeUINT32(type.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0) != sampleRate ||
            MFGetAttributeUINT32(type.Get(), MF_MT_AUDIO_NUM_CHANNELS, 0) != channels) {
            continue;
        }
        const UINT32 bytes = MFGetAttributeUINT32(type.Get(), MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 0);
        const UINT32 distance = bytes > kAudioBytesPerSecond ? bytes - kAudioBytesPerSecond
                                                             : kAudioBytesPerSecond - bytes;
        if (distance < bestDistance) {
            bestDistance = distance;
            result = type;
        }
    }
    return result ? S_OK : MF_E_INVALIDMEDIATYPE;
}

HRESULT CurrentType(const Source& source, DWORD stream, ComPtr<IMFMediaType>& type) {
    return source.reader->GetCurrentMediaType(stream, &type);
}

bool HasData(IMFSample* sample) {
    DWORD size = 0;
    return sample && SUCCEEDED(sample->GetTotalLength(&size)) && size > 0;
}

// Splits decoded audio into the pieces that are played, at their times. format
// is the type the reader gives it in.
HRESULT CutAudio(const std::vector<Edit>& edits, IMFMediaType* format, IMFSample* sample, LONGLONG time,
                 std::vector<ComPtr<IMFSample>>& pieces) {
    pieces.clear();
    const LONGLONG rate = MFGetAttributeUINT32(format, MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
    const DWORD frameSize = MFGetAttributeUINT32(format, MF_MT_AUDIO_BLOCK_ALIGNMENT, 0);
    ComPtr<IMFMediaBuffer> buffer;
    DWORD size = 0;
    HRESULT hr = rate > 0 && frameSize > 0 ? sample->ConvertToContiguousBuffer(&buffer) : MF_E_INVALIDMEDIATYPE;
    if (SUCCEEDED(hr)) hr = buffer->GetCurrentLength(&size);
    if (FAILED(hr)) return hr;
    const LONGLONG frames = size / frameSize;
    const LONGLONG end = time + frames * kSecond / rate;
    for (const Edit& edit : edits) {
        if (edit.to <= time || edit.from >= end) continue;
        const auto frameAt = [&](LONGLONG t) { return std::min(frames, ((t - time) * rate + kSecond / 2) / kSecond); };
        const LONGLONG first = edit.from <= time ? 0 : frameAt(edit.from);
        const LONGLONG last = edit.to >= end ? frames : frameAt(edit.to);
        if (first >= last) continue;
        ComPtr<IMFMediaBuffer> part;
        ComPtr<IMFSample> piece;
        hr = MFCreateMediaBufferWrapper(buffer.Get(), static_cast<DWORD>(first) * frameSize,
                                        static_cast<DWORD>(last - first) * frameSize, &part);
        if (SUCCEEDED(hr)) hr = part->SetCurrentLength(static_cast<DWORD>(last - first) * frameSize);
        if (SUCCEEDED(hr)) hr = MFCreateSample(&piece);
        if (SUCCEEDED(hr)) hr = piece->AddBuffer(part.Get());
        if (SUCCEEDED(hr)) hr = piece->SetSampleTime(time + first * kSecond / rate + edit.shift);
        if (SUCCEEDED(hr)) hr = piece->SetSampleDuration((last - first) * kSecond / rate);
        if (FAILED(hr)) return hr;
        pieces.push_back(piece);
    }
    return S_OK;
}

// --- MP4, M4A and MP3 --------------------------------------------------------

struct WriterPlan {
    GUID container = GUID_NULL;
    bool video = false;
    GUID audioSubtype = GUID_NULL;  // GUID_NULL: no audio.
};

UINT32 VideoBitrate(UINT32 width, UINT32 height, UINT32 rateNumerator, UINT32 rateDenominator) {
    const double framesPerSecond = static_cast<double>(rateNumerator) / rateDenominator;
    // About 7.5 Mbps for 1080p at 30 frames per second.
    const double bits = static_cast<double>(width) * height * framesPerSecond * 0.12;
    return static_cast<UINT32>(std::clamp(bits, 1.5e6, 50e6));
}

HRESULT AddVideoStream(const Source& source, IMFSinkWriter* writer, DWORD& index) {
    UINT32 width = source.width;
    UINT32 height = source.height;
    FitSize(width, height, kMaxVideoPixels, kMaxVideoSide);
    HRESULT hr = SetReaderVideoType(source, MFVideoFormat_NV12, width, height, source.aspectNumerator,
                                    source.aspectDenominator);
    ComPtr<IMFMediaType> input;
    ComPtr<IMFMediaType> output;
    if (SUCCEEDED(hr)) hr = CurrentType(source, source.videoStream, input);
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&output);
    if (SUCCEEDED(hr)) hr = output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    if (SUCCEEDED(hr)) {
        hr = output->SetUINT32(MF_MT_AVG_BITRATE, VideoBitrate(width, height, source.rateNumerator,
                                                               source.rateDenominator));
    }
    if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(output.Get(), MF_MT_FRAME_SIZE, width, height);
    if (SUCCEEDED(hr)) {
        hr = MFSetAttributeRatio(output.Get(), MF_MT_FRAME_RATE, source.rateNumerator, source.rateDenominator);
    }
    if (SUCCEEDED(hr)) {
        hr = MFSetAttributeRatio(output.Get(), MF_MT_PIXEL_ASPECT_RATIO, source.aspectNumerator,
                                 source.aspectDenominator);
    }
    if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    if (SUCCEEDED(hr)) hr = writer->AddStream(output.Get(), &index);
    if (SUCCEEDED(hr)) hr = writer->SetInputMediaType(index, input.Get(), nullptr);
    if (FAILED(hr)) return hr;

    // Variable bitrate around the target looks better than the default constant
    // bitrate. Encoders that do not support it keep their default.
    ComPtr<ICodecAPI> codec;
    if (SUCCEEDED(writer->GetServiceForStream(index, GUID_NULL, IID_PPV_ARGS(&codec)))) {
        VARIANT value;
        VariantInit(&value);
        value.vt = VT_UI4;
        value.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
        codec->SetValue(&CODECAPI_AVEncCommonRateControlMode, &value);
    }
    return S_OK;
}

HRESULT AddAudioStream(const Source& source, const GUID& subtype, IMFSinkWriter* writer, DWORD& index) {
    // AAC and MP3 encoders take 44.1 or 48 kHz, mono or stereo.
    const UINT32 sampleRate = source.sampleRate == 44100 ? 44100 : 48000;
    const UINT32 channels = source.channels >= 2 ? 2 : 1;
    ComPtr<IMFMediaType> output;
    ComPtr<IMFMediaType> input;
    HRESULT hr = FindEncodedAudioType(subtype, sampleRate, channels, output);
    if (SUCCEEDED(hr)) hr = SetReaderPcmType(source, sampleRate, channels);
    if (SUCCEEDED(hr)) hr = CurrentType(source, source.audioStream, input);
    if (SUCCEEDED(hr)) hr = writer->AddStream(output.Get(), &index);
    if (SUCCEEDED(hr)) hr = writer->SetInputMediaType(index, input.Get(), nullptr);
    return hr;
}

HRESULT CreateWriter(IStream* output, const WriterPlan& plan, bool hardware, ComPtr<IMFSinkWriter>& writer) {
    ComPtr<IMFByteStream> byteStream;
    ComPtr<IMFAttributes> attributes;
    HRESULT hr = MFCreateMFByteStreamOnStream(output, &byteStream);
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attributes, 3);
    if (SUCCEEDED(hr)) hr = attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, plan.container);
    if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hardware);
    if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    if (SUCCEEDED(hr)) hr = MFCreateSinkWriterFromURL(nullptr, byteStream.Get(), attributes.Get(), &writer);
    return hr;
}

// Media Foundation can return early samples with negative times (encoder
// priming); the file starts at the first sample.
struct Clock {
    bool started = false;
    LONGLONG offset = 0;

    LONGLONG Adjust(LONGLONG time) {
        if (!started) {
            started = true;
            offset = time < 0 ? -time : 0;
        }
        return std::max<LONGLONG>(0, time + offset);
    }
};

void ReportTime(const Source& source, const MediaProgress& progress, LONGLONG time) {
    if (source.duration > 0) progress.Report(std::clamp(static_cast<double>(time) / source.duration, 0.0, 1.0));
}

HRESULT Transcode(Source& source, const WriterPlan& plan, IStream* output, bool hardware,
                  const MediaProgress& progress) {
    const ComPtr<CheckedStream> checked = Microsoft::WRL::Make<CheckedStream>(output);
    if (!checked) return E_OUTOFMEMORY;
    ComPtr<IMFSinkWriter> writer;
    HRESULT hr = CreateWriter(checked.Get(), plan, hardware, writer);
    DWORD videoOut = kNoStream;
    DWORD audioOut = kNoStream;
    if (SUCCEEDED(hr) && plan.video) hr = AddVideoStream(source, writer.Get(), videoOut);
    if (SUCCEEDED(hr) && plan.audioSubtype != GUID_NULL) {
        hr = AddAudioStream(source, plan.audioSubtype, writer.Get(), audioOut);
    }
    if (SUCCEEDED(hr)) hr = writer->BeginWriting();
    if (FAILED(hr)) return hr;

    bool videoDone = videoOut == kNoStream;
    bool audioDone = audioOut == kNoStream;
    const LONGLONG frameTime = kSecond * source.rateDenominator / source.rateNumerator;
    ComPtr<IMFMediaType> pcm;
    if (audioOut != kNoStream) {
        hr = CurrentType(source, source.audioStream, pcm);
        if (FAILED(hr)) return hr;
    }
    std::vector<ComPtr<IMFSample>> pieces;
    Clock clock;
    while (!videoDone || !audioDone) {
        if (progress.Canceled()) return kErrorCanceled;
        if (FAILED(checked->failure())) return checked->failure();
        DWORD stream = 0;
        DWORD flags = 0;
        LONGLONG time = 0;
        ComPtr<IMFSample> sample;
        hr = source.samples->Read(source.reader.Get(), static_cast<DWORD>(MF_SOURCE_READER_ANY_STREAM), progress,
                                  stream, flags, time, sample);
        if (FAILED(hr)) return hr;
        if (flags & MF_SOURCE_READERF_ERROR) return E_FAIL;

        const bool isVideo = stream == source.videoStream;
        const DWORD out = isVideo ? videoOut : audioOut;
        if (out == kNoStream) continue;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) (isVideo ? videoDone : audioDone) = true;
        if (!isVideo) source.audioRead = source.audioRead || HasData(sample.Get());
        const std::vector<Edit>& edits = isVideo ? source.videoEdits : source.audioEdits;
        if (!edits.empty() && time >= edits.back().to) {  // The rest is cut out.
            // The stream stays selected: turning it off while the reader works ahead
            // makes the next read fail now and then.
            (isVideo ? videoDone : audioDone) = true;
            continue;
        }
        if (sample && !isVideo && !edits.empty()) {
            hr = CutAudio(edits, pcm.Get(), sample.Get(), time, pieces);
            for (const ComPtr<IMFSample>& piece : pieces) {
                if (SUCCEEDED(hr)) hr = piece->GetSampleTime(&time);
                if (SUCCEEDED(hr)) hr = piece->SetSampleTime(clock.Adjust(time));
                if (SUCCEEDED(hr)) hr = writer->WriteSample(out, piece.Get());
            }
            if (FAILED(hr)) return hr;
            ReportTime(source, progress, time);
            continue;
        }
        if (!MapFrame(edits, isVideo ? frameTime : 0, time)) continue;
        if (flags & MF_SOURCE_READERF_STREAMTICK) {
            hr = writer->SendStreamTick(out, clock.Adjust(time));
            if (FAILED(hr)) return hr;
        }
        if (!sample) continue;
        hr = sample->SetSampleTime(clock.Adjust(time));
        if (SUCCEEDED(hr)) hr = writer->WriteSample(out, sample.Get());
        if (FAILED(hr)) return hr;
        ReportTime(source, progress, time);
    }
    if (!plan.video && !source.audioRead) return kErrorUnreadableAudio;
    hr = writer->Finalize();
    return FAILED(checked->failure()) ? checked->failure() : hr;
}

HRESULT ResetStream(IStream* stream) {
    LARGE_INTEGER zero{};
    HRESULT hr = stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    if (SUCCEEDED(hr)) hr = stream->SetSize(ULARGE_INTEGER{});
    return hr;
}

// --- WAV -------------------------------------------------------------------

HRESULT WriteBytes(IStream* output, const void* data, ULONG size) {
    ULONG written = 0;
    const HRESULT hr = output->Write(data, size, &written);
    if (FAILED(hr)) return hr;
    return written == size ? S_OK : STG_E_MEDIUMFULL;
}

HRESULT WriteWavHeader(IStream* output, UINT32 sampleRate, UINT16 channels, UINT32 dataSize) {
    struct Header {
        char riff[4];
        UINT32 riffSize;
        char wave[4];
        char fmt[4];
        UINT32 fmtSize;
        UINT16 formatTag;
        UINT16 channels;
        UINT32 sampleRate;
        UINT32 bytesPerSecond;
        UINT16 blockAlign;
        UINT16 bitsPerSample;
        char data[4];
        UINT32 dataSize;
    };
    static_assert(sizeof(Header) == 44);
    Header header{};
    std::memcpy(header.riff, "RIFF", 4);
    header.riffSize = dataSize + sizeof(Header) - 8;
    std::memcpy(header.wave, "WAVE", 4);
    std::memcpy(header.fmt, "fmt ", 4);
    header.fmtSize = 16;
    header.formatTag = 1;  // PCM
    header.channels = channels;
    header.sampleRate = sampleRate;
    header.blockAlign = static_cast<UINT16>(channels * 2);
    header.bytesPerSecond = sampleRate * header.blockAlign;
    header.bitsPerSample = 16;
    std::memcpy(header.data, "data", 4);
    header.dataSize = dataSize;

    LARGE_INTEGER zero{};
    HRESULT hr = output->Seek(zero, STREAM_SEEK_SET, nullptr);
    if (SUCCEEDED(hr)) hr = WriteBytes(output, &header, sizeof(header));
    return hr;
}

HRESULT ConvertToWav(Source& source, IStream* output, const MediaProgress& progress) {
    const UINT16 channels = source.channels >= 2 ? 2 : 1;
    HRESULT hr = SetReaderPcmType(source, source.sampleRate, channels);
    ComPtr<IMFMediaType> type;
    if (SUCCEEDED(hr)) hr = CurrentType(source, source.audioStream, type);
    if (FAILED(hr)) return hr;
    const UINT32 sampleRate = MFGetAttributeUINT32(type.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, source.sampleRate);

    // The sizes are filled in once the data is complete.
    hr = WriteWavHeader(output, sampleRate, channels, 0);
    if (FAILED(hr)) return hr;
    constexpr uint64_t kMaxData = 0xFFFFFFFFull - 44;
    uint64_t dataSize = 0;
    std::vector<ComPtr<IMFSample>> pieces;
    for (;;) {
        if (progress.Canceled()) return kErrorCanceled;
        DWORD stream = 0;
        DWORD flags = 0;
        LONGLONG time = 0;
        ComPtr<IMFSample> sample;
        hr = source.samples->Read(source.reader.Get(), source.audioStream, progress, stream, flags, time, sample);
        if (FAILED(hr)) return hr;
        if (flags & MF_SOURCE_READERF_ERROR) return E_FAIL;
        source.audioRead = source.audioRead || HasData(sample.Get());
        pieces.clear();
        if (sample && source.audioEdits.empty()) {
            pieces.push_back(sample);
        } else if (sample) {
            hr = CutAudio(source.audioEdits, type.Get(), sample.Get(), time, pieces);
            if (FAILED(hr)) return hr;
        }
        for (const ComPtr<IMFSample>& piece : pieces) {
            ComPtr<IMFMediaBuffer> buffer;
            BYTE* data = nullptr;
            DWORD length = 0;
            hr = piece->ConvertToContiguousBuffer(&buffer);
            if (SUCCEEDED(hr)) hr = buffer->Lock(&data, nullptr, &length);
            if (FAILED(hr)) return hr;
            if (dataSize + length > kMaxData) {
                buffer->Unlock();
                return kErrorTooLargeForWav;
            }
            hr = WriteBytes(output, data, length);
            buffer->Unlock();
            if (FAILED(hr)) return hr;
            dataSize += length;
            ReportTime(source, progress, time);
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!source.audioEdits.empty() && time >= source.audioEdits.back().to) break;
    }
    if (!source.audioRead) return kErrorUnreadableAudio;
    // A data chunk must have an even size; 16-bit samples always do.
    return WriteWavHeader(output, sampleRate, channels, static_cast<UINT32>(dataSize));
}

// --- GIF -------------------------------------------------------------------

HRESULT SetMetadata(IWICMetadataQueryWriter* writer, const wchar_t* name, PROPVARIANT& value) {
    return writer->SetMetadataByName(name, &value);
}

HRESULT SetUInt16(IWICMetadataQueryWriter* writer, const wchar_t* name, USHORT number) {
    PROPVARIANT value;
    PropVariantInit(&value);
    value.vt = VT_UI2;
    value.uiVal = number;
    return SetMetadata(writer, name, value);
}

HRESULT SetBytes(IWICMetadataQueryWriter* writer, const wchar_t* name, const void* bytes, ULONG size) {
    PROPVARIANT value;
    PropVariantInit(&value);
    value.vt = VT_UI1 | VT_VECTOR;
    value.caub.cElems = size;
    value.caub.pElems = static_cast<UCHAR*>(const_cast<void*>(bytes));
    return SetMetadata(writer, name, value);
}

class GifWriter {
public:
    HRESULT Begin(IWICImagingFactory* factory, IStream* output, UINT width, UINT height) {
        factory_ = factory;
        HRESULT hr = factory->CreateEncoder(GUID_ContainerFormatGif, nullptr, &encoder_);
        if (SUCCEEDED(hr)) hr = encoder_->Initialize(output, WICBitmapEncoderNoCache);
        ComPtr<IWICMetadataQueryWriter> metadata;
        if (SUCCEEDED(hr)) hr = encoder_->GetMetadataQueryWriter(&metadata);
        // The NETSCAPE2.0 extension with a loop count of 0 makes the GIF loop forever.
        static constexpr char kApplication[] = "NETSCAPE2.0";
        static constexpr BYTE kLoopForever[] = {3, 1, 0, 0};
        if (SUCCEEDED(hr)) hr = SetBytes(metadata.Get(), L"/appext/Application", kApplication, 11);
        if (SUCCEEDED(hr)) hr = SetBytes(metadata.Get(), L"/appext/Data", kLoopForever, sizeof(kLoopForever));
        if (SUCCEEDED(hr)) hr = SetUInt16(metadata.Get(), L"/logscrdesc/Width", static_cast<USHORT>(width));
        if (SUCCEEDED(hr)) hr = SetUInt16(metadata.Get(), L"/logscrdesc/Height", static_cast<USHORT>(height));
        return hr;
    }

    // delay is in hundredths of a second.
    HRESULT AddFrame(IWICBitmap* bitmap, USHORT delay) {
        UINT width = 0;
        UINT height = 0;
        ComPtr<IWICPalette> palette;
        ComPtr<IWICFormatConverter> indexed;
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IWICMetadataQueryWriter> metadata;
        HRESULT hr = bitmap->GetSize(&width, &height);
        if (SUCCEEDED(hr)) hr = factory_->CreatePalette(&palette);
        if (SUCCEEDED(hr)) hr = palette->InitializeFromBitmap(bitmap, 256, FALSE);
        if (SUCCEEDED(hr)) hr = factory_->CreateFormatConverter(&indexed);
        if (SUCCEEDED(hr)) {
            hr = indexed->Initialize(bitmap, GUID_WICPixelFormat8bppIndexed, WICBitmapDitherTypeErrorDiffusion,
                                     palette.Get(), 0.0, WICBitmapPaletteTypeCustom);
        }
        if (SUCCEEDED(hr)) hr = encoder_->CreateNewFrame(&frame, nullptr);
        if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
        if (SUCCEEDED(hr)) hr = frame->SetSize(width, height);
        WICPixelFormatGUID format = GUID_WICPixelFormat8bppIndexed;
        if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
        if (SUCCEEDED(hr)) hr = frame->SetPalette(palette.Get());
        if (SUCCEEDED(hr)) hr = frame->GetMetadataQueryWriter(&metadata);
        if (SUCCEEDED(hr)) hr = SetUInt16(metadata.Get(), L"/grctlext/Delay", delay);
        if (SUCCEEDED(hr)) hr = frame->WriteSource(indexed.Get(), nullptr);
        if (SUCCEEDED(hr)) hr = frame->Commit();
        if (SUCCEEDED(hr)) ++frames_;
        return hr;
    }

    HRESULT End() { return frames_ > 0 ? encoder_->Commit() : kErrorNoVideo; }

private:
    IWICImagingFactory* factory_ = nullptr;
    ComPtr<IWICBitmapEncoder> encoder_;
    UINT frames_ = 0;
};

// Copies a decoded RGB32 frame into a WIC bitmap.
HRESULT FrameToBitmap(IWICImagingFactory* factory, IMFSample* sample, UINT width, UINT height, LONG defaultStride,
                      ComPtr<IWICBitmap>& result) {
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
    if (FAILED(hr)) return hr;

    BYTE* scan0 = nullptr;
    LONG pitch = 0;
    BYTE* data = nullptr;
    DWORD length = 0;
    ComPtr<IMF2DBuffer> buffer2d;
    const bool locked2d = SUCCEEDED(buffer.As(&buffer2d)) && SUCCEEDED(buffer2d->Lock2D(&scan0, &pitch));
    if (!locked2d) {
        hr = buffer->Lock(&data, nullptr, &length);
        if (FAILED(hr)) return hr;
        pitch = defaultStride;
        const uint64_t needed = static_cast<uint64_t>(std::abs(pitch)) * height;
        if (std::abs(pitch) < static_cast<LONG>(width * 4) || length < needed) {
            buffer->Unlock();
            return MF_E_INVALIDMEDIATYPE;
        }
        scan0 = pitch < 0 ? data + static_cast<size_t>(-pitch) * (height - 1) : data;
    }

    ComPtr<IWICBitmap> bitmap;
    hr = factory->CreateBitmap(width, height, GUID_WICPixelFormat32bppBGR, WICBitmapCacheOnLoad, &bitmap);
    ComPtr<IWICBitmapLock> lock;
    WICRect all{0, 0, static_cast<INT>(width), static_cast<INT>(height)};
    if (SUCCEEDED(hr)) hr = bitmap->Lock(&all, WICBitmapLockWrite, &lock);
    UINT stride = 0;
    UINT size = 0;
    BYTE* pixels = nullptr;
    if (SUCCEEDED(hr)) hr = lock->GetStride(&stride);
    if (SUCCEEDED(hr)) hr = lock->GetDataPointer(&size, &pixels);
    if (SUCCEEDED(hr)) {
        for (UINT y = 0; y < height; ++y) {
            std::memcpy(pixels + static_cast<size_t>(y) * stride, scan0 + static_cast<ptrdiff_t>(y) * pitch,
                        static_cast<size_t>(width) * 4);
        }
    }
    lock.Reset();
    if (locked2d) {
        buffer2d->Unlock2D();
    } else {
        buffer->Unlock();
    }
    if (SUCCEEDED(hr)) result = bitmap;
    return hr;
}

// True when two frames of the same size look the same. Video compression
// changes still pictures a little from frame to frame, which a GIF's 256
// colors could not show anyway.
bool SameFrame(IWICBitmap* a, IWICBitmap* b) {
    UINT width = 0;
    UINT height = 0;
    if (FAILED(a->GetSize(&width, &height))) return false;
    const WICRect all{0, 0, static_cast<INT>(width), static_cast<INT>(height)};
    ComPtr<IWICBitmapLock> lockA;
    ComPtr<IWICBitmapLock> lockB;
    UINT strideA = 0;
    UINT strideB = 0;
    UINT sizeA = 0;
    UINT sizeB = 0;
    BYTE* pixelsA = nullptr;
    BYTE* pixelsB = nullptr;
    if (FAILED(a->Lock(&all, WICBitmapLockRead, &lockA)) || FAILED(b->Lock(&all, WICBitmapLockRead, &lockB)) ||
        FAILED(lockA->GetStride(&strideA)) || FAILED(lockB->GetStride(&strideB)) ||
        FAILED(lockA->GetDataPointer(&sizeA, &pixelsA)) || FAILED(lockB->GetDataPointer(&sizeB, &pixelsB))) {
        return false;
    }
    constexpr int kTolerance = 6;
    for (UINT y = 0; y < height; ++y) {
        const BYTE* rowA = pixelsA + static_cast<size_t>(y) * strideA;
        const BYTE* rowB = pixelsB + static_cast<size_t>(y) * strideB;
        for (UINT x = 0; x < width * 4; ++x) {
            if (std::abs(rowA[x] - rowB[x]) > kTolerance) return false;
        }
    }
    return true;
}

}  // namespace

FrameRate ChooseFrameRate(FrameRate reported, std::vector<std::vector<LONGLONG>> samples, bool whole) {
    // Encoders reject 172 frames per second and more. Slow-motion videos keep one
    // of every two, three... frames, so that motion stays even.
    constexpr double kMaxFrameRate = 171.5;
    FrameRate rate = MeasureFrameRate(reported, std::move(samples), whole);
    rate.denominator *= static_cast<UINT32>(
        std::max(1.0, std::ceil(static_cast<double>(rate.numerator) / rate.denominator / kMaxFrameRate)));
    return rate;
}

HRESULT ConvertMedia(const std::wstring& sourcePath, Format target, IStream* output,
                     const MediaProgress& progress, HRESULT* warning) {
    MediaFoundation mediaFoundation;
    if (FAILED(mediaFoundation.hr())) return mediaFoundation.hr();
    Source source;
    HRESULT hr = OpenSource(sourcePath, target == Format::Mp4, true, source);
    if (FAILED(hr)) return hr;

    WriterPlan plan;
    switch (target) {
        case Format::Mp4:
            if (source.videoStream == kNoStream) return kErrorNoVideo;
            plan.container = MFTranscodeContainerType_MPEG4;
            plan.video = true;
            if (source.audioStream != kNoStream) plan.audioSubtype = MFAudioFormat_AAC;
            break;
        case Format::M4a:
            plan.container = MFTranscodeContainerType_MPEG4;
            plan.audioSubtype = MFAudioFormat_AAC;
            break;
        case Format::Mp3:
            plan.container = MFTranscodeContainerType_MP3;
            plan.audioSubtype = MFAudioFormat_MP3;
            break;
        case Format::Wav:
            if (source.audioStream == kNoStream) break;
            return ConvertToWav(source, output, progress);
        default:
            return kErrorWrongKind;
    }
    if (target != Format::Mp4 && source.audioStream == kNoStream) {
        return source.unreadableAudio ? kErrorUnreadableAudio : kErrorNoAudio;
    }
    if (plan.video) {
        hr = MatchFrameRate(sourcePath, source, progress);
        if (FAILED(hr)) return hr;
    }

    // Hardware encoders are much faster, but a few fail on some inputs; then
    // the conversion starts over with the encoders built into Windows.
    hr = Transcode(source, plan, output, true, progress);
    if (FAILED(hr) && hr != kErrorCanceled && hr != kErrorStalled && plan.video) {
        progress.Report(0.0);
        Source retry;
        hr = ResetStream(output);
        if (SUCCEEDED(hr)) hr = OpenSource(sourcePath, true, true, retry);
        retry.rateNumerator = source.rateNumerator;
        retry.rateDenominator = source.rateDenominator;
        if (SUCCEEDED(hr)) hr = Transcode(retry, plan, output, false, progress);
        source.audioRead = retry.audioRead;
    }
    // Windows says it can read some tracks and then finds nothing in them.
    const bool unheard = source.unreadableAudio || (source.audioStream != kNoStream && !source.audioRead);
    if (SUCCEEDED(hr) && plan.video && unheard && warning) *warning = kErrorUnreadableAudio;
    return hr;
}

HRESULT ConvertVideoToGif(IWICImagingFactory* factory, const std::wstring& sourcePath, IStream* output,
                          const MediaProgress& progress) {
    MediaFoundation mediaFoundation;
    if (FAILED(mediaFoundation.hr())) return mediaFoundation.hr();
    Source source;
    HRESULT hr = OpenSource(sourcePath, true, false, source);
    if (FAILED(hr)) return hr;
    if (source.videoStream == kNoStream) return kErrorNoVideo;
    if (source.duration > kGifMaxDuration + kGifDurationSlack) return kErrorTooLongForGif;
    hr = MatchFrameRate(sourcePath, source, progress);
    if (FAILED(hr)) return hr;

    // Frames are decoded straight at the GIF size, with square pixels.
    UINT32 width = static_cast<UINT32>(static_cast<double>(source.width) * source.aspectNumerator /
                                       source.aspectDenominator);
    UINT32 height = source.height;
    FitSize(width, height, kMaxVideoPixels, kGifMaxSide);
    hr = SetReaderVideoType(source, MFVideoFormat_RGB32, width, height, 1, 1);
    ComPtr<IMFMediaType> type;
    if (SUCCEEDED(hr)) hr = CurrentType(source, source.videoStream, type);
    if (SUCCEEDED(hr)) hr = MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height);
    if (FAILED(hr)) return hr;
    const LONG defaultStride =
        static_cast<LONG>(MFGetAttributeUINT32(type.Get(), MF_MT_DEFAULT_STRIDE, width * 4));

    GifWriter gif;
    hr = gif.Begin(factory, output, width, height);
    if (FAILED(hr)) return hr;

    // Each output frame shows the latest video frame at its time. A video frame
    // that lasts several output frames, or that repeats the previous one (a still
    // screen recording, a pause), is written once with a longer delay.
    constexpr LONGLONG kFrameTime = kSecond / kGifFramesPerSecond;
    constexpr USHORT kFrameDelay = 100 / kGifFramesPerSecond;
    ComPtr<IWICBitmap> pending;
    USHORT pendingFrames = 0;
    LONGLONG nextFrameTime = 0;
    LONGLONG start = -1;
    LONGLONG end = 0;  // When the pending frame stops showing.
    for (;;) {
        if (progress.Canceled()) return kErrorCanceled;
        DWORD stream = 0;
        DWORD flags = 0;
        LONGLONG time = 0;
        ComPtr<IMFSample> sample;
        hr = source.samples->Read(source.reader.Get(), source.videoStream, progress, stream, flags, time, sample);
        if (FAILED(hr)) return hr;
        if (flags & MF_SOURCE_READERF_ERROR) return E_FAIL;
        if (!source.videoEdits.empty() && time >= source.videoEdits.back().to) break;
        if (sample && MapFrame(source.videoEdits, kSecond * source.rateDenominator / source.rateNumerator, time)) {
            if (start < 0) start = time;
            const LONGLONG relative = time - start;
            if (relative >= kGifMaxDuration + kGifDurationSlack) return kErrorTooLongForGif;

            // Output frames before this one keep showing the pending frame.
            while (nextFrameTime < relative) {
                if (pending) ++pendingFrames;
                nextFrameTime += kFrameTime;
            }
            LONGLONG frameDuration = 0;
            if (FAILED(sample->GetSampleDuration(&frameDuration)) || frameDuration <= 0) {
                frameDuration = kSecond * source.rateDenominator / source.rateNumerator;
            }
            end = relative + frameDuration;
            ComPtr<IWICBitmap> frame;
            hr = FrameToBitmap(factory, sample.Get(), width, height, defaultStride, frame);
            if (FAILED(hr)) return hr;
            if (!pending || !SameFrame(pending.Get(), frame.Get())) {
                if (pending && pendingFrames > 0) {
                    hr = gif.AddFrame(pending.Get(), static_cast<USHORT>(pendingFrames * kFrameDelay));
                    if (FAILED(hr)) return hr;
                }
                pending = frame;
                pendingFrames = 0;
            }
            ReportTime(source, progress, time);
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    if (pending) {
        for (; nextFrameTime < end; nextFrameTime += kFrameTime) ++pendingFrames;
        hr = gif.AddFrame(pending.Get(), static_cast<USHORT>(std::max<USHORT>(pendingFrames, 1) * kFrameDelay));
        if (FAILED(hr)) return hr;
    }
    return gif.End();
}

}  // namespace iris
