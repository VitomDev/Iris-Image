// Iris tests. A tiny self-contained runner: no test framework to download.
//
//   IrisTests.exe [path\to\Iris.exe]
//
// With the worker path, the end-to-end tests also run the real executable.

#include <windows.h>
#include <objbase.h>
#include <aclapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <sddl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <webp/encode.h>
#include <webp/mux.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/container.h"
#include "core/converter.h"
#include "core/errors.h"
#include "core/formats.h"
#include "core/image.h"
#include "core/media.h"
#include "core/output_file.h"

using Microsoft::WRL::ComPtr;
using iris::Format;
using iris::Outcome;

namespace {

// --- Runner ----------------------------------------------------------------

struct TestCase {
    const char* name;
    void (*body)();
};

std::vector<TestCase>& Registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, void (*body)()) { Registry().push_back({name, body}); }
};

struct Failure {
    std::string message;
};

#define TEST(name)                                         \
    void name();                                           \
    const Registrar name##_registrar(#name, name);         \
    void name()

#define CHECK(condition)                                                                       \
    do {                                                                                       \
        if (!(condition)) throw Failure{std::string(__FILE__ ":") + std::to_string(__LINE__) + \
                                        ": CHECK(" #condition ") failed"};                     \
    } while (0)

#define CHECK_HR(expression)                                                                  \
    do {                                                                                      \
        const HRESULT check_hr_ = (expression);                                               \
        if (FAILED(check_hr_)) {                                                              \
            char check_buffer_[32];                                                           \
            std::snprintf(check_buffer_, sizeof(check_buffer_), "0x%08X", unsigned(check_hr_)); \
            throw Failure{std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #expression \
                          " returned " + check_buffer_};                                      \
        }                                                                                     \
    } while (0)

std::wstring g_worker;
std::atomic<size_t> g_largestAllocation{SIZE_MAX};  // Larger ones fail, as if memory had run out.

// --- Helpers ---------------------------------------------------------------

ComPtr<IWICImagingFactory> Factory() {
    ComPtr<IWICImagingFactory> factory;
    CHECK_HR(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
    return factory;
}

struct Bgra {
    BYTE b, g, r, a;
};

struct Pixels {
    UINT width = 0;
    UINT height = 0;
    GUID container{};
    std::vector<Bgra> data;
    Bgra At(UINT x, UINT y) const { return data[static_cast<size_t>(y) * width + x]; }
};

bool Near(Bgra p, Bgra q, int tolerance = 12) {
    return std::abs(p.b - q.b) <= tolerance && std::abs(p.g - q.g) <= tolerance &&
           std::abs(p.r - q.r) <= tolerance && std::abs(p.a - q.a) <= tolerance;
}

constexpr Bgra kRed{0, 0, 255, 255};
constexpr Bgra kGreen{0, 255, 0, 255};
constexpr Bgra kBlue{255, 0, 0, 255};
constexpr Bgra kYellow{0, 255, 255, 255};
constexpr Bgra kWhite{255, 255, 255, 255};
constexpr Bgra kClear{0, 0, 0, 0};

class TempDir {
public:
    TempDir() {
        wchar_t base[MAX_PATH];
        GetTempPathW(MAX_PATH, base);
        path_ = std::wstring(base) + L"IrisTests-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                std::to_wstring(counter_++);
        CreateDirectoryW(path_.c_str(), nullptr);
    }
    ~TempDir() { RemoveTree(iris::ToApiPath(path_)); }
    std::wstring operator/(const std::wstring& name) const { return path_ + L"\\" + name; }
    const std::wstring& path() const { return path_; }

    std::vector<std::wstring> Files() const {
        std::vector<std::wstring> names;
        WIN32_FIND_DATAW data;
        const HANDLE find = FindFirstFileW(iris::ToApiPath(path_ + L"\\*").c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) return names;
        do {
            if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) names.push_back(data.cFileName);
        } while (FindNextFileW(find, &data));
        FindClose(find);
        return names;
    }

private:
    static void RemoveTree(const std::wstring& path) {
        WIN32_FIND_DATAW data;
        const HANDLE find = FindFirstFileW((path + L"\\*").c_str(), &data);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                const std::wstring name = data.cFileName;
                if (name == L"." || name == L"..") continue;
                const std::wstring child = path + L"\\" + name;
                if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    RemoveTree(child);
                } else {
                    SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
                    DeleteFileW(child.c_str());
                }
            } while (FindNextFileW(find, &data));
            FindClose(find);
        }
        RemoveDirectoryW(path.c_str());
    }

    std::wstring path_;
    static inline std::atomic<int> counter_{0};
};

ComPtr<IWICBitmap> MakeBitmap(UINT width, UINT height, const std::function<Bgra(UINT, UINT)>& color) {
    std::vector<Bgra> data(static_cast<size_t>(width) * height);
    for (UINT y = 0; y < height; ++y) {
        for (UINT x = 0; x < width; ++x) data[static_cast<size_t>(y) * width + x] = color(x, y);
    }
    ComPtr<IWICBitmap> bitmap;
    CHECK_HR(Factory()->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGRA, width * 4,
                                               static_cast<UINT>(data.size() * 4),
                                               reinterpret_cast<BYTE*>(data.data()), &bitmap));
    return bitmap;
}

// Four solid quadrants: red, green / blue, yellow. Easy to track through rotations.
ComPtr<IWICBitmap> Quadrants(UINT width, UINT height, bool transparentCorner = false) {
    return MakeBitmap(width, height, [=](UINT x, UINT y) {
        const bool right = x >= width / 2;
        const bool bottom = y >= height / 2;
        if (transparentCorner && right && bottom) return kClear;
        if (!bottom) return right ? kGreen : kRed;
        return right ? kYellow : kBlue;
    });
}

void SaveWithWic(IWICBitmapSource* source, const GUID& container, const std::wstring& path, UINT orientation = 0) {
    ComPtr<IWICImagingFactory> factory = Factory();
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> options;
    UINT width = 0, height = 0;
    CHECK_HR(source->GetSize(&width, &height));
    CHECK_HR(SHCreateStreamOnFileEx(iris::ToApiPath(path).c_str(), STGM_WRITE | STGM_CREATE, FILE_ATTRIBUTE_NORMAL,
                                    TRUE, nullptr, &stream));
    CHECK_HR(factory->CreateEncoder(container, nullptr, &encoder));
    CHECK_HR(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache));
    CHECK_HR(encoder->CreateNewFrame(&frame, &options));
    CHECK_HR(frame->Initialize(options.Get()));
    CHECK_HR(frame->SetSize(width, height));
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    CHECK_HR(frame->SetPixelFormat(&format));
    if (orientation) {
        ComPtr<IWICMetadataQueryWriter> writer;
        CHECK_HR(frame->GetMetadataQueryWriter(&writer));
        PROPVARIANT value;
        PropVariantInit(&value);
        value.vt = VT_UI2;
        value.uiVal = static_cast<USHORT>(orientation);
        CHECK_HR(writer->SetMetadataByName(L"/app1/ifd/{ushort=274}", &value));
    }
    ComPtr<IWICFormatConverter> converter;
    CHECK_HR(factory->CreateFormatConverter(&converter));
    CHECK_HR(converter->Initialize(source, format, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom));
    CHECK_HR(frame->WriteSource(converter.Get(), nullptr));
    CHECK_HR(frame->Commit());
    CHECK_HR(encoder->Commit());
}

void SaveImage(IWICBitmapSource* source, Format format, const std::wstring& path) {
    iris::Image image;
    image.pixels = source;
    image.hasAlpha = true;
    ComPtr<IStream> stream;
    CHECK_HR(SHCreateStreamOnFileEx(iris::ToApiPath(path).c_str(), STGM_WRITE | STGM_CREATE, FILE_ATTRIBUTE_NORMAL,
                                    TRUE, nullptr, &stream));
    CHECK_HR(iris::EncodeImage(Factory().Get(), image, format, stream.Get()));
    CHECK_HR(stream->Commit(STGC_DEFAULT));
}

Pixels Load(const std::wstring& path) {
    ComPtr<IWICImagingFactory> factory = Factory();
    iris::Image image;
    CHECK_HR(iris::DecodeImage(factory.Get(), path, image));
    Pixels pixels;
    pixels.container = image.container;
    CHECK_HR(image.pixels->GetSize(&pixels.width, &pixels.height));
    ComPtr<IWICFormatConverter> converter;
    CHECK_HR(factory->CreateFormatConverter(&converter));
    CHECK_HR(converter->Initialize(image.pixels.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr,
                                   0, WICBitmapPaletteTypeCustom));
    pixels.data.resize(static_cast<size_t>(pixels.width) * pixels.height);
    CHECK_HR(converter->CopyPixels(nullptr, pixels.width * 4, static_cast<UINT>(pixels.data.size() * 4),
                                   reinterpret_cast<BYTE*>(pixels.data.data())));
    return pixels;
}

