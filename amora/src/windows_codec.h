#pragma once

#include "image.h"
#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <wincodec.h>
#include <windows.h>

namespace qview {

template<class T>
class ComPtr {
    T* pointer{};

public:
    ComPtr() = default;
    ~ComPtr()
    {
        if (pointer)
            pointer->Release();
    }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& other) noexcept : pointer(std::exchange(other.pointer, nullptr)) {}
    ComPtr& operator=(ComPtr&& other) noexcept
    {
        std::swap(pointer, other.pointer);
        return *this;
    }
    T* get() const { return pointer; }
    T* operator->() const { return pointer; }
    explicit operator bool() const { return pointer != nullptr; }
    T** put() { return &pointer; }
};

class Handle {
    HANDLE value_;

public:
    explicit Handle(HANDLE value) : value_(value) {}
    ~Handle()
    {
        if (valid())
            CloseHandle(value_);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool valid() const { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const { return value_; }
};

class Apartment {
    HRESULT result_;

public:
    explicit Apartment(DWORD flags) : result_(CoInitializeEx(nullptr, flags)) {}
    Apartment(const Apartment&) = delete;
    Apartment& operator=(const Apartment&) = delete;
    ~Apartment()
    {
        if (SUCCEEDED(result_))
            CoUninitialize();
    }
    bool available() const { return SUCCEEDED(result_) || result_ == RPC_E_CHANGED_MODE; }
};

class FrameTransform : public IUnknown {
public:
    FrameTransform(const FrameTransform&) = delete;
    FrameTransform& operator=(const FrameTransform&) = delete;
    virtual HRESULT STDMETHODCALLTYPE CopyPixels(const WICRect* area, UINT width, UINT height,
                                                 WICPixelFormatGUID* format, WICBitmapTransformOptions rotation,
                                                 UINT stride, UINT bytes, BYTE* pixels) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetClosestSize(UINT* width, UINT* height) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetClosestPixelFormat(WICPixelFormatGUID* format) = 0;
    virtual HRESULT STDMETHODCALLTYPE DoesSupportTransform(WICBitmapTransformOptions rotation, BOOL* supported) = 0;

protected:
    FrameTransform() = default;
    ~FrameTransform() = default;
};
constexpr GUID frameTransformId{0x3b16811b, 0x6a43, 0x4ec9, {0xb7, 0x13, 0x3d, 0x5a, 0x0c, 0x13, 0xb9, 0x40}};

constexpr std::uint64_t maxFileBytes = 1024ull * 1024 * 1024;
constexpr std::uint64_t maxRasterPixels = 100'000'000;
constexpr std::uint64_t maxBufferBytes = 256ull * 1024 * 1024;
constexpr std::uint64_t maxProfileBytes = 4ull * 1024 * 1024;

enum class Light { relative, absolute, either };

void check(HRESULT result, Error code = Error::corrupt);
void checkCancel(const DecodeOptions& options);
void checkDimensions(Size size, std::uint64_t pixelLimit);
std::size_t bufferBytes(Size size, unsigned bytesPerPixel = 4);
ComPtr<IWICImagingFactory> imagingFactory();
std::optional<Image> decodeRaster(const std::wstring& path, HANDLE file, std::uint64_t bytes,
                                  std::string_view signature, bool rawCandidate, const DecodeOptions& options);
Image decodeRaw(const std::wstring& path, const std::wstring& format, const DecodeOptions& options,
                const std::optional<FileRevision>& revision);
Image decodeWebp(std::span<const std::uint8_t> contents, const DecodeOptions& options);
std::optional<Image> decodeBlockDds(HANDLE file, std::uint64_t bytes, const DecodeOptions& options);
std::unique_ptr<Animation> animateGif(std::vector<std::uint8_t> contents);
std::unique_ptr<Animation> animateWebp(std::vector<std::uint8_t> contents);
std::optional<Image> decodePlain(HANDLE file, std::uint64_t bytes, std::string_view signature,
                                 const std::wstring& suffix, const DecodeOptions& options);
std::wstring orientationLabel(unsigned orientation);
Size orientedSize(Size size, unsigned orientation);
Size previewSize(Size size, unsigned orientation, const DecodeOptions& options);
Region viewOf(Size oriented, const DecodeOptions& options);
Region storedRegion(const Region& view, Size stored, unsigned orientation);
void applyOrientation(Image& image, unsigned orientation, const DecodeOptions& options);
void scaleBitmap(IWICImagingFactory* factory, IWICBitmapSource* source, Size size, IWICColorContext* profile,
                 Image& image, const DecodeOptions& options);
void scaleCanvas(std::span<std::uint8_t> pixels, Size canvas, unsigned orientation, Image& frame,
                 const DecodeOptions& options);
void scaleView(IWICImagingFactory* factory, IWICBitmapSource* source, IWICColorContext* profile, Image& image,
               const DecodeOptions& options);
ComPtr<IWICBitmapSource> clipped(IWICImagingFactory* factory, IWICBitmapSource* source, const Region& region);
ComPtr<IWICColorTransform> colorTransform(IWICImagingFactory* factory, IWICBitmapSource* source,
                                          IWICColorContext* profile);
unsigned number(IWICMetadataQueryReader* reader, const wchar_t* key);
void setExposure(Metadata& metadata, double seconds);
std::uint16_t halfFloat(float value);
float fullFloat(std::uint16_t half);
constexpr float referenceWhiteNits = 203;
constexpr float scRgbWhite = 80;
constexpr float pqMaximumNits = 10'000;
constexpr float pqM1 = 2610.0f / 16384;
constexpr float pqM2 = 2523.0f / 32;
constexpr float pqC1 = 3424.0f / 4096;
constexpr float pqC2 = 2413.0f / 128;
constexpr float pqC3 = 2392.0f / 128;
float linearSrgb(float encoded);
std::array<float, 3> toScRgb(std::array<float, 3> rgb, unsigned primaries);
void toneMap(Image& image, Light light, const DecodeOptions& options);
float gainWeight(float low, float high, const DecodeOptions& options);
struct Gain {
    struct Curve {
        float low{}, high{}, gamma{}, base{}, alternate{};
    };
    std::array<Curve, 3> channels{};
    float capacityLow{}, capacityHigh{};
    unsigned components{1};
    bool apple{};
};
std::optional<Gain> adaptiveGain(std::span<const BYTE> bytes);
struct JpegGain {
    Gain gain;
    Image image;
    float weight{};
};
std::optional<JpegGain> jpegGain(HANDLE file, std::uint64_t bytes, unsigned orientation, Metadata& metadata,
                                 const DecodeOptions& options);
void applyGainMap(const JpegGain& map, unsigned primaries, Image& image, const DecodeOptions& options);
struct PngColor {
    unsigned primaries;
    unsigned transfer;
    unsigned depth;
    bool limited;
};
std::optional<PngColor> pngColor(HANDLE file, std::uint64_t bytes, const DecodeOptions& options);
void scaleHdrPng(IWICImagingFactory* factory, IWICBitmapSource* source, Size size, const PngColor& color, Image& image,
                 const DecodeOptions& options);
struct ProfileInfo {
    std::wstring name;
    unsigned srgbTransferPrimaries{};
};
ProfileInfo profileInfo(IWICColorContext* profile);
bool applyHeicGainMap(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame, IWICBitmapSource* source,
                      IWICMetadataQueryReader* reader, Size target, unsigned primaries, Image& image,
                      const DecodeOptions& options);
Image decodeJpeg(std::span<const std::uint8_t> contents, const DecodeOptions& options);
void readAt(HANDLE file, std::uint64_t offset, std::span<BYTE> bytes);

}
