#pragma once

#include <windows.h>

#include <string>

namespace iris {

// Iris-specific failures, reported alongside regular Win32 and WIC HRESULTs.
inline constexpr HRESULT kErrorImageTooLarge = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0201);
inline constexpr HRESULT kErrorTooLargeForWebP = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0202);
inline constexpr HRESULT kErrorCorruptImage = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0203);
inline constexpr HRESULT kErrorNoFreeName = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0204);
inline constexpr HRESULT kErrorWrongKind = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0205);
inline constexpr HRESULT kErrorNoVideo = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0206);
inline constexpr HRESULT kErrorNoAudio = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0207);
inline constexpr HRESULT kErrorTooLongForGif = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0208);
inline constexpr HRESULT kErrorTooLargeForWav = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0209);
inline constexpr HRESULT kErrorEditedVideo = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x020A);
inline constexpr HRESULT kErrorUnreadableAudio = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x020B);
inline constexpr HRESULT kErrorStalled = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x020C);
inline constexpr HRESULT kErrorCanceled = HRESULT_FROM_WIN32(ERROR_CANCELLED);

// Short, user-facing description of a conversion failure.
std::wstring DescribeError(HRESULT hr);

}  // namespace iris