std::vector<BYTE> ReadBytes(const std::wstring& path) {
    std::vector<BYTE> bytes;
    const HANDLE file = CreateFileW(iris::ToApiPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
    CHECK(file != INVALID_HANDLE_VALUE);
    LARGE_INTEGER size{};
    GetFileSizeEx(file, &size);
    bytes.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    const BOOL ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
    CloseHandle(file);
    CHECK(ok && read == bytes.size());
    return bytes;
}

void WriteBytes(const std::wstring& path, const void* data, size_t size) {
    const HANDLE file = CreateFileW(iris::ToApiPath(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    CHECK(file != INVALID_HANDLE_VALUE);
    DWORD written = 0;
    const BOOL ok = WriteFile(file, data, static_cast<DWORD>(size), &written, nullptr);
    CloseHandle(file);
    CHECK(ok && written == size);
}

bool Exists(const std::wstring& path) {
    return GetFileAttributesW(iris::ToApiPath(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

iris::FileResult Convert(const std::wstring& path, Format format) {
    return iris::ConvertFile(path, format);
}

void CheckQuadrants(const Pixels& p, Bgra topLeft, Bgra topRight, Bgra bottomLeft, Bgra bottomRight,
                    int tolerance = 12) {
    const UINT x0 = p.width / 4, x1 = p.width * 3 / 4, y0 = p.height / 4, y1 = p.height * 3 / 4;
    CHECK(Near(p.At(x0, y0), topLeft, tolerance));
    CHECK(Near(p.At(x1, y0), topRight, tolerance));
    CHECK(Near(p.At(x0, y1), bottomLeft, tolerance));
    CHECK(Near(p.At(x1, y1), bottomRight, tolerance));
}

// Converts a quadrant image saved as `from` into `to` and checks the result.
Pixels RoundTrip(const TempDir& dir, Format from, Format to, bool alpha) {
    const std::wstring source = dir / (std::wstring(L"source") + iris::FormatExtension(from));
    SaveImage(Quadrants(64, 48, alpha).Get(), from, source);
    const iris::FileResult result = Convert(source, to);
    CHECK(result.outcome == Outcome::Converted);
    CHECK(result.outputPath == dir / (std::wstring(L"source") + iris::FormatExtension(to)));
    Pixels pixels = Load(result.outputPath);
    CHECK(pixels.width == 64 && pixels.height == 48);
    return pixels;
}

// --- Conversion tests ------------------------------------------------------

TEST(PngToJpeg) {
    TempDir dir;
    const Pixels p = RoundTrip(dir, Format::Png, Format::Jpeg, false);
    CHECK(p.container == GUID_ContainerFormatJpeg);
    CheckQuadrants(p, kRed, kGreen, kBlue, kYellow, 24);
}

TEST(JpegToPng) {
    TempDir dir;
    const Pixels p = RoundTrip(dir, Format::Jpeg, Format::Png, false);
    CHECK(p.container == GUID_ContainerFormatPng);
    CheckQuadrants(p, kRed, kGreen, kBlue, kYellow, 24);
}

TEST(PngToWebPKeepsAlpha) {
    TempDir dir;
    const Pixels p = RoundTrip(dir, Format::Png, Format::WebP, true);
    CHECK(p.container == GUID_ContainerFormatWebp);
    CheckQuadrants(p, kRed, kGreen, kBlue, kClear, 16);
}

TEST(WebPToPng) {
    TempDir dir;
    const Pixels p = RoundTrip(dir, Format::WebP, Format::Png, true);
    CHECK(p.container == GUID_ContainerFormatPng);
    CheckQuadrants(p, kRed, kGreen, kBlue, kClear, 16);
}

TEST(PngToBmpKeepsAlpha) {
    TempDir dir;
    const Pixels p = RoundTrip(dir, Format::Png, Format::Bmp, true);
    CHECK(p.container == GUID_ContainerFormatBmp);
    CheckQuadrants(p, kRed, kGreen, kBlue, kClear, 0);
}

TEST(TiffEncodeAndDecode) {
    TempDir dir;
    const Pixels tiff = RoundTrip(dir, Format::Png, Format::Tiff, true);
    CHECK(tiff.container == GUID_ContainerFormatTiff);
    CheckQuadrants(tiff, kRed, kGreen, kBlue, kClear, 0);
    const iris::FileResult back = Convert(dir / L"source.tiff", Format::Png);
    CHECK(back.outcome == Outcome::Converted);
    CHECK(back.outputPath == dir / L"source (1).png");
    CheckQuadrants(Load(back.outputPath), kRed, kGreen, kBlue, kClear, 0);
}

TEST(GifKeepsTransparency) {
    TempDir dir;
    const Pixels p = RoundTrip(dir, Format::Png, Format::Gif, true);
    CHECK(p.container == GUID_ContainerFormatGif);
    CheckQuadrants(p, kRed, kGreen, kBlue, kClear, 8);
}

TEST(AnimatedGifUsesFirstFrame) {
    TempDir dir;
    const std::wstring path = dir / L"animated.gif";
    {
        ComPtr<IWICImagingFactory> factory = Factory();
        ComPtr<IStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        CHECK_HR(SHCreateStreamOnFileEx(path.c_str(), STGM_WRITE | STGM_CREATE, 0, TRUE, nullptr, &stream));
        CHECK_HR(factory->CreateEncoder(GUID_ContainerFormatGif, nullptr, &encoder));
        CHECK_HR(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache));
        for (Bgra color : {kRed, kBlue}) {
            ComPtr<IWICBitmapFrameEncode> frame;
            CHECK_HR(encoder->CreateNewFrame(&frame, nullptr));
            CHECK_HR(frame->Initialize(nullptr));
            CHECK_HR(frame->SetSize(16, 16));
            WICPixelFormatGUID format = GUID_WICPixelFormat8bppIndexed;
            CHECK_HR(frame->SetPixelFormat(&format));
            ComPtr<IWICPalette> palette;
            CHECK_HR(factory->CreatePalette(&palette));
            CHECK_HR(palette->InitializePredefined(WICBitmapPaletteTypeFixedHalftone256, FALSE));
            CHECK_HR(frame->SetPalette(palette.Get()));
            ComPtr<IWICFormatConverter> converter;
            CHECK_HR(factory->CreateFormatConverter(&converter));
            CHECK_HR(converter->Initialize(MakeBitmap(16, 16, [=](UINT, UINT) { return color; }).Get(), format,
                                           WICBitmapDitherTypeNone, palette.Get(), 0, WICBitmapPaletteTypeFixedHalftone256));
            CHECK_HR(frame->WriteSource(converter.Get(), nullptr));
            CHECK_HR(frame->Commit());
        }
        CHECK_HR(encoder->Commit());
    }
    const iris::FileResult result = Convert(path, Format::Png);
    CHECK(result.outcome == Outcome::Converted);
    const Pixels p = Load(result.outputPath);
    CHECK(p.width == 16 && p.height == 16);
    CHECK(Near(p.At(8, 8), kRed, 40));
}

TEST(IndexedImagesKeepTransparency) {
    TempDir dir;
    // 8-bit grayscale PNG, black (left half) declared transparent and light gray (right half).
    constexpr BYTE kGrayPng[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00,
        0x00, 0x08, 0x00, 0x00, 0x00, 0x08, 0x08, 0x00, 0x00, 0x00, 0x00, 0xE1, 0x64, 0xE1, 0x57, 0x00, 0x00, 0x00,
        0x02, 0x74, 0x52, 0x4E, 0x53, 0x00, 0x00, 0x76, 0x93, 0xCD, 0x38, 0x00, 0x00, 0x00, 0x11, 0x49, 0x44, 0x41,
        0x54, 0x78, 0xDA, 0x63, 0x60, 0x00, 0x82, 0x13, 0x40, 0xC0, 0x40, 0x19, 0x03, 0x00, 0x52, 0x75, 0x19, 0x01,
        0x53, 0x7A, 0xAA, 0x2E, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
    WriteBytes(dir / L"gray.png", kGrayPng, sizeof(kGrayPng));
    SaveImage(Quadrants(64, 48, true).Get(), Format::Gif, dir / L"clear.gif");
    for (Format format : {Format::WebP, Format::Bmp, Format::Tiff}) {
        const Pixels gray = Load(Convert(dir / L"gray.png", format).outputPath);
        CHECK(gray.At(1, 4).a == 0);
        CHECK(Near(gray.At(6, 4), Bgra{200, 200, 200, 255}));
        CheckQuadrants(Load(Convert(dir / L"clear.gif", format).outputPath), kRed, kGreen, kBlue, kClear, 16);
    }
    const Pixels jpeg = Load(Convert(dir / L"gray.png", Format::Jpeg).outputPath);
    CHECK(Near(jpeg.At(1, 4), kWhite) && Near(jpeg.At(6, 4), Bgra{200, 200, 200, 255}));
    CheckQuadrants(Load(Convert(dir / L"clear.gif", Format::Jpeg).outputPath), kRed, kGreen, kBlue, kWhite, 24);

    // A GIF without transparency must not gain any.
    iris::Image opaque;
    opaque.pixels = Quadrants(16, 16);
    ComPtr<IStream> stream;
    CHECK_HR(SHCreateStreamOnFileEx((dir / L"opaque.gif").c_str(), STGM_WRITE | STGM_CREATE, 0, TRUE, nullptr, &stream));
    CHECK_HR(iris::EncodeImage(Factory().Get(), opaque, Format::Gif, stream.Get()));
    stream.Reset();
    iris::Image decoded;
    CHECK_HR(iris::DecodeImage(Factory().Get(), dir / L"opaque.gif", decoded));
    CHECK(!decoded.hasAlpha);
}

TEST(GifFrameIsPlacedOnItsCanvas) {
    TempDir dir;
    // An 8x8 GIF whose first frame is a blue 4x4 square at (2, 3).
    constexpr BYTE kGif[] = {0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x08, 0x00, 0x08, 0x00, 0x80, 0x00, 0x00, 0xFF, 0x00,
                             0x00, 0x00, 0x00, 0xFF, 0x2C, 0x02, 0x00, 0x03, 0x00, 0x04, 0x00, 0x04, 0x00, 0x00, 0x02,
                             0x0A, 0x4C, 0x98, 0x30, 0x61, 0xC2, 0x84, 0x09, 0x13, 0x26, 0x05, 0x00, 0x3B};
    WriteBytes(dir / L"small.gif", kGif, sizeof(kGif));
    const Pixels png = Load(Convert(dir / L"small.gif", Format::Png).outputPath);
    CHECK(png.width == 8 && png.height == 8);
    for (UINT y = 0; y < 8; ++y) {
        for (UINT x = 0; x < 8; ++x) {
            const bool inside = x >= 2 && x < 6 && y >= 3 && y < 7;
            CHECK(Near(png.At(x, y), inside ? kBlue : kClear, 0));
        }
    }
    CHECK(Near(Load(Convert(dir / L"small.gif", Format::Bmp).outputPath).At(0, 0), kClear, 0));
}

TEST(IcoIsValidMultiSizeIcon) {
    TempDir dir;
    const std::wstring source = dir / L"logo.png";
    SaveImage(Quadrants(300, 200, true).Get(), Format::Png, source);
    const iris::FileResult result = Convert(source, Format::Ico);
    CHECK(result.outcome == Outcome::Converted);

    const std::vector<BYTE> bytes = ReadBytes(result.outputPath);
    CHECK(bytes.size() > 6);
    const WORD reserved = *reinterpret_cast<const WORD*>(&bytes[0]);
    const WORD type = *reinterpret_cast<const WORD*>(&bytes[2]);
    const WORD count = *reinterpret_cast<const WORD*>(&bytes[4]);
    CHECK(reserved == 0 && type == 1 && count == 7);
    const UINT expected[] = {16, 24, 32, 48, 64, 128, 256};
    for (WORD i = 0; i < count; ++i) {
        const BYTE* entry = &bytes[6 + i * 16];
        const UINT size = entry[0] == 0 ? 256 : entry[0];
        const DWORD length = *reinterpret_cast<const DWORD*>(entry + 8);
        const DWORD offset = *reinterpret_cast<const DWORD*>(entry + 12);
        CHECK(size == expected[i] && entry[1] == entry[0]);
        CHECK(offset + length <= bytes.size());
        CHECK(std::memcmp(&bytes[offset], "\x89PNG", 4) == 0);
    }

    // Windows' own icon decoder must read every entry.
    ComPtr<IWICImagingFactory> factory = Factory();
    ComPtr<IWICBitmapDecoder> decoder;
    CHECK_HR(factory->CreateDecoderFromFilename(result.outputPath.c_str(), nullptr, GENERIC_READ,
                                                WICDecodeMetadataCacheOnDemand, &decoder));
    UINT frames = 0;
    CHECK_HR(decoder->GetFrameCount(&frames));
    CHECK(frames == 7);
    const Pixels largest = Load(result.outputPath);  // Iris decodes the largest entry.
    CHECK(largest.width == 256 && largest.height == 256);
    CHECK(largest.At(128, 10).a == 0);  // Letterbox padding is transparent.
    CHECK(Near(largest.At(70, 100), kRed, 16));
}

TEST(SmallImageToIcoIsNotUpscaled) {
    TempDir dir;
    const std::wstring source = dir / L"tiny.png";
    SaveImage(Quadrants(20, 20).Get(), Format::Png, source);
    const iris::FileResult result = Convert(source, Format::Ico);
    CHECK(result.outcome == Outcome::Converted);
    const std::vector<BYTE> bytes = ReadBytes(result.outputPath);
    CHECK(*reinterpret_cast<const WORD*>(&bytes[4]) == 1);  // Only 16x16.
}

TEST(JpegFlattensTransparencyOnWhite) {
    TempDir dir;
    const Pixels p = RoundTrip(dir, Format::Png, Format::Jpeg, true);
    CheckQuadrants(p, kRed, kGreen, kBlue, kWhite, 24);
}

TEST(ExifOrientationIsApplied) {
    // Where a stored pixel (x, y) is displayed for each EXIF orientation.
    auto display = [](UINT o, int x, int y, int w, int h) -> std::pair<int, int> {
        switch (o) {
            case 2: return {w - 1 - x, y};
            case 3: return {w - 1 - x, h - 1 - y};
            case 4: return {x, h - 1 - y};
            case 5: return {y, x};
            case 6: return {h - 1 - y, x};
            case 7: return {h - 1 - y, w - 1 - x};
            case 8: return {y, w - 1 - x};
            default: return {x, y};
        }
    };
    const int w = 64, h = 32;
    const ComPtr<IWICBitmap> stored = Quadrants(w, h);
    for (UINT orientation = 1; orientation <= 8; ++orientation) {
        TempDir dir;
        const std::wstring source = dir / L"photo.jpg";
        SaveWithWic(stored.Get(), GUID_ContainerFormatJpeg, source, orientation);
        const iris::FileResult result = Convert(source, Format::Png);
        CHECK(result.outcome == Outcome::Converted);
        const Pixels p = Load(result.outputPath);
        const bool swapped = orientation >= 5;
        CHECK(p.width == UINT(swapped ? h : w) && p.height == UINT(swapped ? w : h));
        const std::pair<int, int> samples[] = {{w / 4, h / 4}, {w * 3 / 4, h / 4}, {w / 4, h * 3 / 4}, {w * 3 / 4, h * 3 / 4}};
        const Bgra colors[] = {kRed, kGreen, kBlue, kYellow};
        for (int i = 0; i < 4; ++i) {
            const auto [x, y] = display(orientation, samples[i].first, samples[i].second, w, h);
            if (!Near(p.At(x, y), colors[i], 40)) {
                throw Failure{"orientation " + std::to_string(orientation) + ", quadrant " + std::to_string(i)};
            }
        }
    }
}

// EXIF data holding only an orientation.
std::vector<BYTE> OrientationExif(UINT orientation, bool bigEndian) {
    if (bigEndian) {
        return {'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1, 0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, static_cast<BYTE>(orientation), 0, 0,
                0, 0, 0, 0};
    }
    return {'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0,
            static_cast<BYTE>(orientation), 0, 0, 0, 0, 0, 0, 0};
}

TEST(ExifOrientationInPngAndWebP) {
    TempDir dir;
    const ComPtr<IWICBitmap> stored = Quadrants(64, 32);
    SaveImage(stored.Get(), Format::Png, dir / L"plain.png");
    SaveImage(stored.Get(), Format::WebP, dir / L"plain.webp");

    // The chunk goes right before the last one, IEND (12 bytes).
    std::vector<BYTE> png = ReadBytes(dir / L"plain.png");
    std::vector<BYTE> chunk = {0, 0, 0, 0, 'e', 'X', 'I', 'f'};
    const std::vector<BYTE> pngExif = OrientationExif(6, true);
    chunk[3] = static_cast<BYTE>(pngExif.size());
    chunk.insert(chunk.end(), pngExif.begin(), pngExif.end());
    UINT32 crc = ~0u;
    for (size_t i = 4; i < chunk.size(); ++i) {
        crc ^= chunk[i];
        for (int bit = 0; bit < 8; ++bit) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    for (int shift = 24; shift >= 0; shift -= 8) chunk.push_back(static_cast<BYTE>(~crc >> shift));
    png.insert(png.end() - 12, chunk.begin(), chunk.end());
    WriteBytes(dir / L"turned.png", png.data(), png.size());

    const std::vector<BYTE> webp = ReadBytes(dir / L"plain.webp");
    const std::vector<BYTE> webpExif = OrientationExif(6, false);
    const WebPData file{webp.data(), webp.size()};
    const WebPData exif{webpExif.data(), webpExif.size()};
    WebPData assembled{};
    WebPMux* mux = WebPMuxCreate(&file, 0);
    CHECK(mux && WebPMuxSetChunk(mux, "EXIF", &exif, 0) == WEBP_MUX_OK &&
          WebPMuxAssemble(mux, &assembled) == WEBP_MUX_OK);
    WriteBytes(dir / L"turned.webp", assembled.bytes, assembled.size);
    WebPDataClear(&assembled);
    WebPMuxDelete(mux);

    for (const wchar_t* name : {L"turned.png", L"turned.webp"}) {
        const iris::FileResult result = Convert(dir / name, Format::Bmp);
        CHECK(result.outcome == Outcome::Converted);
        const Pixels p = Load(result.outputPath);
        CHECK(p.width == 32 && p.height == 64);
        CheckQuadrants(p, kBlue, kRed, kYellow, kGreen, 30);
    }
}

TEST(LargeRotatedPhotoIsFast) {
    TempDir dir;
    SaveWithWic(Quadrants(3000, 2000).Get(), GUID_ContainerFormatJpeg, dir / L"photo.jpg", 6);
    const ULONGLONG start = GetTickCount64();
    const iris::FileResult result = Convert(dir / L"photo.jpg", Format::Bmp);
    CHECK(GetTickCount64() - start < 5000);  // Decoding again for every few rows took far longer.
    const Pixels p = Load(result.outputPath);
    CHECK(p.width == 2000 && p.height == 3000);
    CheckQuadrants(p, kBlue, kRed, kYellow, kGreen, 40);
}

TEST(OddDimensionsArePreserved) {
    TempDir dir;
    const std::wstring source = dir / L"odd.png";
    SaveImage(Quadrants(1, 999).Get(), Format::Png, source);
    for (Format format : iris::kAllFormats) {
        if (format == Format::Png || format == Format::Ico || iris::IsMediaFormat(format)) continue;
        const iris::FileResult result = Convert(source, format);
        CHECK(result.outcome == Outcome::Converted);
        const Pixels p = Load(result.outputPath);
        CHECK(p.width == 1 && p.height == 999);
    }
}

TEST(CorruptImageFailsCleanly) {
    TempDir dir;
    const std::wstring good = dir / L"good.png";
    SaveImage(Quadrants(64, 64).Get(), Format::Png, good);
    std::vector<BYTE> bytes = ReadBytes(good);
    bytes.resize(bytes.size() / 2);
    WriteBytes(dir / L"truncated.png", bytes.data(), bytes.size());
    std::vector<BYTE> noise(4096);
    for (size_t i = 0; i < noise.size(); ++i) noise[i] = static_cast<BYTE>(i * 7919 + 13);
    std::memcpy(noise.data(), "\x89PNG\r\n\x1a\n", 8);
    WriteBytes(dir / L"garbage.png", noise.data(), noise.size());
    const char riff[] = "RIFF\x10\0\0\0WEBPVP8 \x04\0\0\0abcd";
    WriteBytes(dir / L"broken.webp", riff, sizeof(riff) - 1);

    // Unreadable data must fail with a message and leave nothing behind.
    for (const wchar_t* name : {L"garbage.png", L"broken.webp"}) {
        for (Format format : {Format::Jpeg, Format::WebP, Format::Ico}) {
            const iris::FileResult result = Convert(dir / name, format);
            CHECK(result.outcome == Outcome::Failed);
            CHECK(!iris::DescribeError(result.error).empty());
        }
    }
    // Like other Windows viewers, WIC renders a truncated PNG with its missing
    // rows blank. Either outcome is fine as long as it is safe and complete.
    const iris::FileResult truncated = Convert(dir / L"truncated.png", Format::Bmp);
    if (truncated.outcome == Outcome::Converted) {
        CHECK(Load(truncated.outputPath).height == 64);
        CHECK(DeleteFileW(truncated.outputPath.c_str()));
    }
    CHECK(dir.Files().size() == 4);  // Nothing new, no temporary files left.
}

TEST(UnsupportedFileFails) {
    TempDir dir;
    const char text[] = "This is not an image.";
    WriteBytes(dir / L"notes.png", text, sizeof(text) - 1);
    WriteBytes(dir / L"empty.jpg", "", 0);
    const iris::FileResult result = Convert(dir / L"notes.png", Format::Jpeg);
    CHECK(result.outcome == Outcome::Failed);
    CHECK(iris::DescribeError(result.error) == L"The file is not a supported image.");
    CHECK(Convert(dir / L"empty.jpg", Format::Png).outcome == Outcome::Failed);
    CHECK(Convert(dir / L"missing.png", Format::Jpeg).outcome == Outcome::Failed);
    CHECK(dir.Files().size() == 2);
}

TEST(SameFormatIsSkipped) {
    TempDir dir;
    const std::wstring source = dir / L"photo.png";
    SaveImage(Quadrants(8, 8).Get(), Format::Png, source);
    CHECK(Convert(source, Format::Png).outcome == Outcome::AlreadyInFormat);
    CHECK(dir.Files().size() == 1);
}

TEST(OversizedWebPFailsWithoutLeftovers) {
    TempDir dir;
    const std::wstring source = dir / L"wide.png";
    SaveImage(MakeBitmap(17000, 1, [](UINT, UINT) { return kRed; }).Get(), Format::Png, source);
    const iris::FileResult result = Convert(source, Format::WebP);
    CHECK(result.outcome == Outcome::Failed && result.error == iris::kErrorTooLargeForWebP);
    CHECK(dir.Files().size() == 1);
}

TEST(HugeDimensionsAreRejected) {
    // A valid header announcing 60000 x 60000 pixels (3.6 gigapixels).
    TempDir dir;
    const BYTE header[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R',
                           0, 0, 0xEA, 0x60, 0, 0, 0xEA, 0x60, 8, 6, 0, 0, 0, 0, 0, 0, 0};
    WriteBytes(dir / L"bomb.png", header, sizeof(header));
    const iris::FileResult result = Convert(dir / L"bomb.png", Format::Jpeg);
    CHECK(result.outcome == Outcome::Failed);
    CHECK(dir.Files().size() == 1);
}

// --- File handling tests ---------------------------------------------------

TEST(UnicodeAndSpacesInNames) {
    TempDir dir;
    const std::wstring source = dir / L"Ph\x00f6to \x5199\x771f \x0444\x043e\x0442\x043e #1 & (copy) \xd83d\xdcf7.png";
    SaveImage(Quadrants(16, 16).Get(), Format::Png, source);
    const iris::FileResult result = Convert(source, Format::WebP);
    CHECK(result.outcome == Outcome::Converted);
    CHECK(result.outputPath == dir / L"Ph\x00f6to \x5199\x771f \x0444\x043e\x0442\x043e #1 & (copy) \xd83d\xdcf7.webp");
    CHECK(Exists(result.outputPath));
}

TEST(ExistingFilesAreNeverOverwritten) {
    TempDir dir;
    const std::wstring source = dir / L"photo.png";
    SaveImage(Quadrants(16, 16).Get(), Format::Png, source);
    const std::vector<BYTE> original = ReadBytes(source);
    const char existing[] = "keep me";
    WriteBytes(dir / L"photo.webp", existing, sizeof(existing));

    CHECK(Convert(source, Format::WebP).outputPath == dir / L"photo (1).webp");
    CHECK(Convert(source, Format::WebP).outputPath == dir / L"photo (2).webp");
    CHECK(ReadBytes(dir / L"photo.webp").size() == sizeof(existing));
    CHECK(ReadBytes(source) == original);
}

TEST(NamesWithoutOrWithExtraDots) {
    CHECK(iris::CandidateName(L"C:\\a.b\\photo", L".png", 0) == L"C:\\a.b\\photo.png");
    CHECK(iris::CandidateName(L"C:\\a\\my.photo.v2.jpg", L".webp", 3) == L"C:\\a\\my.photo.v2 (3).webp");
    CHECK(iris::CandidateName(L"C:\\a\\.hidden.png", L".jpg", 0) == L"C:\\a\\.hidden.jpg");
}

TEST(ConcurrentConversionsGetDistinctNames) {
    TempDir dir;
    const std::wstring source = dir / L"shared.png";
    SaveImage(Quadrants(256, 256).Get(), Format::Png, source);
    constexpr int kThreads = 8;
    std::vector<std::wstring> outputs(kThreads);
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            outputs[i] = iris::ConvertFile(source, Format::Jpeg).outputPath;
            CoUninitialize();
        });
    }
    for (std::thread& thread : threads) thread.join();
    for (int i = 0; i < kThreads; ++i) {
        CHECK(!outputs[i].empty());
        for (int j = 0; j < i; ++j) CHECK(outputs[i] != outputs[j]);
        CHECK(Load(outputs[i]).width == 256);
    }
    CHECK(dir.Files().size() == kThreads + 1);
}

TEST(ReadOnlyFolderFailsCleanly) {
    TempDir dir;
    const std::wstring source = dir / L"photo.png";
    SaveImage(Quadrants(16, 16).Get(), Format::Png, source);

    // Deny creating files in the folder, keep everything else allowed.
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(D;;0x2;;;WD)(A;OICI;FA;;;WD)", SDDL_REVISION_1,
                                                                &descriptor, nullptr));
    CHECK(SetFileSecurityW(dir.path().c_str(), DACL_SECURITY_INFORMATION, descriptor));
    const iris::FileResult result = Convert(source, Format::Jpeg);
    PSECURITY_DESCRIPTOR open = nullptr;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;WD)", SDDL_REVISION_1, &open, nullptr);
    SetFileSecurityW(dir.path().c_str(), DACL_SECURITY_INFORMATION, open);
    LocalFree(descriptor);
    LocalFree(open);

    CHECK(result.outcome == Outcome::Failed);
    CHECK(result.error == E_ACCESSDENIED);
    CHECK(dir.Files().size() == 1);
}

TEST(LongPaths) {
    TempDir dir;
    std::wstring folder = dir.path();
    while (folder.size() < 300) {
        folder += L"\\a-rather-long-folder-name-for-testing";
        CHECK(CreateDirectoryW(iris::ToApiPath(folder).c_str(), nullptr));
    }
    const std::wstring source = folder + L"\\picture.png";
    SaveImage(Quadrants(16, 16).Get(), Format::Png, source);
    const iris::FileResult result = Convert(source, Format::Tiff);
    CHECK(result.outcome == Outcome::Converted);
    CHECK(result.outputPath.size() > MAX_PATH);
    CHECK(Load(result.outputPath).width == 16);
}

TEST(BatchContinuesAfterFailures) {
    TempDir dir;
    std::vector<std::wstring> paths;
    for (int i = 0; i < 12; ++i) {
        paths.push_back(dir / (L"image" + std::to_wstring(i) + L".png"));
        SaveImage(Quadrants(40 + i, 30).Get(), Format::Png, paths.back());
    }
    WriteBytes(dir / L"bad.png", "nope", 4);
    paths.insert(paths.begin() + 5, dir / L"bad.png");
    paths.push_back(dir / L"image3.png");  // Selected twice: gets its own name.

    const std::vector<iris::FileResult> results = iris::ConvertFiles(paths, Format::WebP);
    CHECK(results.size() == paths.size());
    int converted = 0;
    for (size_t i = 0; i < results.size(); ++i) {
        if (i == 5) {
            CHECK(results[i].outcome == Outcome::Failed);
        } else {
            CHECK(results[i].outcome == Outcome::Converted);
            ++converted;
        }
    }
    CHECK(converted == 13);
    CHECK(Exists(dir / L"image3 (1).webp"));
    CHECK(dir.Files().size() == 13 + 13);
}

TEST(BatchContinuesAfterRunningOutOfMemory) {
    TempDir dir;
    std::vector<std::wstring> paths;
    for (int i = 0; i < 6; ++i) {
        paths.push_back(dir / (L"image" + std::to_wstring(i) + L".png"));
        const UINT size = i == 2 ? 1200 : 40;
        SaveImage(Quadrants(size, size).Get(), Format::Png, paths.back());
    }
    g_largestAllocation = 2000000;  // Only the large image needs more at once.
    const std::vector<iris::FileResult> results = iris::ConvertFiles(paths, Format::WebP);
    const iris::FileResult single = Convert(paths[2], Format::WebP);
    g_largestAllocation = SIZE_MAX;
    for (size_t i = 0; i < results.size(); ++i) {
        CHECK(results[i].outcome == (i == 2 ? Outcome::Failed : Outcome::Converted));
    }
    CHECK(results[2].error == E_OUTOFMEMORY && single.error == E_OUTOFMEMORY);
    CHECK(dir.Files().size() == 6 + 5);  // No temporary file left.
}

void SetAge(const std::wstring& path, ULONGLONG hours, DWORD attributes) {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER time{{now.dwLowDateTime, now.dwHighDateTime}};
    time.QuadPart -= hours * 3600 * 10000000;
    const FILETIME old{time.LowPart, time.HighPart};
    const HANDLE file = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(file != INVALID_HANDLE_VALUE);
    const BOOL ok = SetFileTime(file, nullptr, nullptr, &old);
    CloseHandle(file);
    CHECK(ok && SetFileAttributesW(path.c_str(), attributes));
}

TEST(StaleTemporaryFilesAreDeleted) {
    CHECK(iris::IsGeneratedName(L".iris-0123456789abcdef.tmp", L".iris-", L".tmp"));
    CHECK(!iris::IsGeneratedName(L".iris-0123456789abcde.tmp", L".iris-", L".tmp"));
    CHECK(!iris::IsGeneratedName(L".iris-0123456789abcdeg.tmp", L".iris-", L".tmp"));

    TempDir dir;
    SaveImage(Quadrants(8, 8).Get(), Format::Png, dir / L"photo.png");
    const struct {
        const wchar_t* name;
        ULONGLONG hours;
        DWORD attributes;
        bool deleted;
    } cases[] = {{L".iris-00000000000000a1.tmp", 5, FILE_ATTRIBUTE_HIDDEN, true},
                 {L".iris-00000000000000a2.tmp", 0, FILE_ATTRIBUTE_HIDDEN, false},  // Recent.
                 {L".iris-00000000000000a3.tmp", 5, FILE_ATTRIBUTE_HIDDEN, false},  // In use.
                 {L".iris-00000000000000a4.tmp", 5, FILE_ATTRIBUTE_NORMAL, false},  // Not hidden.
                 {L".iris-notes.tmp", 5, FILE_ATTRIBUTE_HIDDEN, false},
                 {L"iris-00000000000000a5.tmp", 5, FILE_ATTRIBUTE_HIDDEN, false}};
    for (const auto& test : cases) {
        WriteBytes(dir / test.name, "x", 1);
        SetAge(dir / test.name, test.hours, test.attributes);
    }
    const HANDLE inUse = CreateFileW((dir / cases[2].name).c_str(), GENERIC_READ,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0,
                                     nullptr);
    const std::vector<iris::FileResult> results = iris::ConvertFiles({dir / L"photo.png"}, Format::Bmp);
    CloseHandle(inUse);
    CHECK(results[0].outcome == Outcome::Converted);
    for (const auto& test : cases) CHECK(Exists(dir / test.name) == !test.deleted);
}

// --- Video and audio tests -------------------------------------------------

constexpr LONGLONG kSecond = 10000000;

struct MediaFoundationScope {
    MediaFoundationScope() { CHECK_HR(MFStartup(MF_VERSION, MFSTARTUP_LITE)); }
    ~MediaFoundationScope() { MFShutdown(); }
};

struct VideoSpec {
    UINT32 width = 160;
    UINT32 height = 120;
    UINT32 fps = 10;
    UINT32 frames = 20;
    bool audio = true;
    UINT32 rotation = 0;  // Stored as metadata, like phones do.
};

ComPtr<IMFMediaType> AacType() {
    ComPtr<IMFCollection> types;
    CHECK_HR(MFTranscodeGetAudioOutputAvailableTypes(MFAudioFormat_AAC, MFT_ENUM_FLAG_ALL & ~MFT_ENUM_FLAG_FIELDOFUSE,
                                                     nullptr, &types));
    DWORD count = 0;
    CHECK_HR(types->GetElementCount(&count));
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IUnknown> element;
        ComPtr<IMFMediaType> type;
        CHECK_HR(types->GetElement(i, &element));
        CHECK_HR(element.As(&type));
        if (MFGetAttributeUINT32(type.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0) == 48000 &&
            MFGetAttributeUINT32(type.Get(), MF_MT_AUDIO_NUM_CHANNELS, 0) == 2) {
            return type;
        }
    }
    CHECK(false);
    return nullptr;
}

