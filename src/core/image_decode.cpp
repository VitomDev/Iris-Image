// Decoding: Windows Imaging Component for every format except WebP, which is
// decoded with libwebp because WIC only reads WebP when an optional Store codec
// is installed.

#include <shlwapi.h>
#include <propvarutil.h>
#include <webp/decode.h>
#include <webp/demux.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "errors.h"
#include "image.h"
#include "output_file.h"

using Microsoft::WRL::ComPtr;

namespace iris {
namespace {

// Limits for untrusted input: 2^28 pixels is 1 GiB as 32-bit BGRA.
constexpr UINT64 kMaxPixels = 1ull << 28;
constexpr UINT kMaxDimension = 65535;
constexpr UINT64 kMaxWebPFileSize = 256ull << 20;

HRESULT CheckDimensions(UINT width, UINT height) {
    if (width == 0 || height == 0) return kErrorCorruptImage;
    if (width > kMaxDimension || height > kMaxDimension) return kErrorImageTooLarge;
    if (static_cast<UINT64>(width) * height > kMaxPixels) return kErrorImageTooLarge;
    return S_OK;
}

bool IsRgbProfile(const std::vector<BYTE>& profile) {
    // ICC header: the data color space signature is at offset 16.
    return profile.size() >= 128 && std::memcmp(profile.data() + 16, "RGB ", 4) == 0;
}

void SanitizeResolution(double& dpi) {
    if (!std::isfinite(dpi) || dpi < 1.0 || dpi > 100000.0) dpi = 96.0;
}

bool PixelFormatHasAlpha(IWICImagingFactory* factory, REFWICPixelFormatGUID format) {
    ComPtr<IWICComponentInfo> info;
    ComPtr<IWICPixelFormatInfo2> pixelInfo;
    BOOL transparency = FALSE;
    if (SUCCEEDED(factory->CreateComponentInfo(format, &info)) &&
        SUCCEEDED(info.As(&pixelInfo))) {
        pixelInfo->SupportsTransparency(&transparency);
    }
    return transparency != FALSE;
}

// Indexed images (GIF, PNG) keep their transparency in the palette. WIC also
// reads grayscale PNG files with a transparent shade as indexed.
bool PaletteHasAlpha(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame) {
    ComPtr<IWICPalette> palette;
    BOOL alpha = FALSE;
    return SUCCEEDED(factory->CreatePalette(&palette)) && SUCCEEDED(frame->CopyPalette(palette.Get())) &&
           SUCCEEDED(palette->HasAlpha(&alpha)) && alpha;
}

std::vector<BYTE> ReadRgbProfile(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame) {
    UINT count = 0;
    if (FAILED(frame->GetColorContexts(0, nullptr, &count)) || count == 0) return {};

    std::vector<ComPtr<IWICColorContext>> contexts(count);
    std::vector<IWICColorContext*> raw(count);
    for (UINT i = 0; i < count; ++i) {
        if (FAILED(factory->CreateColorContext(&contexts[i]))) return {};
        raw[i] = contexts[i].Get();
    }
    if (FAILED(frame->GetColorContexts(count, raw.data(), &count))) return {};

    for (UINT i = 0; i < count; ++i) {
        WICColorContextType type{};
        UINT size = 0;
        if (FAILED(raw[i]->GetType(&type)) || type != WICColorContextProfile) continue;
        if (FAILED(raw[i]->GetProfileBytes(0, nullptr, &size)) || size == 0) continue;
        std::vector<BYTE> profile(size);
        if (FAILED(raw[i]->GetProfileBytes(size, profile.data(), &size))) continue;
        if (IsRgbProfile(profile)) return profile;
    }
    return {};
}

// Orientation (1-8) in a block of EXIF data, which is a small TIFF file. WIC finds
// it by itself in JPEG and TIFF files, but not in PNG, and WebP does not go
// through WIC.
UINT OrientationFromExif(const BYTE* data, size_t size) {
    constexpr BYTE kPrefix[] = {'E', 'x', 'i', 'f', 0, 0};  // Only some programs write it.
    if (size >= sizeof(kPrefix) && std::memcmp(data, kPrefix, sizeof(kPrefix)) == 0) {
        data += sizeof(kPrefix);
        size -= sizeof(kPrefix);
    }
    if (size < 8 || (std::memcmp(data, "II", 2) != 0 && std::memcmp(data, "MM", 2) != 0)) return 1;
    const bool bigEndian = data[0] == 'M';
    const auto get16 = [&](size_t at) -> UINT {
        return bigEndian ? data[at] << 8 | data[at + 1] : data[at + 1] << 8 | data[at];
    };
    const auto get32 = [&](size_t at) -> size_t {
        return bigEndian ? static_cast<size_t>(get16(at)) << 16 | get16(at + 2)
                         : static_cast<size_t>(get16(at + 2)) << 16 | get16(at);
    };
    const size_t directory = get32(4);
    if (get16(2) != 42 || directory > size - 2) return 1;
    const UINT count = get16(directory);
    for (size_t i = 0, at = directory + 2; i < count && at + 12 <= size; ++i, at += 12) {
        if (get16(at) != 274 || get16(at + 2) != 3) continue;  // Orientation, as a 16-bit number.
        const UINT orientation = get16(at + 8);
        return orientation >= 1 && orientation <= 8 ? orientation : 1;
    }
    return 1;
}

// Orientation in the eXIf chunk of a PNG file, 1 for anything else. Leaves the
// stream at the beginning.
UINT ReadPngOrientation(IStream* stream) {
    constexpr BYTE kSignature[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    constexpr ULONG kMaxExifSize = 1 << 20;
    BYTE header[8] = {};
    ULONG read = 0;
    UINT orientation = 1;
    if (SUCCEEDED(stream->Read(header, sizeof(header), &read)) && read == sizeof(header) &&
        std::memcmp(header, kSignature, sizeof(kSignature)) == 0) {
        while (SUCCEEDED(stream->Read(header, sizeof(header), &read)) && read == sizeof(header)) {
            const ULONG size = static_cast<ULONG>(header[0]) << 24 | header[1] << 16 | header[2] << 8 | header[3];
            if (std::memcmp(header + 4, "IEND", 4) == 0) break;
            if (std::memcmp(header + 4, "eXIf", 4) == 0) {
                std::vector<BYTE> exif(std::min(size, kMaxExifSize));
                if (SUCCEEDED(stream->Read(exif.data(), static_cast<ULONG>(exif.size()), &read))) {
                    orientation = OrientationFromExif(exif.data(), read);
                }
                break;
            }
            LARGE_INTEGER next;
            next.QuadPart = static_cast<LONGLONG>(size) + 4;  // The data and its checksum.
            if (FAILED(stream->Seek(next, STREAM_SEEK_CUR, nullptr))) break;
        }
    }
    stream->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr);
    return orientation;
}

// EXIF orientation (1-8) as stored in JPEG and TIFF files.
UINT ReadOrientation(IWICBitmapFrameDecode* frame) {
    ComPtr<IWICMetadataQueryReader> reader;
    if (FAILED(frame->GetMetadataQueryReader(&reader))) return 1;
    PROPVARIANT value;
    PropVariantInit(&value);
    UINT orientation = 1;
    if (SUCCEEDED(reader->GetMetadataByName(L"System.Photo.Orientation", &value)) &&
        value.vt == VT_UI2 && value.uiVal >= 1 && value.uiVal <= 8) {
        orientation = value.uiVal;
    }
    PropVariantClear(&value);
    return orientation;
}

// Rotations are clockwise and WIC applies the flip before the rotation.
WICBitmapTransformOptions OrientationTransform(UINT orientation) {
    switch (orientation) {
        case 2: return WICBitmapTransformFlipHorizontal;
        case 3: return WICBitmapTransformRotate180;
        case 4: return WICBitmapTransformFlipVertical;
        case 5: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipVertical);
        case 6: return WICBitmapTransformRotate90;
        case 7: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
        case 8: return WICBitmapTransformRotate270;
        default: return WICBitmapTransformRotate0;
    }
}

// Turns the decoded pixels upright.
HRESULT ApplyOrientation(IWICImagingFactory* factory, IWICBitmap* decoded, UINT orientation, Image& image) {
    const WICBitmapTransformOptions transform = OrientationTransform(orientation);
    ComPtr<IWICBitmapFlipRotator> rotator;
    HRESULT hr = factory->CreateBitmapFlipRotator(&rotator);
    if (SUCCEEDED(hr)) hr = rotator->Initialize(decoded, transform);
    if (FAILED(hr)) return hr;
    image.pixels = rotator;
    // Rotate90 and Rotate270 both set this bit; they swap the axes.
    if (transform & WICBitmapTransformRotate90) std::swap(image.dpiX, image.dpiY);
    return S_OK;
}

HRESULT ReadWholeStream(IStream* stream, std::vector<BYTE>& data) {
    STATSTG stat{};
    HRESULT hr = stream->Stat(&stat, STATFLAG_NONAME);
    if (FAILED(hr)) return hr;
    if (stat.cbSize.QuadPart > kMaxWebPFileSize) return kErrorImageTooLarge;

    data.resize(static_cast<size_t>(stat.cbSize.QuadPart));
    ULONG total = 0;
    while (total < data.size()) {
        ULONG read = 0;
        hr = stream->Read(data.data() + total, static_cast<ULONG>(data.size() - total), &read);
        if (FAILED(hr)) return hr;
        if (read == 0) return kErrorCorruptImage;
        total += read;
    }
    return S_OK;
}

HRESULT DecodeWebP(IWICImagingFactory* factory, IStream* stream, Image& image) {
    std::vector<BYTE> data;
    HRESULT hr = ReadWholeStream(stream, data);
    if (FAILED(hr)) return hr;

    const WebPData webpData{data.data(), data.size()};
    WebPDemuxer* demux = WebPDemux(&webpData);
    if (!demux) return kErrorCorruptImage;

    const UINT canvasWidth = WebPDemuxGetI(demux, WEBP_FF_CANVAS_WIDTH);
    const UINT canvasHeight = WebPDemuxGetI(demux, WEBP_FF_CANVAS_HEIGHT);
    const uint32_t flags = WebPDemuxGetI(demux, WEBP_FF_FORMAT_FLAGS);
    WebPIterator frame{};
    ComPtr<IWICBitmap> bitmap;
    hr = CheckDimensions(canvasWidth, canvasHeight);
    if (SUCCEEDED(hr) && !WebPDemuxGetFrame(demux, 1, &frame)) hr = kErrorCorruptImage;
    if (SUCCEEDED(hr) && (frame.x_offset + frame.width > static_cast<int>(canvasWidth) ||
                          frame.y_offset + frame.height > static_cast<int>(canvasHeight))) {
        hr = kErrorCorruptImage;
    }
    if (SUCCEEDED(hr)) {
        hr = factory->CreateBitmap(canvasWidth, canvasHeight, GUID_WICPixelFormat32bppBGRA,
                                   WICBitmapCacheOnLoad, &bitmap);
    }
    if (SUCCEEDED(hr)) {
        // Decode straight into the bitmap memory. An animation frame can be smaller
        // than the canvas, in which case the rest stays transparent.
        const WICRect all{0, 0, static_cast<INT>(canvasWidth), static_cast<INT>(canvasHeight)};
        ComPtr<IWICBitmapLock> lock;
        UINT stride = 0;
        UINT size = 0;
        BYTE* pixels = nullptr;
        hr = bitmap->Lock(&all, WICBitmapLockWrite, &lock);
        if (SUCCEEDED(hr)) hr = lock->GetStride(&stride);
        if (SUCCEEDED(hr)) hr = lock->GetDataPointer(&size, &pixels);
        if (SUCCEEDED(hr)) {
            std::memset(pixels, 0, size);
            const size_t offset = static_cast<size_t>(frame.y_offset) * stride + frame.x_offset * 4u;
            if (!WebPDecodeBGRAInto(frame.fragment.bytes, frame.fragment.size, pixels + offset,
                                    size - offset, static_cast<int>(stride))) {
                hr = kErrorCorruptImage;
            }
        }
    }
    if (SUCCEEDED(hr) && (flags & ICCP_FLAG)) {
        WebPChunkIterator chunk{};
        if (WebPDemuxGetChunk(demux, "ICCP", 1, &chunk)) {
            std::vector<BYTE> profile(chunk.chunk.bytes, chunk.chunk.bytes + chunk.chunk.size);
            if (IsRgbProfile(profile)) image.rgbProfile = std::move(profile);
            WebPDemuxReleaseChunkIterator(&chunk);
        }
    }
    if (SUCCEEDED(hr)) {
        image.hasAlpha = frame.has_alpha || (flags & ANIMATION_FLAG) != 0;
        image.container = GUID_ContainerFormatWebp;
        image.pixels = bitmap;
    }
    if (SUCCEEDED(hr) && (flags & EXIF_FLAG)) {
        WebPChunkIterator chunk{};
        if (WebPDemuxGetChunk(demux, "EXIF", 1, &chunk)) {
            const UINT orientation = OrientationFromExif(chunk.chunk.bytes, chunk.chunk.size);
            if (orientation != 1) hr = ApplyOrientation(factory, bitmap.Get(), orientation, image);
            WebPDemuxReleaseChunkIterator(&chunk);
        }
    }
    if (frame.fragment.bytes) WebPDemuxReleaseIterator(&frame);
    WebPDemuxDelete(demux);
    return hr;
}

// Icons hold several sizes of the same picture; use the largest one.
UINT LargestFrame(IWICBitmapDecoder* decoder) {
    UINT count = 0;
    decoder->GetFrameCount(&count);
    UINT best = 0;
    UINT64 bestArea = 0;
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IWICBitmapFrameDecode> frame;
        UINT width = 0;
        UINT height = 0;
        if (FAILED(decoder->GetFrame(i, &frame)) || FAILED(frame->GetSize(&width, &height))) continue;
        const UINT64 area = static_cast<UINT64>(width) * height;
        if (area > bestArea) {
            bestArea = area;
            best = i;
        }
    }
    return best;
}

