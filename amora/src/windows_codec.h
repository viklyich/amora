#pragma once

#include "image.h"
#include <windows.h>
#include <wincodec.h>
#include <span>
#include <utility>

namespace qview {

template<class T>
class ComPtr {
    T* pointer{};

public:
    ComPtr() = default;
    ~ComPtr() { if (pointer) pointer->Release(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& other) noexcept : pointer(std::exchange(other.pointer, nullptr)) {}
    T* get() const { return pointer; }
    T* operator->() const { return pointer; }
    explicit operator bool() const { return pointer != nullptr; }
    T** put() { return &pointer; }
};

class Handle {
    HANDLE value_;

public:
    explicit Handle(HANDLE value) : value_(value) {}
    ~Handle() { if (valid()) CloseHandle(value_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool valid() const { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const { return value_; }
};

class Apartment {
    HRESULT result_;

public:
    explicit Apartment(DWORD flags) : result_(CoInitializeEx(nullptr, flags)) {}
    ~Apartment() { if (SUCCEEDED(result_)) CoUninitialize(); }
    bool available() const { return SUCCEEDED(result_) || result_ == RPC_E_CHANGED_MODE; }
};

constexpr std::uint64_t maxFileBytes = 1024ull * 1024 * 1024;
constexpr std::uint64_t maxRasterPixels = 100'000'000;
constexpr std::uint64_t maxBufferBytes = 256ull * 1024 * 1024;

void check(HRESULT result, Error code = Error::corrupt);
void checkCancel(const DecodeOptions& options);
void checkDimensions(Size size, std::uint64_t pixelLimit);
std::size_t bufferBytes(Size size, unsigned bytesPerPixel = 4);
ComPtr<IWICImagingFactory> imagingFactory();
Image decodeRaster(const std::wstring& path, std::span<const char> signature,
                   const DecodeOptions& options);
Image decodeRaw(const std::wstring& path, const std::wstring& format, const DecodeOptions& options);
Image decodeWebp(HANDLE file, std::uint64_t bytes, const DecodeOptions& options);
std::wstring orientationLabel(unsigned orientation);
Size orientedSize(Size size, unsigned orientation);
Size previewSize(Size size, unsigned orientation, const DecodeOptions& options);
void applyOrientation(Image& image, unsigned orientation, const DecodeOptions& options);
void scaleBitmap(IWICImagingFactory* factory, IWICBitmapSource* source, Size size,
                 Image& image, const DecodeOptions& options);
ComPtr<IWICColorTransform> colorTransform(IWICImagingFactory* factory,
                                         IWICBitmapSource* source, IWICColorContext* profile);
std::wstring exposureLabel(double seconds);

}