ComPtr<IMFMediaType> PcmType(UINT32 rate, UINT32 channels) {
    ComPtr<IMFMediaType> type;
    CHECK_HR(MFCreateMediaType(&type));
    CHECK_HR(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
    CHECK_HR(type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM));
    CHECK_HR(type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16));
    CHECK_HR(type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate));
    CHECK_HR(type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels));
    CHECK_HR(type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, channels * 2));
    CHECK_HR(type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * channels * 2));
    return type;
}

ComPtr<IMFSample> MakeSample(const void* data, DWORD size, LONGLONG time, LONGLONG duration) {
    ComPtr<IMFMediaBuffer> buffer;
    CHECK_HR(MFCreateMemoryBuffer(size, &buffer));
    BYTE* bytes = nullptr;
    CHECK_HR(buffer->Lock(&bytes, nullptr, nullptr));
    std::memcpy(bytes, data, size);
    CHECK_HR(buffer->Unlock());
    CHECK_HR(buffer->SetCurrentLength(size));
    ComPtr<IMFSample> sample;
    CHECK_HR(MFCreateSample(&sample));
    CHECK_HR(sample->AddBuffer(buffer.Get()));
    CHECK_HR(sample->SetSampleTime(time));
    CHECK_HR(sample->SetSampleDuration(duration));
    return sample;
}

