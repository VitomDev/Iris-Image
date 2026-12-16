#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace iris {

// Shared between the conversion thread and the progress window.
struct ProgressState {
    std::atomic<bool> cancel{false};
    std::atomic<size_t> index{0};    // File being converted.
    std::atomic<int> permille{0};    // Overall progress, 0 to 1000.
};

// Runs work on a background thread (with COM initialized) and returns when it
// is done. If it takes longer than a moment, a small window shows the progress
// with a Cancel button, which sets state.cancel. Quick conversions show nothing.
void RunWithProgress(const std::wstring& heading, const std::vector<std::wstring>& names,
                     ProgressState& state, const std::function<void()>& work);

}  // namespace iris
