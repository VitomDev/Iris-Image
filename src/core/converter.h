#pragma once

#include <windows.h>

#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "formats.h"

namespace iris {

enum class Outcome {
    Converted,
    AlreadyInFormat,  // Nothing written: re-encoding would only lose quality.
    Failed,
    Canceled,  // Not converted because the user canceled the batch.
};

struct FileResult {
    Outcome outcome = Outcome::Failed;
    HRESULT error = S_OK;     // Set when outcome is Failed.
    std::wstring outputPath;  // Set when outcome is Converted.
    HRESULT warning = S_OK;   // Set when outcome is Converted but something is missing.
};

struct ConvertOptions {
    // When set, stops the batch as soon as possible. Files not finished by then
    // are reported as Canceled and leave nothing behind.
    const std::atomic<bool>* cancel = nullptr;
    // Called from worker threads with the file being worked on and the overall
    // progress of the batch, from 0 to 1.
    std::function<void(size_t index, double progress)> progress;
};

// Converts one image, video or audio file into a new file next to it. COM must
// be initialized on the calling thread.
FileResult ConvertFile(const std::wstring& sourcePath, Format target, const ConvertOptions& options = {});

// Converts several files. Images use a small, bounded number of worker threads;
// videos and audio, which keep every core busy on their own, go one at a time.
// Results are in the same order as the paths. One failure never stops the rest.
std::vector<FileResult> ConvertFiles(const std::vector<std::wstring>& sourcePaths, Format target,
                                     const ConvertOptions& options = {});

}  // namespace iris