std::vector<BYTE> Tone(UINT32 rate, UINT32 channels, UINT32 frames, UINT32 firstFrame) {
    std::vector<BYTE> pcm(static_cast<size_t>(frames) * channels * 2);
    auto* samples = reinterpret_cast<int16_t*>(pcm.data());
    for (UINT32 i = 0; i < frames; ++i) {
        const double t = static_cast<double>(firstFrame + i) / rate;
        const auto value = static_cast<int16_t>(8000 * std::sin(2 * 3.14159265358979 * 440 * t));
        for (UINT32 c = 0; c < channels; ++c) samples[i * channels + c] = value;
    }
    return pcm;
}

// Writes an MP4 (whatever the extension) with H.264 frames whose top half is
// white and bottom half black, and optionally a 440 Hz AAC tone.
void MakeVideo(const std::wstring& path, const VideoSpec& spec) {
    MediaFoundationScope mediaFoundation;
    ComPtr<IMFAttributes> attributes;
    CHECK_HR(MFCreateAttributes(&attributes, 2));
    CHECK_HR(attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4));
    CHECK_HR(attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE));
    ComPtr<IMFSinkWriter> writer;
    CHECK_HR(MFCreateSinkWriterFromURL(path.c_str(), nullptr, attributes.Get(), &writer));

    ComPtr<IMFMediaType> videoOut;
    ComPtr<IMFMediaType> videoIn;
    CHECK_HR(MFCreateMediaType(&videoOut));
    CHECK_HR(videoOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    CHECK_HR(videoOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264));
    CHECK_HR(videoOut->SetUINT32(MF_MT_AVG_BITRATE, 800000));
    CHECK_HR(videoOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    CHECK_HR(MFSetAttributeSize(videoOut.Get(), MF_MT_FRAME_SIZE, spec.width, spec.height));
    CHECK_HR(MFSetAttributeRatio(videoOut.Get(), MF_MT_FRAME_RATE, spec.fps, 1));
    CHECK_HR(MFSetAttributeRatio(videoOut.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
    if (spec.rotation) CHECK_HR(videoOut->SetUINT32(MF_MT_VIDEO_ROTATION, spec.rotation));
    CHECK_HR(MFCreateMediaType(&videoIn));
    CHECK_HR(videoOut->CopyAllItems(videoIn.Get()));
    CHECK_HR(videoIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
    CHECK_HR(videoIn->DeleteItem(MF_MT_AVG_BITRATE));
    CHECK_HR(videoIn->DeleteItem(MF_MT_VIDEO_ROTATION));
    DWORD videoStream = 0;
    CHECK_HR(writer->AddStream(videoOut.Get(), &videoStream));
    CHECK_HR(writer->SetInputMediaType(videoStream, videoIn.Get(), nullptr));

    DWORD audioStream = 0;
    if (spec.audio) {
        CHECK_HR(writer->AddStream(AacType().Get(), &audioStream));
        CHECK_HR(writer->SetInputMediaType(audioStream, PcmType(48000, 2).Get(), nullptr));
    }
    CHECK_HR(writer->BeginWriting());

    std::vector<BYTE> frame(static_cast<size_t>(spec.width) * spec.height * 3 / 2, 128);
    std::memset(frame.data(), 235, static_cast<size_t>(spec.width) * spec.height / 2);
    std::memset(frame.data() + spec.width * spec.height / 2, 16, static_cast<size_t>(spec.width) * spec.height / 2);
    const LONGLONG frameTime = kSecond / spec.fps;
    const UINT32 audioFramesPerVideoFrame = 48000 / spec.fps;
    for (UINT32 i = 0; i < spec.frames; ++i) {
        CHECK_HR(writer->WriteSample(videoStream, MakeSample(frame.data(), static_cast<DWORD>(frame.size()),
                                                             i * frameTime, frameTime).Get()));
        if (spec.audio) {
            const std::vector<BYTE> pcm = Tone(48000, 2, audioFramesPerVideoFrame, i * audioFramesPerVideoFrame);
            CHECK_HR(writer->WriteSample(audioStream, MakeSample(pcm.data(), static_cast<DWORD>(pcm.size()),
                                                                 i * frameTime, frameTime).Get()));
        }
    }
    CHECK_HR(writer->Finalize());
}

void MakeWav(const std::wstring& path, UINT32 rate, UINT16 channels, UINT32 frames) {
    const std::vector<BYTE> pcm = Tone(rate, channels, frames, 0);
    std::vector<BYTE> file(44);
    auto put32 = [&](size_t at, UINT32 v) { std::memcpy(file.data() + at, &v, 4); };
    auto put16 = [&](size_t at, UINT16 v) { std::memcpy(file.data() + at, &v, 2); };
    std::memcpy(file.data(), "RIFF", 4);
    put32(4, static_cast<UINT32>(36 + pcm.size()));
    std::memcpy(file.data() + 8, "WAVEfmt ", 8);
    put32(16, 16);
    put16(20, 1);
    put16(22, channels);
    put32(24, rate);
    put32(28, rate * channels * 2);
    put16(32, static_cast<UINT16>(channels * 2));
    put16(34, 16);
    std::memcpy(file.data() + 36, "data", 4);
    put32(40, static_cast<UINT32>(pcm.size()));
    file.insert(file.end(), pcm.begin(), pcm.end());
    WriteBytes(path, file.data(), file.size());
}

struct MediaInfo {
    bool video = false;
    bool audio = false;
    GUID videoSubtype{};
    GUID audioSubtype{};
    UINT32 width = 0;
    UINT32 height = 0;
    UINT32 rotation = 0;
    UINT32 sampleRate = 0;
    UINT32 channels = 0;
    double seconds = 0;
};

MediaInfo Probe(const std::wstring& path) {
    MediaFoundationScope mediaFoundation;
    ComPtr<IMFSourceReader> reader;
    CHECK_HR(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader));
    MediaInfo info;
    for (DWORD stream = 0;; ++stream) {
        ComPtr<IMFMediaType> type;
        if (FAILED(reader->GetNativeMediaType(stream, 0, &type))) break;
        GUID major{};
        CHECK_HR(type->GetGUID(MF_MT_MAJOR_TYPE, &major));
        if (major == MFMediaType_Video) {
            info.video = true;
            CHECK_HR(type->GetGUID(MF_MT_SUBTYPE, &info.videoSubtype));
            CHECK_HR(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &info.width, &info.height));
            info.rotation = MFGetAttributeUINT32(type.Get(), MF_MT_VIDEO_ROTATION, 0);
        } else if (major == MFMediaType_Audio) {
            info.audio = true;
            CHECK_HR(type->GetGUID(MF_MT_SUBTYPE, &info.audioSubtype));
            info.sampleRate = MFGetAttributeUINT32(type.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
            info.channels = MFGetAttributeUINT32(type.Get(), MF_MT_AUDIO_NUM_CHANNELS, 0);
        }
    }
    PROPVARIANT duration;
    PropVariantInit(&duration);
    if (SUCCEEDED(reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
                                                   MF_PD_DURATION, &duration)) &&
        duration.vt == VT_UI8) {
        info.seconds = static_cast<double>(duration.uhVal.QuadPart) / kSecond;
    }
    PropVariantClear(&duration);
    return info;
}

UINT GifFrameCount(const std::wstring& path) {
    ComPtr<IWICBitmapDecoder> decoder;
    CHECK_HR(Factory()->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                                  &decoder));
    UINT count = 0;
    CHECK_HR(decoder->GetFrameCount(&count));
    return count;
}

bool Near(double value, double expected, double tolerance) { return std::abs(value - expected) <= tolerance; }

TEST(KindsFollowExtensions) {
    CHECK(iris::KindFromExtension(L".PNG") == iris::SourceKind::Image);
    CHECK(iris::KindFromExtension(L"mov") == iris::SourceKind::Video);
    CHECK(iris::KindFromExtension(L".Mp4") == iris::SourceKind::Video);
    CHECK(iris::KindFromExtension(L".flac") == iris::SourceKind::Audio);
    CHECK(iris::KindFromExtension(L".ts") == iris::SourceKind::Unknown);  // TypeScript, not video.
    CHECK(iris::KindFromExtension(L"") == iris::SourceKind::Unknown);
    CHECK(iris::CanConvert(iris::SourceKind::Video, Format::Gif));
    CHECK(iris::CanConvert(iris::SourceKind::Video, Format::Mp3));
    CHECK(!iris::CanConvert(iris::SourceKind::Video, Format::Png));
    CHECK(!iris::CanConvert(iris::SourceKind::Audio, Format::Mp4));
    CHECK(!iris::CanConvert(iris::SourceKind::Image, Format::Mp4));
    Format format{};
    CHECK(iris::ParseFormatId(L"MP3", format) && format == Format::Mp3);
    CHECK(iris::ParseFormatId(L"m4v", format) && format == Format::Mp4);
}

TEST(VideoToMp4) {
    TempDir dir;
    const std::wstring source = dir / L"clip.mov";
    MakeVideo(source, {});
    const iris::FileResult result = Convert(source, Format::Mp4);
    CHECK(result.outcome == Outcome::Converted);
    CHECK(result.outputPath == dir / L"clip.mp4");
    const MediaInfo info = Probe(result.outputPath);
    CHECK(info.video && info.videoSubtype == MFVideoFormat_H264);
    CHECK(info.width == 160 && info.height == 120);
    CHECK(info.audio && info.audioSubtype == MFAudioFormat_AAC);
    CHECK(Near(info.seconds, 2.0, 0.25));
    CHECK(dir.Files().size() == 2);
}

TEST(VideoWithoutAudioToMp4) {
    TempDir dir;
    VideoSpec spec;
    spec.audio = false;
    MakeVideo(dir / L"silent.m4v", spec);
    // .m4v counts as MP4 already; a phone-style .3gp copy does not.
    CHECK(CopyFileW((dir / L"silent.m4v").c_str(), (dir / L"silent.3gp").c_str(), TRUE));
    CHECK(Convert(dir / L"silent.m4v", Format::Mp4).outcome == Outcome::AlreadyInFormat);
    const iris::FileResult result = Convert(dir / L"silent.3gp", Format::Mp4);
    CHECK(result.outcome == Outcome::Converted);
    const MediaInfo info = Probe(result.outputPath);
    CHECK(info.video && !info.audio);
}

TEST(VideoToAudioFormats) {
    TempDir dir;
    const std::wstring source = dir / L"clip.mp4";
    MakeVideo(source, {});
    const struct {
        Format format;
        GUID subtype;
    } cases[] = {{Format::M4a, MFAudioFormat_AAC}, {Format::Mp3, MFAudioFormat_MP3}, {Format::Wav, MFAudioFormat_PCM}};
    for (const auto& test : cases) {
        const iris::FileResult result = Convert(source, test.format);
        CHECK(result.outcome == Outcome::Converted);
        const MediaInfo info = Probe(result.outputPath);
        CHECK(!info.video);
        CHECK(info.audio && info.audioSubtype == test.subtype);
        CHECK(info.sampleRate == 48000 && info.channels == 2);
        CHECK(Near(info.seconds, 2.0, 0.25));
    }
    // A WAV file is a 44-byte header and 16-bit samples: 2 s of 48 kHz stereo.
    const std::vector<BYTE> wav = ReadBytes(dir / L"clip.wav");
    CHECK(std::memcmp(wav.data(), "RIFF", 4) == 0 && std::memcmp(wav.data() + 8, "WAVE", 4) == 0);
    CHECK(Near(static_cast<double>(wav.size() - 44), 2.0 * 48000 * 4, 0.1 * 48000 * 4));
}

TEST(AudioToAudioFormats) {
    TempDir dir;
    MakeWav(dir / L"tone.wav", 44100, 1, 44100 * 3 / 2);
    for (Format format : {Format::Mp3, Format::M4a}) {
        const iris::FileResult result = Convert(dir / L"tone.wav", format);
        CHECK(result.outcome == Outcome::Converted);
        const MediaInfo info = Probe(result.outputPath);
        CHECK(info.audio && info.sampleRate == 44100 && info.channels == 1);
        CHECK(Near(info.seconds, 1.5, 0.25));
    }
    const iris::FileResult back = Convert(dir / L"tone.mp3", Format::Wav);
    CHECK(back.outcome == Outcome::Converted && back.outputPath == dir / L"tone (1).wav");
    CHECK(Convert(dir / L"tone.wav", Format::Wav).outcome == Outcome::AlreadyInFormat);
}

TEST(VideoToGif) {
    TempDir dir;
    const std::wstring source = dir / L"clip.mp4";
    VideoSpec spec;
    spec.width = 640;
    spec.height = 360;
    spec.fps = 25;
    spec.frames = 50;  // 2 seconds.
    MakeVideo(source, spec);
    const iris::FileResult result = Convert(source, Format::Gif);
    CHECK(result.outcome == Outcome::Converted);
    const Pixels p = Load(result.outputPath);
    CHECK(p.container == GUID_ContainerFormatGif);
    CHECK(p.width == 480 && p.height == 270);  // Longest side 480, same shape.
    CHECK(Near(p.At(240, 40), kWhite, 40));
    CHECK(Near(p.At(240, 230), Bgra{16, 16, 16, 255}, 40));
    // The frames are all the same, so they are merged into one 2-second frame.
    CHECK(GifFrameCount(result.outputPath) == 1);
}

