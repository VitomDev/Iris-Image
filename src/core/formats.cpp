#include "formats.h"

#include <windows.h>

namespace iris {
namespace {

struct FormatInfo {
    Format format;
    const wchar_t* label;
    const wchar_t* extension;
    const wchar_t* id;
};

constexpr FormatInfo kFormats[] = {
    {Format::Png, L"PNG", L".png", L"png"},
    {Format::Jpeg, L"JPG", L".jpg", L"jpg"},
    {Format::WebP, L"WebP", L".webp", L"webp"},
    {Format::Bmp, L"BMP", L".bmp", L"bmp"},
    {Format::Gif, L"GIF", L".gif", L"gif"},
    {Format::Tiff, L"TIFF", L".tiff", L"tiff"},
    {Format::Ico, L"ICO", L".ico", L"ico"},
    {Format::Mp4, L"MP4", L".mp4", L"mp4"},
    {Format::M4a, L"M4A", L".m4a", L"m4a"},
    {Format::Mp3, L"MP3", L".mp3", L"mp3"},
    {Format::Wav, L"WAV", L".wav", L"wav"},
};

struct Alias {
    const wchar_t* name;
    Format format;
};

constexpr Alias kExtensionAliases[] = {
    {L"png", Format::Png},   {L"jpg", Format::Jpeg},  {L"jpeg", Format::Jpeg},
    {L"jpe", Format::Jpeg},  {L"jfif", Format::Jpeg}, {L"webp", Format::WebP},
    {L"bmp", Format::Bmp},   {L"dib", Format::Bmp},   {L"gif", Format::Gif},
    {L"tif", Format::Tiff},  {L"tiff", Format::Tiff}, {L"ico", Format::Ico},
    {L"mp4", Format::Mp4},   {L"m4v", Format::Mp4},   {L"m4a", Format::M4a},
    {L"mp3", Format::Mp3},   {L"wav", Format::Wav},
};

struct KindAlias {
    const wchar_t* name;
    SourceKind kind;
};

// Containers Windows reads out of the box. Codecs inside them may still need
// an extension from the Microsoft Store (HEVC, VP9, AV1), which is reported then.
constexpr KindAlias kKindAliases[] = {
    {L"mp4", SourceKind::Video},  {L"m4v", SourceKind::Video},  {L"mov", SourceKind::Video},
    {L"avi", SourceKind::Video},  {L"wmv", SourceKind::Video},  {L"mkv", SourceKind::Video},
    {L"webm", SourceKind::Video}, {L"3gp", SourceKind::Video},  {L"mts", SourceKind::Video},
    {L"m2ts", SourceKind::Video}, {L"mp3", SourceKind::Audio},  {L"m4a", SourceKind::Audio},
    {L"aac", SourceKind::Audio},  {L"wav", SourceKind::Audio},  {L"wma", SourceKind::Audio},
    {L"flac", SourceKind::Audio},
};

const FormatInfo& Info(Format format) {
    for (const FormatInfo& info : kFormats) {
        if (info.format == format) return info;
    }
    return kFormats[0];
}

bool EqualsIgnoreCase(std::wstring_view a, const wchar_t* b) {
    const int length = static_cast<int>(a.size());
    return CompareStringOrdinal(a.data(), length, b, -1, TRUE) == CSTR_EQUAL;
}

}  // namespace

const wchar_t* FormatLabel(Format format) { return Info(format).label; }
const wchar_t* FormatExtension(Format format) { return Info(format).extension; }
const wchar_t* FormatId(Format format) { return Info(format).id; }

bool ParseFormatId(std::wstring_view id, Format& format) {
    return FormatFromExtension(id, format);
}

bool FormatFromExtension(std::wstring_view extension, Format& format) {
    if (!extension.empty() && extension.front() == L'.') extension.remove_prefix(1);
    for (const Alias& alias : kExtensionAliases) {
        if (EqualsIgnoreCase(extension, alias.name)) {
            format = alias.format;
            return true;
        }
    }
    return false;
}

SourceKind KindFromExtension(std::wstring_view extension) {
    if (!extension.empty() && extension.front() == L'.') extension.remove_prefix(1);
    for (const KindAlias& alias : kKindAliases) {
        if (EqualsIgnoreCase(extension, alias.name)) return alias.kind;
    }
    Format format{};
    return FormatFromExtension(extension, format) ? SourceKind::Image : SourceKind::Unknown;
}

bool IsMediaFormat(Format format) {
    return format == Format::Mp4 || format == Format::M4a || format == Format::Mp3 || format == Format::Wav;
}

bool CanConvert(SourceKind kind, Format format) {
    switch (kind) {
        case SourceKind::Image: return !IsMediaFormat(format);
        case SourceKind::Video: return IsMediaFormat(format) || format == Format::Gif;
        case SourceKind::Audio: return IsMediaFormat(format) && format != Format::Mp4;
        case SourceKind::Unknown: return false;
    }
    return false;
}

std::wstring_view PathExtension(std::wstring_view path) {
    const size_t separator = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) return {};
    if (separator != std::wstring_view::npos && dot < separator) return {};
    return path.substr(dot);
}

}  // namespace iris
