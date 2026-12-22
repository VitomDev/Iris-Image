// Iris.exe: the conversion worker started by the Explorer context menu.
//
//   Iris.exe convert <format> <file>...
//   Iris.exe convert <format> --list <file>   (UTF-16 file, one path per line;
//                                             deleted after reading if it is one
//                                             the context menu wrote)
//
// It converts the files, shows a progress window when that takes more than a
// moment, reports failures with a notification and exits.

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <new>
#include <string>
#include <vector>

#include "../core/converter.h"
#include "../core/errors.h"
#include "../core/output_file.h"
#include "notification.h"
#include "progress_window.h"

namespace {

constexpr int kExitSuccess = 0;
constexpr int kExitUsage = 2;
constexpr int kExitFailures = 1;
constexpr size_t kMaxListedFailures = 3;

std::wstring FileName(const std::wstring& path) {
    const size_t separator = path.find_last_of(L"\\/");
    return separator == std::wstring::npos ? path : path.substr(separator + 1);
}

// True for the lists the context menu writes: "Iris-<token>.txt" in the
// temporary folder. Any other list belongs to the user.
bool IsOwnList(const std::wstring& listPath) {
    wchar_t folder[MAX_PATH + 1];
    const DWORD length = GetTempPathW(ARRAYSIZE(folder), folder);
    return length > 0 && length < ARRAYSIZE(folder) && listPath.size() > length &&
           CompareStringOrdinal(listPath.c_str(), static_cast<int>(length), folder, static_cast<int>(length),
                                TRUE) == CSTR_EQUAL &&
           iris::IsGeneratedName(std::wstring_view(listPath).substr(length), L"Iris-", L".txt");
}

bool ReadPathList(const std::wstring& listPath, std::vector<std::wstring>& paths) {
    const DWORD flags = IsOwnList(listPath) ? FILE_FLAG_DELETE_ON_CLOSE : FILE_ATTRIBUTE_NORMAL;
    const HANDLE file = CreateFileW(listPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, flags, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart <= (64 << 20) && size.QuadPart % 2 == 0;
    std::wstring content;
    if (ok) {
        content.resize(static_cast<size_t>(size.QuadPart / 2));
        DWORD read = 0;
        ok = ReadFile(file, content.data(), static_cast<DWORD>(size.QuadPart), &read, nullptr) &&
             read == size.QuadPart;
    }
    CloseHandle(file);
    if (!ok) return false;

    size_t start = 0;
    while (start < content.size()) {
        size_t end = content.find(L'\n', start);
        if (end == std::wstring::npos) end = content.size();
        std::wstring line = content.substr(start, end - start);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (!line.empty()) paths.push_back(std::move(line));
        start = end + 1;
    }
    return true;
}

void ReportResults(const std::vector<std::wstring>& paths, const std::vector<iris::FileResult>& results,
                   iris::Format target) {
    size_t converted = 0;
    size_t alreadyInFormat = 0;
    size_t canceled = 0;
    std::vector<size_t> failures;
    std::vector<size_t> warnings;
    for (size_t i = 0; i < results.size(); ++i) {
        switch (results[i].outcome) {
            case iris::Outcome::Converted:
                ++converted;
                if (FAILED(results[i].warning)) warnings.push_back(i);
                break;
            case iris::Outcome::AlreadyInFormat: ++alreadyInFormat; break;
            case iris::Outcome::Failed: failures.push_back(i); break;
            case iris::Outcome::Canceled: ++canceled; break;
        }
    }
    // The user stopped the batch and saw where it was; nothing more to say.
    if (canceled > 0) return;

    const std::wstring label = iris::FormatLabel(target);
    if (failures.empty() && warnings.empty()) {
        // Success is visible in Explorer itself. Only explain why nothing happened.
        if (converted > 0 || alreadyInFormat == 0) return;
        const std::wstring message = paths.size() == 1
                                         ? FileName(paths[0]) + L" is already a " + label + L" file."
                                         : L"All selected files are already " + label + L" files.";
        iris::ShowNotification(L"Nothing to convert", message);
        return;
    }

    if (paths.size() == 1) {
        if (failures.empty()) {
            iris::ShowNotification(L"Converted " + FileName(paths[0]) + L" without sound",
                                   iris::DescribeError(results[0].warning));
            return;
        }
        iris::ShowNotification(L"Could not convert " + FileName(paths[0]),
                               iris::DescribeError(results[0].error));
        return;
    }

    const std::wstring title = L"Converted " + std::to_wstring(converted) + L" of " +
                               std::to_wstring(paths.size()) + L" files to " + label;
    std::wstring message;
    for (size_t i = 0; i < failures.size() && i < kMaxListedFailures; ++i) {
        if (!message.empty()) message += L'\n';
        message += FileName(paths[failures[i]]) + L": " + iris::DescribeError(results[failures[i]].error);
    }
    if (failures.size() > kMaxListedFailures) {
        message += L"\nand " + std::to_wstring(failures.size() - kMaxListedFailures) + L" more failed.";
    }
    size_t listed = std::min(failures.size(), kMaxListedFailures);
    for (size_t i = 0; i < warnings.size(); ++i, ++listed) {
        if (!message.empty()) message += L'\n';
        if (listed >= kMaxListedFailures) {
            message += L"and " + std::to_wstring(warnings.size() - i) + L" converted without sound.";
            break;
        }
        message += FileName(paths[warnings[i]]) + L": converted without sound. " +
                   iris::DescribeError(results[warnings[i]].warning);
    }
    iris::ShowNotification(title, message);
}

int Run(int argc, wchar_t** argv) {
    iris::Format target{};
    if (argc < 4 || lstrcmpiW(argv[1], L"convert") != 0 || !iris::ParseFormatId(argv[2], target)) {
        return kExitUsage;
    }

    std::vector<std::wstring> paths;
    if (lstrcmpW(argv[3], L"--list") == 0) {
        if (argc != 5 || !ReadPathList(argv[4], paths)) return kExitUsage;
    } else {
        paths.assign(argv + 3, argv + argc);
    }
    if (paths.empty()) return kExitUsage;

    iris::ProgressState state;
    iris::ConvertOptions options;
    options.cancel = &state.cancel;
    options.progress = [&state](size_t index, double progress) {
        state.index = index;
        state.permille = static_cast<int>(progress * 1000.0);
    };
    // What is reported if memory runs out before the batch can even start.
    std::vector<iris::FileResult> results(paths.size(), {iris::Outcome::Failed, E_OUTOFMEMORY, {}});
    iris::RunWithProgress(std::wstring(L"Converting to ") + iris::FormatLabel(target), paths, state,
                          [&] {
                              try {
                                  results = iris::ConvertFiles(paths, target, options);
                              } catch (const std::bad_alloc&) {
                              }
                          });

    ReportResults(paths, results, target);
    for (const iris::FileResult& result : results) {
        if (result.outcome == iris::Outcome::Failed || result.outcome == iris::Outcome::Canceled) {
            return kExitFailures;
        }
    }
    return kExitSuccess;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // Keep conversions from competing with the foreground app.
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    HeapSetInformation(nullptr, HeapEnableTerminationOnCorruption, nullptr, 0);

    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(init)) return kExitFailures;

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    const int exitCode = argv ? Run(argc, argv) : kExitUsage;
    LocalFree(argv);
    CoUninitialize();
    return exitCode;
}