TEST(RotatedVideosComeOutUpright) {
    TempDir dir;
    VideoSpec upsideDown;
    upsideDown.rotation = 180;
    MakeVideo(dir / L"flipped.mp4", upsideDown);
    const Pixels gif = Load(Convert(dir / L"flipped.mp4", Format::Gif).outputPath);
    CHECK(Near(gif.At(80, 10), Bgra{16, 16, 16, 255}, 40));  // The stored bottom is shown on top.
    CHECK(Near(gif.At(80, 110), kWhite, 40));

    VideoSpec sideways;
    sideways.rotation = 90;
    MakeVideo(dir / L"portrait.mov", sideways);
    const iris::FileResult mp4 = Convert(dir / L"portrait.mov", Format::Mp4);
    CHECK(mp4.outcome == Outcome::Converted);
    const MediaInfo info = Probe(mp4.outputPath);
    CHECK(info.width == 120 && info.height == 160 && info.rotation == 0);
}

// Times of frames at a steady rate, rounded to milliseconds as MKV files do.
std::vector<LONGLONG> FrameTimes(double rate, int count, bool milliseconds = true) {
    std::vector<LONGLONG> times;
    for (int i = 0; i < count; ++i) {
        times.push_back(milliseconds ? std::llround(i * 1000 / rate) * 10000 : std::llround(i * kSecond / rate));
    }
    return times;
}

TEST(FrameRateMatchesTheFrames) {
    auto choose = [](iris::FrameRate reported, std::vector<std::vector<LONGLONG>> samples, bool whole = false) {
        const iris::FrameRate rate = iris::ChooseFrameRate(reported, std::move(samples), whole);
        return static_cast<double>(rate.numerator) / rate.denominator;
    };
    const double ntsc = 1000 / 1001.0;
    // Right as reported: nothing changes, not even the way it is written.
    const iris::FrameRate same = iris::ChooseFrameRate({10000000, 417083}, {FrameTimes(24 * ntsc, 240, false)}, true);
    CHECK(same.numerator == 10000000 && same.denominator == 417083);
    CHECK(Near(choose({2500000, 17361}, {FrameTimes(144, 240, false)}), 144.0, 0.01));
    CHECK(choose({165, 1}, {FrameTimes(165, 240, false)}) == 165.0);
    // MKV and WebM: reported as half.
    CHECK(choose({3000003000, 100000000}, {FrameTimes(60, 240)}) == 60.00006);
    CHECK(choose({125, 10}, {FrameTimes(25, 240)}) == 25.0);
    CHECK(Near(choose({1198802156, 100000000}, {FrameTimes(24 * ntsc, 240)}), 24 * ntsc, 0.0001));
    // WMV: reported as 30.
    CHECK(choose({30, 1}, {FrameTimes(25, 240)}, true) == 25.0);
    CHECK(choose({30, 1}, {FrameTimes(25, 240)}) == 30.0);  // The rest of the video may be faster.
    CHECK(choose({30, 1}, {FrameTimes(60, 240)}) == 60.0);
    CHECK(choose({30, 1}, {FrameTimes(24 * ntsc, 240)}, true) == 24000 / 1001.0);
    // Slow motion is divided evenly to a rate encoders accept.
    CHECK(choose({240, 1}, {FrameTimes(240, 240, false)}) == 120.0);
    CHECK(choose({180, 1}, {FrameTimes(180, 240, false)}) == 90.0);
    CHECK(choose({300, 1}, {FrameTimes(300, 240, false)}) == 150.0);
    CHECK(choose({480, 1}, {}) == 160.0);
    // Variable rate: the fast parts decide, wherever they are, and frames stored out of order do not matter.
    std::vector<LONGLONG> dropped = FrameTimes(60, 240);
    for (size_t i = dropped.size() - 1; i > 0; --i) {
        if (i % 7 == 3 || i % 11 == 5) dropped.erase(dropped.begin() + static_cast<ptrdiff_t>(i));
    }
    for (size_t i = 4; i < dropped.size(); i += 4) std::swap(dropped[i], dropped[i - 2]);
    CHECK(choose({62500, 1473}, {dropped}) == 60.0);
    CHECK(choose({30, 1}, {FrameTimes(5, 240), FrameTimes(60, 120), FrameTimes(60, 120)}) == 60.0);
    // With every frame at hand none is lost, however late the video speeds up.
    auto after = [](std::vector<LONGLONG> times, const std::vector<LONGLONG>& more) {
        const LONGLONG start = times.back() + times[1] - times[0];
        for (const LONGLONG time : more) times.push_back(start + time);
        return times;
    };
    CHECK(choose({30, 1}, {after(FrameTimes(10, 300), FrameTimes(30, 900))}, true) == 30.0);
    CHECK(choose({30, 1}, {after(FrameTimes(15, 250), FrameTimes(60, 120))}, true) == 60.0);
    CHECK(choose({15, 1}, {after(FrameTimes(30, 300), FrameTimes(60, 300))}, true) == 60.0);
    CHECK(choose({15, 2}, {after(FrameTimes(10, 5000), FrameTimes(30, 20))}, true) == 30.0);
    CHECK(choose({40, 1}, {after(FrameTimes(30, 300), FrameTimes(120, 300))}, true) == 120.0);
    CHECK(Near(choose({14178, 1000}, {after(FrameTimes(24, 120), FrameTimes(30, 150))}, true), 30.0, 0.05));
    CHECK(choose({30, 1}, {FrameTimes(60, 2)}, true) == 60.0);
    // Two frames together by accident are not worth 120 frames per second.
    std::vector<LONGLONG> accident = FrameTimes(30, 300);
    accident.insert(accident.begin() + 100, accident[99] + kSecond / 1000);
    CHECK(choose({30, 1}, {accident}, true) == 30.0);
    // Nor is a frame that comes late now and then, or where clips are joined.
    for (const double rate : {24.0, 25.0, 30.0, 30 * ntsc, 60.0}) {
        for (const size_t count : {size_t{90}, size_t{900}}) {
            std::vector<LONGLONG> late = FrameTimes(rate, static_cast<int>(count), false);
            for (size_t i = count / 2; i < count; i += 250) {
                late[i] += static_cast<LONGLONG>(0.65 * kSecond / rate);
            }
            CHECK(Near(choose({static_cast<UINT32>(std::lround(rate * 1000)), 1000}, {late}, true), rate, 0.001));
        }
    }
    CHECK(choose({30, 1}, {after(FrameTimes(30, 200), FrameTimes(30, 200))}, true) == 30.0);
    // When they are many, a multiple of the pace keeps the motion even.
    for (const double rate : {24.0, 25.0, 30.0}) {
        std::vector<LONGLONG> late = FrameTimes(rate, 300, false);
        for (size_t i = 20; i < late.size(); i += 30) late[i] += static_cast<LONGLONG>(0.6 * kSecond / rate);
        CHECK(choose({static_cast<UINT32>(rate), 1}, {late}, true) == 2 * rate);
    }
    // Too little to tell.
    CHECK(choose({30, 1}, {}) == 30.0);
    CHECK(choose({30, 1}, {{0, 0, 0}}) == 30.0);
    CHECK(choose({30, 1}, {{0, 0, 0}}, true) == 30.0);
    CHECK(choose({30, 1}, {{}}, true) == 30.0);
}

void Append(std::vector<BYTE>& to, const std::vector<BYTE>& bytes) { to.insert(to.end(), bytes.begin(), bytes.end()); }

std::vector<BYTE> BigEndian(uint64_t value, int size) {
    std::vector<BYTE> bytes;
    for (int i = size - 1; i >= 0; --i) bytes.push_back(static_cast<BYTE>(value >> 8 * i));
    return bytes;
}

// Writes a silent WebM whose frames, shown at the given milliseconds, carry their
// number. A WebP picture is a VP8 key frame, so no video encoder is needed.
constexpr int kCodeBits = 12;
constexpr int kCodeCell = 32;
void MakeNumberedWebM(const std::wstring& path, const std::vector<int>& times, bool duration, int defaultDuration) {
    auto element = [](uint32_t id, const std::vector<BYTE>& data) {
        const int idSize = id > 0xFFFFFF ? 4 : id > 0xFFFF ? 3 : id > 0xFF ? 2 : 1;
        std::vector<BYTE> bytes = BigEndian(id, idSize);
        Append(bytes, BigEndian(0x0100000000000000ull | data.size(), 8));
        Append(bytes, data);
        return bytes;
    };
    auto number = [&](uint32_t id, uint64_t value) { return element(id, BigEndian(value, 8)); };
    auto text = [&](uint32_t id, std::string_view value) { return element(id, {value.begin(), value.end()}); };
    auto join = [](std::initializer_list<std::vector<BYTE>> parts) {
        std::vector<BYTE> all;
        for (const std::vector<BYTE>& part : parts) Append(all, part);
        return all;
    };
    constexpr int kWidth = kCodeCell * 4;
    constexpr int kHeight = kCodeCell * 3;

    std::vector<BYTE> info = join({number(0x2AD7B1, 1000000), text(0x4D80, "Iris"), text(0x5741, "Iris")});
    if (duration) Append(info, element(0x4489, BigEndian(std::bit_cast<uint64_t>(times.back() + 33.0), 8)));
    std::vector<BYTE> track = join({number(0xD7, 1), number(0x73C5, 1), number(0x83, 1), text(0x86, "V_VP8"),
                                    element(0xE0, join({number(0xB0, kWidth), number(0xBA, kHeight)}))});
    if (defaultDuration) Append(track, number(0x23E383, static_cast<uint64_t>(defaultDuration)));
    std::vector<BYTE> segment = join({element(0x1549A966, info), element(0x1654AE6B, element(0xAE, track))});

    std::vector<BYTE> pixels(kWidth * kHeight * 3);
    for (size_t frame = 0; frame < times.size(); ++frame) {
        for (int y = 0; y < kHeight; ++y) {
            for (int x = 0; x < kWidth * 3; ++x) {
                const int bit = y / kCodeCell * 4 + x / 3 / kCodeCell;
                pixels[static_cast<size_t>(y) * kWidth * 3 + x] = frame >> bit & 1 ? 230 : 25;
            }
        }
        uint8_t* webp = nullptr;
        const size_t size = WebPEncodeBGR(pixels.data(), kWidth, kHeight, kWidth * 3, 60, &webp);
        CHECK(size > 20 && std::memcmp(webp + 12, "VP8 ", 4) == 0);
        std::vector<BYTE> block = {0x81, 0, 0, 0x80};
        UINT32 length = 0;
        std::memcpy(&length, webp + 16, 4);
        block.insert(block.end(), webp + 20, webp + 20 + length);
        WebPFree(webp);
        Append(segment, element(0x1F43B675, join({number(0xE7, static_cast<uint64_t>(times[frame])),
                                                  element(0xA3, block)})));
    }
    const std::vector<BYTE> file = join({element(0x1A45DFA3, join({number(0x4286, 1), number(0x42F7, 1),
                                                                   number(0x42F2, 4), number(0x42F3, 8),
                                                                   text(0x4282, "webm"), number(0x4287, 2),
                                                                   number(0x4285, 2)})),
                                         element(0x18538067, segment)});
    WriteBytes(path, file.data(), file.size());
}

// The numbers of the frames in a video, in the order they are shown.
std::vector<int> FrameNumbers(const std::wstring& path) {
    MediaFoundationScope mediaFoundation;
    ComPtr<IMFSourceReader> reader;
    ComPtr<IMFMediaType> type;
    CHECK_HR(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader));
    CHECK_HR(MFCreateMediaType(&type));
    CHECK_HR(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    CHECK_HR(type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
    const DWORD stream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    CHECK_HR(reader->SetCurrentMediaType(stream, nullptr, type.Get()));
    CHECK_HR(reader->GetCurrentMediaType(stream, &type));
    UINT32 width = 0, height = 0;
    CHECK_HR(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height));
    std::vector<int> numbers;
    for (DWORD flags = 0; !(flags & MF_SOURCE_READERF_ENDOFSTREAM);) {
        ComPtr<IMFSample> sample;
        CHECK_HR(reader->ReadSample(stream, 0, nullptr, &flags, nullptr, &sample));
        if (!sample) continue;
        ComPtr<IMFMediaBuffer> buffer;
        BYTE* data = nullptr;
        CHECK_HR(sample->ConvertToContiguousBuffer(&buffer));
        CHECK_HR(buffer->Lock(&data, nullptr, nullptr));
        int number = 0;
        for (int bit = 0; bit < kCodeBits; ++bit) {
            const size_t x = bit % 4 * kCodeCell + kCodeCell / 2;
            const size_t y = bit / 4 * kCodeCell + kCodeCell / 2;
            if (data[y * width + x] > 125) number |= 1 << bit;
        }
        buffer->Unlock();
        numbers.push_back(number);
    }
    return numbers;
}

TEST(VideosThatSpeedUpKeepTheirFrames) {
    TempDir dir;
    auto speeds = [](std::initializer_list<std::pair<int, int>> parts) {  // Frames per second and frames.
        std::vector<int> times;
        double time = 0;
        for (const auto& [fps, frames] : parts) {
            for (int i = 0; i < frames; ++i, time += 1000.0 / fps) times.push_back(static_cast<int>(time + 0.5));
        }
        return times;
    };
    const struct {
        std::vector<int> times;
        double seconds;
    } cases[] = {
        {speeds({{10, 250}, {30, 300}}), 35.0},  // Slow for longer than a sample of the start.
        {speeds({{15, 250}, {60, 60}}), 17.7},
        {speeds({{60, 2}}), 0.0},
    };
    for (const auto& test : cases) {
        for (const bool duration : {true, false}) {
            for (const int defaultDuration : {0, 33333333}) {
                const std::wstring source = dir / L"recording.webm";
                MakeNumberedWebM(source, test.times, duration, defaultDuration);
                const iris::FileResult result = Convert(source, Format::Mp4);
                CHECK_HR(result.error);
                std::vector<int> shown = FrameNumbers(result.outputPath);
                CHECK(std::is_sorted(shown.begin(), shown.end()));
                shown.erase(std::unique(shown.begin(), shown.end()), shown.end());
                // Media Foundation itself loses one frame at the beginning when a file
                // tells neither its duration nor its rate.
                CHECK(shown.size() + 1 >= test.times.size() && shown.back() + 1 == static_cast<int>(test.times.size()));
                CHECK(Near(Probe(result.outputPath).seconds, test.seconds, 0.15));
                CHECK(DeleteFileW(result.outputPath.c_str()));
            }
        }
    }
}