UINT ReadUInt16(IWICMetadataQueryReader* reader, const wchar_t* name) {
    PROPVARIANT value;
    PropVariantInit(&value);
    UINT number = 0;
    if (SUCCEEDED(reader->GetMetadataByName(name, &value)) && value.vt == VT_UI2) number = value.uiVal;
    PropVariantClear(&value);
    return number;
}

// The first frame of a GIF may cover only part of the picture. Places it on the
// full canvas, transparent where the frame does not reach, as browsers do.
HRESULT PlaceOnGifCanvas(IWICImagingFactory* factory, IWICBitmapDecoder* decoder, IWICBitmapFrameDecode* frame,
                         Image& image) {
    ComPtr<IWICMetadataQueryReader> screen;
    ComPtr<IWICMetadataQueryReader> descriptor;
    UINT width = 0;
    UINT height = 0;
    HRESULT hr = frame->GetSize(&width, &height);
    if (FAILED(hr)) return hr;
    if (FAILED(decoder->GetMetadataQueryReader(&screen)) || FAILED(frame->GetMetadataQueryReader(&descriptor))) {
        return S_OK;
    }
    const UINT left = ReadUInt16(descriptor.Get(), L"/imgdesc/Left");
    const UINT top = ReadUInt16(descriptor.Get(), L"/imgdesc/Top");
    // Some files announce a canvas smaller than the frame; it grows to hold it.
    const UINT canvasWidth = std::max(ReadUInt16(screen.Get(), L"/logscrdesc/Width"), left + width);
    const UINT canvasHeight = std::max(ReadUInt16(screen.Get(), L"/logscrdesc/Height"), top + height);
    if (canvasWidth == width && canvasHeight == height) return S_OK;
    if (FAILED(CheckDimensions(canvasWidth, canvasHeight))) return S_OK;  // A nonsense canvas: keep the frame.

    ComPtr<IWICFormatConverter> converter;
    ComPtr<IWICBitmap> canvas;
    hr = factory->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr)) {
        hr = converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom);
    }
    if (SUCCEEDED(hr)) {
        hr = factory->CreateBitmap(canvasWidth, canvasHeight, GUID_WICPixelFormat32bppBGRA, WICBitmapCacheOnLoad,
                                   &canvas);
    }
    if (FAILED(hr)) return hr;
    {
        const WICRect all{0, 0, static_cast<INT>(canvasWidth), static_cast<INT>(canvasHeight)};
        ComPtr<IWICBitmapLock> lock;
        UINT stride = 0;
        UINT size = 0;
        BYTE* pixels = nullptr;
        hr = canvas->Lock(&all, WICBitmapLockWrite, &lock);
        if (SUCCEEDED(hr)) hr = lock->GetStride(&stride);
        if (SUCCEEDED(hr)) hr = lock->GetDataPointer(&size, &pixels);
        if (SUCCEEDED(hr)) {
            std::memset(pixels, 0, size);
            const UINT offset = top * stride + left * 4;
            hr = converter->CopyPixels(nullptr, stride, size - offset, pixels + offset);
        }
    }
    if (FAILED(hr)) return hr;
    image.pixels = canvas;
    image.hasAlpha = true;
    return S_OK;
}

