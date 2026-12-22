#include "converter.h"

#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <new>
#include <set>
#include <system_error>
#include <thread>

#include "errors.h"
#include "image.h"
#include "media.h"
#include "output_file.h"

using Microsoft::WRL::ComPtr;

namespace iris {
namespace {

// Image codecs are CPU and memory heavy; a few threads saturate the disk and
// keep peak memory predictable on large batches.
constexpr unsigned kMaxThreads = 4;

FileResult Failure(HRESULT hr) {
    FileResult result;
    result.outcome = hr == kErrorCanceled ? Outcome::Canceled : Outcome::Failed;
    result.error = hr;
    return result;
}

SourceKind KindOf(const std::wstring& path) { return KindFromExtension(PathExtension(path)); }

// A video cannot become a PNG, nor an MP3 an MP4. Files with an unknown
// extension (only possible from the command line) are simply tried.
bool IsWrongKind(const std::wstring& path, Format target) {
    const SourceKind kind = KindOf(path);
    return kind != SourceKind::Unknown && !CanConvert(kind, target);
}

// Video and audio go through Media Foundation, and so do GIFs made from videos.
bool UsesMediaFoundation(const std::wstring& path, Format target) {
    return IsMediaFormat(target) || (target == Format::Gif && KindOf(path) == SourceKind::Video);
}

FileResult ConvertImage(IWICImagingFactory* factory, const std::wstring& sourcePath, Format target) {
    if (IsWrongKind(sourcePath, target)) return Failure(kErrorWrongKind);

    Image image;
    HRESULT hr = DecodeImage(factory, sourcePath, image);
    if (FAILED(hr)) return Failure(hr);
    if (IsInFormat(image, target)) {
        FileResult result;
        result.outcome = Outcome::AlreadyInFormat;
        return result;
    }

    OutputFile output;
    {
        ComPtr<IStream> stream;
        hr = output.Create(sourcePath, stream);
        if (SUCCEEDED(hr)) hr = EncodeImage(factory, image, target, stream.Get());
        if (SUCCEEDED(hr)) hr = stream->Commit(STGC_DEFAULT);
        if (FAILED(hr)) return Failure(hr);  // The temporary file is deleted by OutputFile.
    }
    image = Image{};  // Close the source file before the rename.

    FileResult result;
    hr = output.Commit(sourcePath, FormatExtension(target), result.outputPath);
    if (FAILED(hr)) return Failure(hr);
    result.outcome = Outcome::Converted;
    return result;
}

FileResult ConvertMediaFile(IWICImagingFactory* factory, const std::wstring& sourcePath, Format target,
                            const MediaProgress& progress) {
    if (IsWrongKind(sourcePath, target)) return Failure(kErrorWrongKind);
    // Files are compared by extension: probing a video takes longer than the
    // menu can wait, and re-encoding one in its own format only loses quality.
    Format current{};
    if (FormatFromExtension(PathExtension(sourcePath), current) && current == target) {
        FileResult result;
        result.outcome = Outcome::AlreadyInFormat;
        return result;
    }

    FileResult result;
    OutputFile output;
    {
        ComPtr<IStream> stream;
        HRESULT hr = output.Create(sourcePath, stream);
        if (SUCCEEDED(hr)) {
            hr = target == Format::Gif ? ConvertVideoToGif(factory, sourcePath, stream.Get(), progress)
                                       : ConvertMedia(sourcePath, target, stream.Get(), progress, &result.warning);
        }
        if (SUCCEEDED(hr)) hr = stream->Commit(STGC_DEFAULT);
        if (FAILED(hr)) return Failure(hr);
    }

    const HRESULT hr = output.Commit(sourcePath, FormatExtension(target), result.outputPath);
    if (FAILED(hr)) return Failure(hr);
    result.outcome = Outcome::Converted;
    return result;
}

FileResult ConvertWithFactory(IWICImagingFactory* factory, const std::wstring& sourcePath, Format target,
                              const MediaProgress& progress) {
    // A file that does not fit in memory fails on its own; the rest of the batch
    // goes on. The temporary file is already gone when the exception gets here.
    try {
        return UsesMediaFoundation(sourcePath, target) ? ConvertMediaFile(factory, sourcePath, target, progress)
                                                       : ConvertImage(factory, sourcePath, target);
    } catch (const std::bad_alloc&) {
        return Failure(E_OUTOFMEMORY);
    }
}

HRESULT CreateFactory(ComPtr<IWICImagingFactory>& factory) {
    return CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
}

bool IsCanceled(const ConvertOptions& options) { return options.cancel && options.cancel->load(); }

}  // namespace

FileResult ConvertFile(const std::wstring& sourcePath, Format target, const ConvertOptions& options) {
    if (IsCanceled(options)) return Failure(kErrorCanceled);
    ComPtr<IWICImagingFactory> factory;
    const HRESULT hr = CreateFactory(factory);
    if (FAILED(hr)) return Failure(hr);
    MediaProgress progress{options.cancel};
    if (options.progress) progress.report = [&](double fraction) { options.progress(0, fraction); };
    return ConvertWithFactory(factory.Get(), sourcePath, target, progress);
}

std::vector<FileResult> ConvertFiles(const std::vector<std::wstring>& sourcePaths, Format target,
                                     const ConvertOptions& options) {
    std::vector<FileResult> results(sourcePaths.size());
    std::vector<size_t> images;
    std::vector<size_t> media;
    for (size_t i = 0; i < sourcePaths.size(); ++i) {
        (UsesMediaFoundation(sourcePaths[i], target) ? media : images).push_back(i);
    }

    std::set<std::wstring> folders;
    for (const std::wstring& path : sourcePaths) {
        if (folders.insert(path.substr(0, path.find_last_of(L"\\/") + 1)).second) DeleteStaleTempFiles(path);
    }

    const double total = static_cast<double>(sourcePaths.size());
    std::atomic<size_t> finished{0};
    auto report = [&](size_t index, double fraction) {
        if (options.progress) options.progress(index, std::min(1.0, (finished.load() + fraction) / total));
    };

    std::atomic<size_t> next{0};
    auto work = [&]() {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
        ComPtr<IWICImagingFactory> factory;
        // RPC_E_CHANGED_MODE: the caller's thread already has COM in another mode.
        const HRESULT hr = FAILED(init) && init != RPC_E_CHANGED_MODE ? init : CreateFactory(factory);
        for (size_t n = next++; n < images.size(); n = next++) {
            const size_t i = images[n];
            if (IsCanceled(options)) {
                results[i] = Failure(kErrorCanceled);
            } else {
                results[i] = SUCCEEDED(hr) ? ConvertWithFactory(factory.Get(), sourcePaths[i], target, {})
                                           : Failure(hr);
            }
            ++finished;
            report(i, 0.0);
        }
        factory.Reset();
        if (SUCCEEDED(init)) CoUninitialize();
    };

    const unsigned hardware = std::max(1u, std::thread::hardware_concurrency());
    const size_t threadCount = std::min<size_t>({images.size(), hardware, kMaxThreads});
    std::vector<std::thread> threads;
    threads.reserve(threadCount);
    try {
        for (size_t i = 1; i < threadCount; ++i) threads.emplace_back(work);
    } catch (const std::system_error&) {
        // No resources for another thread: the ones there are do all the work.
    } catch (const std::bad_alloc&) {
    }
    if (!images.empty()) work();  // The calling thread works too.
    for (std::thread& thread : threads) thread.join();

    if (!media.empty()) {
        ComPtr<IWICImagingFactory> factory;
        const HRESULT hr = CreateFactory(factory);
        for (const size_t i : media) {
            MediaProgress progress{options.cancel, [&](double fraction) { report(i, fraction); }};
            report(i, 0.0);
            if (IsCanceled(options)) {
                results[i] = Failure(kErrorCanceled);
            } else {
                results[i] = SUCCEEDED(hr) ? ConvertWithFactory(factory.Get(), sourcePaths[i], target, progress)
                                           : Failure(hr);
            }
            ++finished;
            report(i, 0.0);
        }
    }
    return results;
}

}  // namespace iris