struct EditEntry {
    double seconds;
    double mediaTime;  // Negative: nothing is shown.
    double rate = 1.0;
};

// Rewrites the edit list of the video or audio track of an MP4 file.
void SetEdits(const std::wstring& path, const char* handler, const std::vector<EditEntry>& edits) {
    using Boxes = std::vector<std::pair<std::string, std::vector<BYTE>>>;
    auto get32 = [](const std::vector<BYTE>& bytes, size_t at) {
        return UINT32{bytes[at]} << 24 | bytes[at + 1] << 16 | bytes[at + 2] << 8 | bytes[at + 3];
    };
    auto split = [&](const std::vector<BYTE>& bytes) {
        Boxes boxes;
        for (size_t at = 0; at + 8 <= bytes.size();) {
            size_t size = get32(bytes, at);
            size_t header = 8;
            if (size == 1) {
                size = get32(bytes, at + 12);
                header = 16;
            }
            CHECK(size >= header && at + size <= bytes.size());
            boxes.emplace_back(std::string(bytes.begin() + at + 4, bytes.begin() + at + 8),
                               std::vector<BYTE>(bytes.begin() + at + header, bytes.begin() + at + size));
            at += size;
        }
        return boxes;
    };
    auto pack = [](const Boxes& boxes) {
        std::vector<BYTE> bytes;
        for (const auto& [type, data] : boxes) {
            Append(bytes, BigEndian(data.size() + 8, 4));
            Append(bytes, {type.begin(), type.end()});
            Append(bytes, data);
        }
        return bytes;
    };
    auto find = [](Boxes& boxes, const char* type) -> std::vector<BYTE>& {
        for (auto& [name, data] : boxes) {
            if (name == type) return data;
        }
        throw Failure{std::string("no box ") + type};
    };

    const std::vector<BYTE> file = ReadBytes(path);
    Boxes boxes = split(file);
    // Only the last box may change its size: the others hold the frames.
    CHECK(boxes.back().first == "moov");
    const size_t start = file.size() - boxes.back().second.size() - 8;
    Boxes movie = split(boxes.back().second);
    const UINT32 movieScale = get32(find(movie, "mvhd"), find(movie, "mvhd")[0] ? 20 : 12);
    for (auto& [type, data] : movie) {
        if (type != "trak") continue;
        Boxes track = split(data);
        Boxes media = split(find(track, "mdia"));
        const std::vector<BYTE>& kind = find(media, "hdlr");
        if (std::memcmp(kind.data() + 8, handler, 4) != 0) continue;
        const UINT32 scale = get32(find(media, "mdhd"), find(media, "mdhd")[0] ? 20 : 12);
        std::vector<BYTE> list = BigEndian(edits.size(), 8);
        for (const EditEntry& edit : edits) {
            Append(list, BigEndian(static_cast<UINT32>(edit.seconds * movieScale), 4));
            Append(list, BigEndian(edit.mediaTime < 0 ? 0xFFFFFFFF : static_cast<UINT32>(edit.mediaTime * scale), 4));
            Append(list, BigEndian(static_cast<UINT32>(edit.rate * 65536), 4));
        }
        std::erase_if(track, [](const auto& box) { return box.first == "edts"; });
        track.insert(track.begin() + 1, {"edts", pack({{"elst", list}})});
        data = pack(track);
    }
    std::vector<BYTE> edited(file.begin(), file.begin() + start);
    Append(edited, pack({{"moov", pack(movie)}}));
    WriteBytes(path, edited.data(), edited.size());
}

// When the first and the last sample of a kind start, in seconds.
std::pair<double, double> SampleSpan(const std::wstring& path, bool video) {
    MediaFoundationScope mediaFoundation;
    ComPtr<IMFSourceReader> reader;
    CHECK_HR(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader));
    const DWORD stream = static_cast<DWORD>(video ? MF_SOURCE_READER_FIRST_VIDEO_STREAM
                                                  : MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    CHECK_HR(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE));
    CHECK_HR(reader->SetStreamSelection(stream, TRUE));
    std::pair<double, double> span{-1, -1};
    for (DWORD flags = 0; !(flags & MF_SOURCE_READERF_ENDOFSTREAM);) {
        LONGLONG time = 0;
        ComPtr<IMFSample> sample;
        CHECK_HR(reader->ReadSample(stream, 0, nullptr, &flags, &time, &sample));
        if (!sample) continue;
        if (span.first < 0) span.first = static_cast<double>(time) / kSecond;
        span.second = static_cast<double>(time) / kSecond;
    }
    return span;
}

TEST(EditListsAreFollowed) {
    TempDir dir;
    const std::wstring original = dir / L"original.mp4";
    MakeVideo(original, {.fps = 10, .frames = 40});
    const std::wstring source = dir / L"edited.mov";
    auto edit = [&](const std::vector<EditEntry>& video, const std::vector<EditEntry>& audio) {
        CHECK(CopyFileW(original.c_str(), source.c_str(), FALSE));
        SetEdits(source, "vide", video);
        SetEdits(source, "soun", audio);
    };

    edit({{4, 0}}, {{1.5, -1}, {2.5, 0}});  // The sound starts later.
    iris::FileResult result = Convert(source, Format::Mp4);
    CHECK_HR(result.error);
    CHECK(Near(SampleSpan(result.outputPath, true).first, 0.0, 0.01));
    CHECK(Near(SampleSpan(result.outputPath, true).second, 3.9, 0.01));
    CHECK(Near(SampleSpan(result.outputPath, false).first, 1.5, 0.05));
    CHECK(Near(SampleSpan(result.outputPath, false).second, 4.0, 0.06));

    edit({{2, 1}}, {{2, 1}});  // Trimmed at both ends.
    result = Convert(source, Format::Mp4);
    CHECK_HR(result.error);
    CHECK(Near(SampleSpan(result.outputPath, true).first, 0.0, 0.01));
    CHECK(Near(SampleSpan(result.outputPath, true).second, 1.9, 0.01));
    CHECK(Near(SampleSpan(result.outputPath, false).second, 2.0, 0.06));
    result = Convert(source, Format::Wav);
    CHECK_HR(result.error);
    CHECK(Near(Probe(result.outputPath).seconds, 2.0, 0.001));

    edit({{1, 0}, {1, 3}}, {{1, 0}, {1, 3}});  // A piece cut out of the middle.
    result = Convert(source, Format::Mp4);
    CHECK_HR(result.error);
    CHECK(Near(SampleSpan(result.outputPath, true).second, 1.9, 0.01));
    CHECK(Near(SampleSpan(result.outputPath, false).second, 2.0, 0.06));

    // Anything else is refused, not converted wrong.
    edit({{4, 0, 0.5}}, {{4, 0}});
    CHECK(Convert(source, Format::Mp4).error == iris::kErrorEditedVideo);
    CHECK(Convert(source, Format::Gif).error == iris::kErrorEditedVideo);
    CHECK_HR(Convert(source, Format::M4a).error);  // The sound is as it was.
    edit({{1, 2}, {1, 0}}, {{2, 0}});
    CHECK(Convert(source, Format::Mp4).error == iris::kErrorEditedVideo);
}

TEST(DamagedMovIndexesAreRejected) {
    TempDir dir;
    MakeVideo(dir / L"good.mp4", {.frames = 5});
    const std::vector<BYTE> good = ReadBytes(dir / L"good.mp4");
    iris::MovIndex index;
    CHECK(iris::ReadMovIndex(dir / L"good.mp4", index));
    CHECK(index.tracks.size() == 2);
    // Whatever is wrong with the index, reading it must end and stay inside it.
    for (size_t at = good.size() - std::min<size_t>(good.size(), 1500); at < good.size(); at += 3) {
        std::vector<BYTE> bad = good;
        bad[at] ^= 0xFF;
        WriteBytes(dir / L"bad.mp4", bad.data(), bad.size());
        iris::MovIndex ignored;
        iris::ReadMovIndex(dir / L"bad.mp4", ignored);
    }
    CHECK(!iris::ReadMovIndex(dir / L"missing.mp4", index));
}

TEST(OnlyTheVideoThatIsUsedIsMeasured) {
    // A small file can have many tracks and say that each has millions of frames.
    auto box = [](const char* type, const std::vector<BYTE>& data) {
        std::vector<BYTE> bytes = BigEndian(data.size() + 8, 4);
        bytes.insert(bytes.end(), type, type + 4);
        Append(bytes, data);
        return bytes;
    };
    auto join = [](std::vector<std::vector<BYTE>> parts) {
        std::vector<BYTE> bytes;
        for (const std::vector<BYTE>& part : parts) Append(bytes, part);
        return bytes;
    };
    const std::vector<BYTE> scale = join({std::vector<BYTE>(12), BigEndian(600, 4), std::vector<BYTE>(8)});
    auto video = [&](uint32_t frames) {
        const std::vector<BYTE> times = box("stts", join({BigEndian(1, 8), BigEndian(frames, 4), BigEndian(20, 4)}));
        const std::vector<BYTE> handler = join({std::vector<BYTE>(8), {'v', 'i', 'd', 'e'}, std::vector<BYTE>(13)});
        return box("trak", box("mdia", join({box("mdhd", scale), box("hdlr", handler),
                                             box("minf", box("stbl", times))})));
    };
    std::vector<BYTE> movie = box("mvhd", scale);
    for (int i = 0; i < 40; ++i) Append(movie, video(19999999));
    Append(movie, video(7));
    const std::vector<BYTE> file = join({box("ftyp", {'q', 't', ' ', ' ', 0, 0, 0, 0}), box("moov", movie)});
    TempDir dir;
    WriteBytes(dir / L"many.mov", file.data(), file.size());
    iris::MovIndex index;
    CHECK(iris::ReadMovIndex(dir / L"many.mov", index) && index.tracks.size() == 41);
    for (size_t i = 0; i < 40; ++i) CHECK(index.tracks[i].frameTimes.empty());
    CHECK(index.tracks.back().frameTimes.size() == 7);
}

// CRC-32 of the tables of a transport stream.
uint32_t TransportChecksum(const std::vector<BYTE>& data) {
    uint32_t crc = 0xFFFFFFFF;
    for (const BYTE byte : data) {
        for (int bit = 7; bit >= 0; --bit) {
            const bool flip = (crc >> 31 ^ (byte >> bit & 1)) != 0;
            crc = crc << 1 ^ (flip ? 0x04C11DB7 : 0);
        }
    }
    return crc;
}

constexpr int kMapPid = 0x1000;
constexpr int kAudioPid = 0x101;

// Writes a transport stream with one audio track, listed with the given type (0:
// not listed), and optionally the 4-byte times that M2TS files put before each packet.
void MakeTransportStream(const std::wstring& path, bool blurayTimes, BYTE type,
                         const std::vector<std::vector<BYTE>>& frames, int samplesPerFrame,
                         const std::vector<BYTE>& descriptors = {}) {
    std::vector<BYTE> file;
    BYTE counters[3] = {};
    // Splits a table or an audio frame into packets, with padding before the end.
    auto add = [&](int pid, BYTE& counter, const std::vector<BYTE>& data, int64_t clock) {
        for (size_t at = 0; at < data.size();) {
            std::vector<BYTE> extra;  // The adaptation field, without its size.
            if (at == 0 && clock >= 0) {
                extra = {0x10};
                Append(extra, BigEndian(static_cast<uint64_t>(clock) << 15 | 0x7E00, 6));
            }
            size_t space = 184 - (extra.empty() ? 0 : extra.size() + 1);
            const size_t size = std::min(space, data.size() - at);
            const bool field = !extra.empty() || size < space;
            if (size < space && extra.empty()) {
                --space;
                if (size < space) extra.push_back(0), --space;
            }
            extra.resize(extra.size() + (space - size), 0xFF);
            if (blurayTimes) Append(file, {0, 0, 0, 0});
            Append(file, {0x47, static_cast<BYTE>((at == 0 ? 0x40 : 0) | pid >> 8), static_cast<BYTE>(pid),
                          static_cast<BYTE>((field ? 0x30 : 0x10) | (counter++ & 15))});
            if (field) file.push_back(static_cast<BYTE>(extra.size()));
            Append(file, extra);
            file.insert(file.end(), data.begin() + static_cast<ptrdiff_t>(at),
                        data.begin() + static_cast<ptrdiff_t>(at + size));
            at += size;
        }
    };
    auto table = [](std::vector<BYTE> section) {
        section[2] = static_cast<BYTE>(section.size() - 3 + 4);  // The length counts the checksum.
        Append(section, BigEndian(TransportChecksum(section), 4));
        section.insert(section.begin(), 0);
        section.resize(184, 0xFF);
        return section;
    };
    std::vector<BYTE> map = {2, 0xB0, 0, 0, 1, 0xC1, 0, 0, 0xE1, 1, 0xF0, 0};
    if (type) {
        Append(map, {type, 0xE1, 1, 0xF0, static_cast<BYTE>(descriptors.size())});
        Append(map, descriptors);
    }
    for (size_t i = 0; i < std::max<size_t>(frames.size(), 5); ++i) {
        if (i % 10 == 0) {
            add(0, counters[0], table({0, 0xB0, 0, 0, 1, 0xC1, 0, 0, 0, 1, 0xF0, 0}), -1);
            add(kMapPid, counters[1], table(map), -1);
        }
        if (i >= frames.size()) continue;
        const int64_t time = 90000 + static_cast<int64_t>(i) * samplesPerFrame * 90000 / 48000;
        std::vector<BYTE> pes = {0, 0, 1, 0xC0};
        Append(pes, BigEndian(frames[i].size() + 8, 2));
        Append(pes, {0x80, 0x80, 5, static_cast<BYTE>(0x21 | (time >> 29 & 14))});
        Append(pes, BigEndian((time >> 15 & 0x7FFF) << 1 | 1, 2));
        Append(pes, BigEndian((time & 0x7FFF) << 1 | 1, 2));
        Append(pes, frames[i]);
        add(kAudioPid, counters[2], pes, time - 9000);
    }
    while (file.size() < 192 * 5) {
        if (blurayTimes) Append(file, {0, 0, 0, 0});
        Append(file, {0x47, 0x1F, 0xFF, 0x10});
        file.resize(file.size() + 184, 0xFF);
    }
    WriteBytes(path, file.data(), file.size());
}