HRESULT DecodeWithWic(IWICImagingFactory* factory, IStream* stream, Image& image) {
    const UINT pngOrientation = ReadPngOrientation(stream);
    ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) return hr;
    hr = decoder->GetContainerFormat(&image.container);
    if (FAILED(hr)) return hr;

    // Multi-frame files (animated GIF, multi-page TIFF) contribute their first frame.
    const UINT frameIndex = image.container == GUID_ContainerFormatIco ? LargestFrame(decoder.Get()) : 0;
    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(frameIndex, &frame);
    if (FAILED(hr)) return hr;

    UINT width = 0;
    UINT height = 0;
    WICPixelFormatGUID pixelFormat{};
    hr = frame->GetSize(&width, &height);
    if (SUCCEEDED(hr)) hr = CheckDimensions(width, height);
    if (SUCCEEDED(hr)) hr = frame->GetPixelFormat(&pixelFormat);
    if (FAILED(hr)) return hr;

    if (FAILED(frame->GetResolution(&image.dpiX, &image.dpiY))) image.dpiX = image.dpiY = 96.0;
    SanitizeResolution(image.dpiX);
    SanitizeResolution(image.dpiY);
    image.hasAlpha = PixelFormatHasAlpha(factory, pixelFormat) || PaletteHasAlpha(factory, frame.Get());
    image.rgbProfile = ReadRgbProfile(factory, frame.Get());

    const UINT orientation = pngOrientation != 1 ? pngOrientation : ReadOrientation(frame.Get());
    if (orientation == 1) {
        image.pixels = frame;
        if (image.container != GUID_ContainerFormatGif) return S_OK;
        return PlaceOnGifCanvas(factory, decoder.Get(), frame.Get(), image);
    }
    // Encoders pull a few rows at a time and rotated rows are columns of the file,
    // so without a decoded copy the codec would start over again and again.
    ComPtr<IWICBitmap> decoded;
    hr = factory->CreateBitmapFromSource(frame.Get(), WICBitmapCacheOnLoad, &decoded);
    return SUCCEEDED(hr) ? ApplyOrientation(factory, decoded.Get(), orientation, image) : hr;
}

}  // namespace

