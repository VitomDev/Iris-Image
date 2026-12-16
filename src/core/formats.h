#pragma once

#include <string_view>

namespace iris {

enum class Format { Png, Jpeg, WebP, Bmp, Gif, Tiff, Ico, Mp4, M4a, Mp3, Wav };

inline constexpr Format kAllFormats[] = {
    Format::Png, Format::Jpeg, Format::WebP, Format::Bmp, Format::Gif, Format::Tiff,
    Format::Ico, Format::Mp4,  Format::M4a,  Format::Mp3, Format::Wav,
};

// What a source file holds, judged by its extension.
enum class SourceKind { Unknown, Image, Video, Audio };

// Menu label, e.g. "JPG".
const wchar_t* FormatLabel(Format format);

// Extension used for new files, including the dot, e.g. ".jpg".
const wchar_t* FormatExtension(Format format);

// Command-line name, e.g. "jpg".
const wchar_t* FormatId(Format format);

// Accepts the command-line names (case-insensitive) plus "jpeg" and "tif".
bool ParseFormatId(std::wstring_view id, Format& format);

// Maps a file extension (with or without the dot) to a format. Accepts the
// usual aliases (.jpeg, .jpe, .jfif, .tif, .m4v).
bool FormatFromExtension(std::wstring_view extension, Format& format);

// Classifies a file by its extension (with or without the dot).
SourceKind KindFromExtension(std::wstring_view extension);

// True for the formats written by Media Foundation (video and audio).
bool IsMediaFormat(Format format);

// True when a source of this kind can be converted to the format: images to
// image formats, videos to MP4, GIF and audio, audio files to audio formats.
bool CanConvert(SourceKind kind, Format format);

// Returns the extension of a path including the dot, or an empty view.
std::wstring_view PathExtension(std::wstring_view path);

}  // namespace iris