// The compressed frames of an audio file.
std::vector<std::vector<BYTE>> CompressedFrames(const std::wstring& path) {
    MediaFoundationScope mediaFoundation;
    ComPtr<IMFSourceReader> reader;
    CHECK_HR(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader));
    std::vector<std::vector<BYTE>> frames;
    for (;;) {
        DWORD flags = 0;
        ComPtr<IMFSample> sample;
        CHECK_HR(reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, nullptr, &flags,
                                    nullptr, &sample));
        if (sample) {
            ComPtr<IMFMediaBuffer> buffer;
            BYTE* data = nullptr;
            DWORD size = 0;
            CHECK_HR(sample->ConvertToContiguousBuffer(&buffer));
            CHECK_HR(buffer->Lock(&data, nullptr, &size));
            frames.emplace_back(data, data + size);
            buffer->Unlock();
        }
        if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)) return frames;
    }
}

TEST(AudioOfTransportStreamsIsFound) {
    TempDir dir;
    const std::vector<std::vector<BYTE>> aac(12, {0xFF, 0xF1, 0x4C, 0x80, 1, 2, 3});
    const std::vector<std::vector<BYTE>> mpeg(12, {0xFF, 0xFB, 0x94, 0x64, 1, 2, 3});
    auto read = [&](bool blurayTimes, BYTE type, const std::vector<std::vector<BYTE>>& frames,
                    const std::vector<BYTE>& descriptors = {}) {
        MakeTransportStream(dir / L"clip.m2ts", blurayTimes, type, frames, 1024, descriptors);
        iris::TransportStream stream;
        CHECK(iris::ReadTransportStream(dir / L"clip.m2ts", stream));
        CHECK(stream.packetStep == (blurayTimes ? 192u : 188u) && stream.packetStart == (blurayTimes ? 4u : 0u));
        return stream;
    };
    for (const bool times : {false, true}) {
        CHECK(!read(times, 0, {}).audio);
        CHECK(read(times, 0x0F, {}).audio);
        CHECK(read(times, 0x81, {}).audio);
        CHECK(read(times, 0x0F, aac).hiddenAacPid == -1);  // Listed as it should be.
        // Private data: subtitles, or audio that only its own packets or a descriptor tell about.
        CHECK(!read(times, 0x06, {}).audio);
        CHECK(read(times, 0x06, {}, {0x05, 4, 'O', 'p', 'u', 's'}).audio);
        CHECK(read(times, 0x06, mpeg).audio);
        CHECK(read(times, 0x06, mpeg).hiddenAacPid == -1);
        const iris::TransportStream hidden = read(times, 0x06, aac);
        CHECK(hidden.audio && hidden.hiddenAacPid == kAudioPid && hidden.mapPid == kMapPid);

        // Seen through ShowHiddenAac, the file is the one that lists it well.
        std::vector<BYTE> shown = ReadBytes(dir / L"clip.m2ts");
        MakeTransportStream(dir / L"listed.m2ts", times, 0x0F, aac, 1024);
        for (size_t at = static_cast<size_t>(hidden.packetStart); at + 188 <= shown.size(); at += hidden.packetStep) {
            BYTE packet[iris::kTransportPacketSize];
            std::memcpy(packet, shown.data() + at, sizeof(packet));
            iris::ShowHiddenAac(hidden, packet);
            std::memcpy(shown.data() + at, packet, sizeof(packet));
        }
        CHECK(shown == ReadBytes(dir / L"listed.m2ts"));
    }

    // Damaged files: nothing outside the packets is read, and a damaged list stays as it is.
    read(false, 0x06, aac);
    const std::vector<BYTE> good = ReadBytes(dir / L"clip.m2ts");
    const iris::TransportStream stream = read(false, 0x06, aac);
    for (size_t at = 1; at < 188 * 3; ++at) {
        for (const BYTE value : {BYTE{0}, BYTE{0xFF}}) {
            std::vector<BYTE> bad = good;
            if (bad[at] == value) continue;
            bad[at] = value;
            WriteBytes(dir / L"bad.m2ts", bad.data(), bad.size());
            iris::TransportStream ignored;
            iris::ReadTransportStream(dir / L"bad.m2ts", ignored);
            BYTE packet[iris::kTransportPacketSize];
            std::memcpy(packet, bad.data() + 188, sizeof(packet));
            iris::ShowHiddenAac(stream, packet);
            if (at >= 188 + 5 && at < 188 + 5 + 21) CHECK(std::memcmp(packet, bad.data() + 188, sizeof(packet)) == 0);
        }
    }
    MakeVideo(dir / L"clip.mp4", {.frames = 5});
    iris::TransportStream none;
    CHECK(!iris::ReadTransportStream(dir / L"clip.mp4", none) && !none.audio);
}

TEST(AudioOfTransportStreamsIsConverted) {
    TempDir dir;
    MakeWav(dir / L"tone.wav", 48000, 2, 48000 * 2);
    CHECK(Convert(dir / L"tone.wav", Format::M4a).outcome == Outcome::Converted);
    CHECK(Convert(dir / L"tone.wav", Format::Mp3).outcome == Outcome::Converted);
    std::vector<std::vector<BYTE>> aac = CompressedFrames(dir / L"tone.m4a");
    for (std::vector<BYTE>& frame : aac) {
        const size_t size = frame.size() + 7;
        const std::vector<BYTE> header = {0xFF, 0xF1, 0x4C, static_cast<BYTE>(0x80 | size >> 11),
                                          static_cast<BYTE>(size >> 3), static_cast<BYTE>(size << 5 | 0x1F), 0xFC};
        frame.insert(frame.begin(), header.begin(), header.end());
    }
    // AAC, also where it is listed as private data.
    for (const BYTE type : {BYTE{0x0F}, BYTE{0x06}}) {
        for (const bool times : {false, true}) {
            const std::wstring name = (type == 6 ? L"hidden" : L"listed") + std::wstring(times ? L"192" : L"188");
            MakeTransportStream(dir / (name + L".m2ts").c_str(), times, type, aac, 1024);
            CHECK(Convert(dir / (name + L".m2ts").c_str(), Format::Wav).outcome == Outcome::Converted);
            CHECK(Near(Probe(dir / (name + L".wav").c_str()).seconds, 2.0, 0.1));
        }
    }
    CHECK(ReadBytes(dir / L"hidden192.wav") == ReadBytes(dir / L"listed192.wav"));

    // MP3 listed as AAC: Windows offers the track and then gives nothing. That is not
    // a converted file.
    MakeTransportStream(dir / L"empty.mts", false, 0x0F, CompressedFrames(dir / L"tone.mp3"), 1152);
    CHECK(Probe(dir / L"empty.mts").audio);
    for (const Format format : {Format::Wav, Format::M4a, Format::Mp3}) {
        const iris::FileResult empty = Convert(dir / L"empty.mts", format);
        CHECK(empty.outcome == Outcome::Failed && empty.error == iris::kErrorUnreadableAudio);
    }
    // Silence and very short sounds are sound.
    MakeWav(dir / L"short.wav", 48000, 2, 100);
    CHECK(Convert(dir / L"short.wav", Format::M4a).outcome == Outcome::Converted);
    std::vector<BYTE> silence = ReadBytes(dir / L"tone.wav");
    std::fill(silence.begin() + 44, silence.end(), BYTE{0});
    WriteBytes(dir / L"silence.wav", silence.data(), silence.size());
    CHECK(Convert(dir / L"silence.wav", Format::Mp3).outcome == Outcome::Converted);
}

// A memory stream whose nth write fails once, like a disk that is full for a moment.
class FlakyStream final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IStream> {
public:
    explicit FlakyStream(int failingWrite) : failingWrite_(failingWrite) {
        stream_.Attach(SHCreateMemStream(nullptr, 0));
    }
    int writes() const { return writes_; }
    IFACEMETHODIMP Write(const void* data, ULONG size, ULONG* written) override {
        if (++writes_ == failingWrite_) return STG_E_MEDIUMFULL;
        return stream_->Write(data, size, written);
    }
    IFACEMETHODIMP Read(void* data, ULONG size, ULONG* read) override { return stream_->Read(data, size, read); }
    IFACEMETHODIMP Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* position) override {
        return stream_->Seek(move, origin, position);
    }
    IFACEMETHODIMP SetSize(ULARGE_INTEGER size) override { return stream_->SetSize(size); }
    IFACEMETHODIMP CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override { return E_NOTIMPL; }
    IFACEMETHODIMP Commit(DWORD) override { return S_OK; }
    IFACEMETHODIMP Revert() override { return E_NOTIMPL; }
    IFACEMETHODIMP LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP Stat(STATSTG* stat, DWORD flags) override { return stream_->Stat(stat, flags); }
    IFACEMETHODIMP Clone(IStream**) override { return E_NOTIMPL; }

private:
    ComPtr<IStream> stream_;
    int failingWrite_;
    std::atomic<int> writes_{0};
};

TEST(LostWritesAreReported) {
    TempDir dir;
    MakeWav(dir / L"tone.wav", 48000, 2, 48000 * 5);
    const auto healthy = Microsoft::WRL::Make<FlakyStream>(0);
    CHECK_HR(iris::ConvertMedia(dir / L"tone.wav", Format::M4a, healthy.Get(), {}));
    const int writes = healthy->writes();
    CHECK(writes > 0);
    for (int failing = 1; failing <= writes; failing += std::max(1, writes / 5)) {
        const auto flaky = Microsoft::WRL::Make<FlakyStream>(failing);
        CHECK(iris::ConvertMedia(dir / L"tone.wav", Format::M4a, flaky.Get(), {}) == STG_E_MEDIUMFULL ||
              flaky->writes() < failing);
    }
}

TEST(LongPathsForVideoAndAudio) {
    TempDir dir;
    MakeVideo(dir / L"clip.mov", {});
    std::wstring folder = dir.path();
    while (folder.size() < 300) {
        folder += L"\\a-rather-long-folder-name-for-testing";
        CHECK(CreateDirectoryW(iris::ToApiPath(folder).c_str(), nullptr));
    }
    const std::wstring source = folder + L"\\clip.mov";
    CHECK(source.size() > MAX_PATH);
    CHECK(CopyFileW((dir / L"clip.mov").c_str(), iris::ToApiPath(source).c_str(), TRUE));
    for (Format format : {Format::Mp4, Format::Mp3, Format::Gif}) {
        const iris::FileResult result = Convert(source, format);
        CHECK(result.outcome == Outcome::Converted);
        CHECK(Exists(result.outputPath));
    }
}

TEST(LongVideoToGifFails) {
    TempDir dir;
    VideoSpec spec;
    spec.width = 64;
    spec.height = 48;
    spec.fps = 1;
    spec.frames = 62;
    spec.audio = false;
    MakeVideo(dir / L"long.mp4", spec);
    const iris::FileResult result = Convert(dir / L"long.mp4", Format::Gif);
    CHECK(result.outcome == Outcome::Failed && result.error == iris::kErrorTooLongForGif);
    CHECK(dir.Files().size() == 1);
}

TEST(MissingStreamsFailCleanly) {
    TempDir dir;
    VideoSpec spec;
    spec.audio = false;
    MakeVideo(dir / L"silent.mp4", spec);
    MakeWav(dir / L"tone.wav", 48000, 2, 4800);
    const iris::FileResult noAudio = Convert(dir / L"silent.mp4", Format::Mp3);
    CHECK(noAudio.outcome == Outcome::Failed && noAudio.error == iris::kErrorNoAudio);
    CHECK(Convert(dir / L"silent.mp4", Format::Wav).error == iris::kErrorNoAudio);
    CHECK(Convert(dir / L"tone.wav", Format::Mp4).error == iris::kErrorWrongKind);
    CHECK(Convert(dir / L"tone.wav", Format::Gif).error == iris::kErrorWrongKind);
    CHECK(Convert(dir / L"silent.mp4", Format::Png).error == iris::kErrorWrongKind);
    SaveImage(Quadrants(8, 8).Get(), Format::Png, dir / L"photo.png");
    CHECK(Convert(dir / L"photo.png", Format::Mp4).error == iris::kErrorWrongKind);
    CHECK(iris::DescribeError(iris::kErrorWrongKind) == L"The file cannot be converted to that format.");
    CHECK(dir.Files().size() == 3);
}

TEST(CorruptVideoFailsCleanly) {
    TempDir dir;
    MakeVideo(dir / L"good.mp4", {});
    std::vector<BYTE> bytes = ReadBytes(dir / L"good.mp4");
    for (size_t i = 64; i < bytes.size(); i += 7) bytes[i] ^= 0x5A;
    WriteBytes(dir / L"scrambled.mov", bytes.data(), bytes.size());
    const char text[] = "Not a video at all.";
    WriteBytes(dir / L"notes.mkv", text, sizeof(text) - 1);
    for (const wchar_t* name : {L"scrambled.mov", L"notes.mkv"}) {
        for (Format format : {Format::Mp4, Format::Mp3, Format::Gif, Format::Wav}) {
            const iris::FileResult result = Convert(dir / name, format);
            if (result.outcome == Outcome::Converted) {
                CHECK(DeleteFileW(result.outputPath.c_str()));  // Decoders may skip damage; also fine.
            } else {
                CHECK(result.outcome == Outcome::Failed);
                CHECK(!iris::DescribeError(result.error).empty());
            }
        }
    }
    CHECK(dir.Files().size() == 3);  // No temporary files left.
}

TEST(MediaProgressAndCancel) {
    TempDir dir;
    VideoSpec spec;
    spec.frames = 40;
    MakeVideo(dir / L"a.mov", spec);
    MakeVideo(dir / L"b.mov", spec);

    std::atomic<int> reports{0};
    std::atomic<int> lastPermille{0};
    iris::ConvertOptions watch;
    watch.progress = [&](size_t, double progress) {
        ++reports;
        lastPermille = static_cast<int>(progress * 1000);
    };
    const std::vector<iris::FileResult> converted =
        iris::ConvertFiles({dir / L"a.mov", dir / L"b.mov"}, Format::M4a, watch);
    CHECK(converted[0].outcome == Outcome::Converted && converted[1].outcome == Outcome::Converted);
    CHECK(reports > 10);
    CHECK(lastPermille == 1000);

    // Canceling during the first file stops it and skips the second; nothing is left behind.
    std::atomic<bool> cancel{false};
    iris::ConvertOptions stop;
    stop.cancel = &cancel;
    stop.progress = [&](size_t, double progress) {
        if (progress > 0.05) cancel = true;
    };
    const std::vector<iris::FileResult> canceled =
        iris::ConvertFiles({dir / L"a.mov", dir / L"b.mov"}, Format::Mp4, stop);
    CHECK(canceled[0].outcome == Outcome::Canceled && canceled[1].outcome == Outcome::Canceled);
    CHECK(dir.Files().size() == 4);
}