HRESULT DecodeImage(IWICImagingFactory* factory, const std::wstring& path, Image& image) {
    ComPtr<IStream> stream;
    HRESULT hr = SHCreateStreamOnFileEx(ToApiPath(path).c_str(), STGM_READ | STGM_SHARE_DENY_WRITE,
                                        FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &stream);
    if (FAILED(hr)) return hr;

    BYTE header[12] = {};
    ULONG read = 0;
    hr = stream->Read(header, sizeof(header), &read);
    if (FAILED(hr)) return hr;
    const LARGE_INTEGER start{};
    hr = stream->Seek(start, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return hr;

    const bool isWebP = read == sizeof(header) && std::memcmp(header, "RIFF", 4) == 0 &&
                        std::memcmp(header + 8, "WEBP", 4) == 0;
    return isWebP ? DecodeWebP(factory, stream.Get(), image) : DecodeWithWic(factory, stream.Get(), image);
}

bool IsInFormat(const Image& image, Format format) {
    switch (format) {
        case Format::Png: return image.container == GUID_ContainerFormatPng;
        case Format::Jpeg: return image.container == GUID_ContainerFormatJpeg;
        case Format::WebP: return image.container == GUID_ContainerFormatWebp;
        case Format::Bmp: return image.container == GUID_ContainerFormatBmp;
        case Format::Gif: return image.container == GUID_ContainerFormatGif;
        case Format::Tiff: return image.container == GUID_ContainerFormatTiff;
        case Format::Ico: return image.container == GUID_ContainerFormatIco;
    }
    return false;
}

}  // namespace iris