TEST(MixedBatchRoutesEachFile) {
    TempDir dir;
    VideoSpec spec;
    spec.audio = false;
    MakeVideo(dir / L"clip.mp4", spec);
    SaveImage(Quadrants(16, 16).Get(), Format::Png, dir / L"photo.png");
    MakeWav(dir / L"tone.wav", 48000, 2, 4800);
    const std::vector<iris::FileResult> results =
        iris::ConvertFiles({dir / L"clip.mp4", dir / L"photo.png", dir / L"tone.wav"}, Format::Gif);
    CHECK(results[0].outcome == Outcome::Converted && Exists(dir / L"clip.gif"));
    CHECK(results[1].outcome == Outcome::Converted && Exists(dir / L"photo.gif"));
    CHECK(results[2].outcome == Outcome::Failed && results[2].error == iris::kErrorWrongKind);
}

// --- End-to-end tests with Iris.exe ----------------------------------------

DWORD RunWorker(const std::wstring& arguments) {
    std::wstring commandLine = L"\"" + g_worker + L"\" " + arguments;
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    CHECK(CreateProcessW(g_worker.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                         &startup, &process));
    WaitForSingleObject(process.hProcess, 60000);
    DWORD exitCode = 0;
    GetExitCodeProcess(process.hProcess, &exitCode);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return exitCode;
}

TEST(WorkerConvertsArguments) {
    if (g_worker.empty()) return;
    TempDir dir;
    SaveImage(Quadrants(32, 32).Get(), Format::Png, dir / L"a b.png");
    SaveImage(Quadrants(32, 32).Get(), Format::Png, dir / L"c.png");
    CHECK(RunWorker(L"convert jpg \"" + (dir / L"a b.png") + L"\" \"" + (dir / L"c.png") + L"\"") == 0);
    CHECK(Exists(dir / L"a b.jpg") && Exists(dir / L"c.jpg"));
}

TEST(WorkerReadsAndDeletesListFile) {
    if (g_worker.empty()) return;
    TempDir dir;
    std::wstring list;
    for (int i = 0; i < 3; ++i) {
        const std::wstring path = dir / (L"list" + std::to_wstring(i) + L".png");
        SaveImage(Quadrants(16, 16).Get(), Format::Png, path);
        list += path + L"\r\n";
    }
    // Named and placed as the context menu does.
    wchar_t temp[MAX_PATH + 1];
    CHECK(GetTempPathW(ARRAYSIZE(temp), temp) > 0);
    wchar_t name[40];
    wsprintfW(name, L"Iris-%08lx%08lx.txt", GetCurrentProcessId(), GetTickCount());
    const std::wstring ownList = std::wstring(temp) + name;
    WriteBytes(ownList, list.data(), list.size() * sizeof(wchar_t));
    CHECK(RunWorker(L"convert bmp --list \"" + ownList + L"\"") == 0);
    for (int i = 0; i < 3; ++i) CHECK(Exists(dir / (L"list" + std::to_wstring(i) + L".bmp")));
    CHECK(!Exists(ownList));

    // A list written by the user is read too, but it is not Iris's to delete; and
    // neither is a file passed by mistake.
    TempDir listDir;
    WriteBytes(listDir / L"selection.txt", list.data(), list.size() * sizeof(wchar_t));
    CHECK(RunWorker(L"convert tiff --list \"" + (listDir / L"selection.txt") + L"\"") == 0);
    CHECK(Exists(dir / L"list2.tiff") && Exists(listDir / L"selection.txt"));
    WriteBytes(listDir / L"empty.txt", "", 0);
    CHECK(RunWorker(L"convert tiff --list \"" + (listDir / L"empty.txt") + L"\"") == 2);
    CHECK(Exists(listDir / L"empty.txt"));
}

TEST(WorkerConvertsVideo) {
    if (g_worker.empty()) return;
    TempDir dir;
    MakeVideo(dir / L"movie clip.mov", {});
    CHECK(RunWorker(L"convert mp3 \"" + (dir / L"movie clip.mov") + L"\"") == 0);
    CHECK(Probe(dir / L"movie clip.mp3").audio);
}

TEST(WorkerRejectsBadArguments) {
    if (g_worker.empty()) return;
    CHECK(RunWorker(L"") == 2);
    CHECK(RunWorker(L"convert avif C:\\x.png") == 2);
    CHECK(RunWorker(L"delete png C:\\x.png") == 2);
}


// --- Shell extension tests (load the real IrisShell.dll) ------------------

constexpr CLSID kRootCommand = {0x4D8C2E61, 0x7A3B, 0x4F0E, {0x9C, 0x15, 0x2B, 0x6E, 0x8A, 0x1D, 0x3F, 0x47}};

ComPtr<IExplorerCommand> LoadRootCommand() {
    const std::wstring dll = g_worker.substr(0, g_worker.find_last_of(L'\\')) + L"\\IrisShell.dll";
    const HMODULE module = LoadLibraryW(dll.c_str());
    CHECK(module != nullptr);
    using GetClassObject = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
    const auto getClassObject = reinterpret_cast<GetClassObject>(GetProcAddress(module, "DllGetClassObject"));
    CHECK(getClassObject != nullptr);
    ComPtr<IClassFactory> factory;
    CHECK_HR(getClassObject(kRootCommand, IID_PPV_ARGS(&factory)));
    ComPtr<IExplorerCommand> root;
    CHECK_HR(factory->CreateInstance(nullptr, IID_PPV_ARGS(&root)));
    return root;
}

ComPtr<IShellItemArray> ItemArray(const std::vector<std::wstring>& paths) {
    std::vector<PIDLIST_ABSOLUTE> ids;
    for (const std::wstring& path : paths) {
        PIDLIST_ABSOLUTE id = nullptr;
        CHECK_HR(SHParseDisplayName(path.c_str(), nullptr, &id, 0, nullptr));
        ids.push_back(id);
    }
    ComPtr<IShellItemArray> items;
    CHECK_HR(SHCreateShellItemArrayFromIDLists(static_cast<UINT>(ids.size()),
                                               const_cast<PCIDLIST_ABSOLUTE_ARRAY>(ids.data()), &items));
    for (PIDLIST_ABSOLUTE id : ids) CoTaskMemFree(id);
    return items;
}

std::vector<ComPtr<IExplorerCommand>> SubCommands(IExplorerCommand* root) {
    ComPtr<IEnumExplorerCommand> enumerator;
    CHECK_HR(root->EnumSubCommands(&enumerator));
    std::vector<ComPtr<IExplorerCommand>> commands;
    ComPtr<IExplorerCommand> command;
    while (enumerator->Next(1, &command, nullptr) == S_OK) commands.push_back(std::move(command));
    return commands;
}

std::wstring Title(IExplorerCommand* command) {
    PWSTR title = nullptr;
    CHECK_HR(command->GetTitle(nullptr, &title));
    std::wstring result = title;
    CoTaskMemFree(title);
    return result;
}

EXPCMDSTATE State(IExplorerCommand* command, IShellItemArray* items) {
    EXPCMDSTATE state{};
    CHECK_HR(command->GetState(items, FALSE, &state));
    return state;
}

TEST(ShellMenuStructure) {
    if (g_worker.empty()) return;
    const ComPtr<IExplorerCommand> root = LoadRootCommand();
    CHECK(Title(root.Get()) == L"Iris Media \x2014 Convert to...");
    EXPCMDFLAGS flags = 0;
    CHECK_HR(root->GetFlags(&flags));
    CHECK(flags & ECF_HASSUBCOMMANDS);
    const std::vector<ComPtr<IExplorerCommand>> commands = SubCommands(root.Get());
    const wchar_t* expected[] = {L"PNG", L"JPG", L"WebP", L"BMP", L"GIF", L"TIFF",
                                 L"ICO", L"MP4", L"M4A", L"MP3", L"WAV"};
    CHECK(commands.size() == 11);
    for (size_t i = 0; i < commands.size(); ++i) CHECK(Title(commands[i].Get()) == expected[i]);
}

TEST(ShellHidesFormatOfWholeSelection) {
    if (g_worker.empty()) return;
    TempDir dir;
    for (const wchar_t* name : {L"a.png", L"b.PNG", L"c.jpeg"}) {
        SaveImage(Quadrants(8, 8).Get(), name[2] == L'j' ? Format::Jpeg : Format::Png, dir / name);
    }
    const std::vector<ComPtr<IExplorerCommand>> commands = SubCommands(LoadRootCommand().Get());
    const ComPtr<IShellItemArray> pngs = ItemArray({dir / L"a.png", dir / L"b.PNG"});
    const ComPtr<IShellItemArray> mixed = ItemArray({dir / L"a.png", dir / L"c.jpeg"});
    const ComPtr<IShellItemArray> jpeg = ItemArray({dir / L"c.jpeg"});
    CHECK(State(commands[0].Get(), pngs.Get()) == ECS_HIDDEN);   // PNG
    CHECK(State(commands[1].Get(), pngs.Get()) == ECS_ENABLED);  // JPG
    CHECK(State(commands[0].Get(), mixed.Get()) == ECS_ENABLED);
    CHECK(State(commands[1].Get(), mixed.Get()) == ECS_ENABLED);
    CHECK(State(commands[1].Get(), jpeg.Get()) == ECS_HIDDEN);   // .jpeg counts as JPG
}

TEST(ShellShowsFormatsForTheKindOfFile) {
    if (g_worker.empty()) return;
    TempDir dir;
    for (const wchar_t* name : {L"clip.mov", L"clip.mp4", L"song.flac", L"song.mp3", L"photo.png"}) {
        WriteBytes(dir / name, "x", 1);  // The menu only looks at extensions.
    }
    const std::vector<ComPtr<IExplorerCommand>> commands = SubCommands(LoadRootCommand().Get());
    auto visible = [&](const std::vector<std::wstring>& names) {
        std::vector<std::wstring> paths;
        for (const std::wstring& name : names) paths.push_back(dir / name);
        const ComPtr<IShellItemArray> items = ItemArray(paths);
        std::wstring shown;
        for (const ComPtr<IExplorerCommand>& command : commands) {
            if (State(command.Get(), items.Get()) == ECS_ENABLED) shown += Title(command.Get()) + L" ";
        }
        return shown;
    };
    CHECK(visible({L"clip.mov"}) == L"GIF MP4 M4A MP3 WAV ");
    CHECK(visible({L"clip.mp4"}) == L"GIF M4A MP3 WAV ");
    CHECK(visible({L"song.flac"}) == L"M4A MP3 WAV ");
    CHECK(visible({L"song.mp3"}) == L"M4A WAV ");
    CHECK(visible({L"song.mp3", L"photo.png"}) == L"JPG WebP BMP GIF TIFF ICO M4A WAV ");
    CHECK(visible({L"clip.mp4", L"song.mp3"}) == L"GIF M4A MP3 WAV ");
}

TEST(ShellMenuIsFastForLargeSelections) {
    if (g_worker.empty()) return;
    TempDir dir;
    std::vector<std::wstring> paths;
    const std::vector<BYTE> png = [&] {
        SaveImage(Quadrants(8, 8).Get(), Format::Png, dir / L"seed.png");
        return ReadBytes(dir / L"seed.png");
    }();
    for (int i = 0; i < 500; ++i) {
        paths.push_back(dir / (L"many" + std::to_wstring(i) + L".png"));
        WriteBytes(paths.back(), png.data(), png.size());
    }
    const ComPtr<IShellItemArray> items = ItemArray(paths);
    const ComPtr<IExplorerCommand> root = LoadRootCommand();
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    const std::vector<ComPtr<IExplorerCommand>> commands = SubCommands(root.Get());
    for (const ComPtr<IExplorerCommand>& command : commands) State(command.Get(), items.Get());
    QueryPerformanceCounter(&end);
    const double ms = (end.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart;
    std::printf("         menu for 500 selected files built in %.2f ms\n", ms);
    CHECK(ms < 250);
}

TEST(ShellInvokeStartsWorker) {
    if (g_worker.empty()) return;
    TempDir dir;
    SaveImage(Quadrants(16, 16).Get(), Format::Png, dir / L"menu one.png");
    SaveImage(Quadrants(16, 16).Get(), Format::Png, dir / L"menu two.png");
    const std::vector<ComPtr<IExplorerCommand>> commands = SubCommands(LoadRootCommand().Get());
    CHECK_HR(commands[2]->Invoke(ItemArray({dir / L"menu one.png", dir / L"menu two.png"}).Get(), nullptr));  // WebP
    for (int i = 0; i < 200 && !(Exists(dir / L"menu one.webp") && Exists(dir / L"menu two.webp")); ++i) Sleep(50);
    CHECK(Exists(dir / L"menu one.webp") && Exists(dir / L"menu two.webp"));
    Sleep(200);  // Let the worker exit before the folder is removed.
}

}  // namespace

void* operator new(size_t size) {
    void* memory = size <= g_largestAllocation ? std::malloc(size ? size : 1) : nullptr;
    if (!memory) throw std::bad_alloc();
    return memory;
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, size_t) noexcept { std::free(memory); }

int wmain(int argc, wchar_t** argv) {
    if (argc > 1) g_worker = argv[1];
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;

    int failed = 0;
    for (const TestCase& test : Registry()) {
        const ULONGLONG start = GetTickCount64();
        try {
            test.body();
            std::printf("[ PASS ] %s (%llu ms)\n", test.name, GetTickCount64() - start);
        } catch (const Failure& failure) {
            ++failed;
            std::printf("[ FAIL ] %s\n         %s\n", test.name, failure.message.c_str());
        }
    }
    std::printf("\n%zu tests, %d failed\n", Registry().size(), failed);
    CoUninitialize();
    return failed == 0 ? 0 : 1;
}
