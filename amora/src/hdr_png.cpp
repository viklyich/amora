#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace qview {
namespace {

unsigned bigEndian(std::span<const BYTE, 4> bytes)
{
    unsigned value{};
    for (const auto byte : bytes)
        value = (value << 8) | byte;
    return value;
}

unsigned crc(std::span<const BYTE> bytes)
{
    unsigned value = 0xffffffffu;
    for (const auto byte : bytes) {
        value ^= byte;
        for (unsigned i = 0; i < 8; ++i)
            value = (value >> 1) ^ ((value & 1) ? 0xedb88320u : 0);
    }
    return ~value;
}

void readAt(HANDLE file, std::uint64_t offset, std::span<BYTE> bytes)
{
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    DWORD read{};
    if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN) ||
        !ReadFile(file, bytes.data(), DWORD(bytes.size()), &read, nullptr) || read != bytes.size())
        throw Failure(Error::unreadable);
}

using Channels = std::array<float, 3>;
using Pixel = std::array<std::uint16_t, 4>;

std::vector<float> transferTable(const PngColor& color)
{
    constexpr float pqMaximum = 10'000.0f / 80;
    constexpr float pqM1 = 2610.0f / 16384;
    constexpr float pqM2 = 2523.0f / 32;
    constexpr float pqC1 = 3424.0f / 4096;
    constexpr float pqC2 = 2413.0f / 128;
    constexpr float pqC3 = 2392.0f / 128;
    constexpr float hlgA = 0.17883277f;
    constexpr float hlgB = 0.28466892f;
    constexpr float hlgC = 0.55991073f;
    const auto depth = std::max(color.depth, 8u);
    const auto scale = float(1u << (depth - 8));
    const auto maximum = float((1u << depth) - 1);
    const float black = color.limited ? 16 * scale / maximum : 0;
    const float white = color.limited ? 235 * scale / maximum : 1;
    std::vector<float> table(65536);
    for (std::size_t i = 0; i < table.size(); ++i) {
        const float code = std::clamp((float(i) / 65535 - black) / (white - black), 0.0f, 1.0f);
        if (color.transfer == 16) {
            const float value = std::pow(code, 1 / pqM2);
            table[i] = pqMaximum * std::pow(std::max(value - pqC1, 0.0f) / (pqC2 - pqC3 * value), 1 / pqM1);
        } else {
            table[i] = code <= 0.5f ? code * code / 3 : (std::exp((code - hlgC) / hlgA) + hlgB) / 12;
        }
    }
    return table;
}

class PngLightSource final : public IWICBitmapSource {
    IWICBitmapSource* source_;
    const DecodeOptions& options_;
    const PngColor& color_;
    std::vector<float> transfer_;
    std::vector<Pixel> row_;
    Size size_;
    ULONG references_{1};

    Pixel linear(Pixel value) const
    {
        const Channels light{transfer_[value[0]], transfer_[value[1]], transfer_[value[2]]};
        const auto rgb = toScRgb(light, color_.primaries);
        const float alpha = float(value[3]) / 65535;
        float scale = alpha;
        if (color_.transfer == 18) {
            const float luminance = std::max(0.0f, 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2]);
            scale *= (1000.0f / 80) * std::pow(luminance, 0.2f);
        }
        return {halfFloat(rgb[0] * scale), halfFloat(rgb[1] * scale), halfFloat(rgb[2] * scale), halfFloat(alpha)};
    }

public:
    PngLightSource(IWICBitmapSource* source, const PngColor& color, const DecodeOptions& options)
        : source_(source), options_(options), color_(color), transfer_(transferTable(color)), size_{}
    {
        check(source_->GetSize(&size_.width, &size_.height));
        row_.resize(size_.width);
    }
    PngLightSource(const PngLightSource&) = delete;
    PngLightSource& operator=(const PngLightSource&) = delete;
    ~PngLightSource() = default;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override
    {
        *object = nullptr;
        if (id != IID_IUnknown && id != IID_IWICBitmapSource)
            return E_NOINTERFACE;
        *object = static_cast<IWICBitmapSource*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override { return --references_; }
    HRESULT STDMETHODCALLTYPE GetSize(UINT* width, UINT* height) override
    {
        *width = size_.width;
        *height = size_.height;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelFormat(WICPixelFormatGUID* format) override
    {
        *format = GUID_WICPixelFormat64bppPRGBAHalf;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetResolution(double* x, double* y) override { return source_->GetResolution(x, y); }
    HRESULT STDMETHODCALLTYPE CopyPalette(IWICPalette*) override { return WINCODEC_ERR_PALETTEUNAVAILABLE; }
    HRESULT STDMETHODCALLTYPE CopyPixels(const WICRect* area, UINT stride, UINT bytes, BYTE* output) override
    {
        const WICRect rect = area ? *area : WICRect{0, 0, INT(size_.width), INT(size_.height)};
        if (rect.X < 0 || rect.Y < 0 || rect.Width < 1 || rect.Height < 1 ||
            std::int64_t(rect.X) + rect.Width > size_.width || std::int64_t(rect.Y) + rect.Height > size_.height)
            return E_INVALIDARG;
        const auto rowBytes = UINT(rect.Width) * UINT(sizeof(Pixel));
        if (stride < rowBytes || std::uint64_t(stride) * UINT(rect.Height - 1) + rowBytes > bytes)
            return WINCODEC_ERR_INSUFFICIENTBUFFER;
        for (int y = 0; y < rect.Height; ++y) {
            if (options_.cancelled && options_.cancelled->load(std::memory_order_relaxed))
                return HRESULT_FROM_WIN32(ERROR_CANCELLED);
            const WICRect line{rect.X, rect.Y + y, rect.Width, 1};
            const HRESULT copied = source_->CopyPixels(&line, rowBytes, rowBytes, reinterpret_cast<BYTE*>(row_.data()));
            if (FAILED(copied))
                return copied;
            auto* target = output + std::size_t(y) * stride;
            for (int x = 0; x < rect.Width; ++x) {
                const auto pixel = linear(row_[std::size_t(x)]);
                std::memcpy(target + std::size_t(x) * sizeof(Pixel), pixel.data(), sizeof(Pixel));
            }
        }
        return S_OK;
    }
};

}

std::optional<PngColor> pngColor(HANDLE file, std::uint64_t bytes, const DecodeOptions& options)
{
    if (bytes < 33)
        return {};
    std::array<BYTE, 1> depth{};
    readAt(file, 24, depth);
    if (depth[0] != 1 && depth[0] != 2 && depth[0] != 4 && depth[0] != 8 && depth[0] != 16)
        return {};
    std::optional<PngColor> color;
    std::uint64_t offset = 33;
    for (unsigned i = 0; i < 4096 && offset + 12 <= bytes; ++i) {
        checkCancel(options);
        std::array<BYTE, 8> chunk{};
        readAt(file, offset, chunk);
        const auto size = bigEndian(std::span(chunk).first<4>());
        if (size > bytes - offset - 12)
            return {};
        const auto tag = std::span(chunk).last<4>();
        if (std::ranges::equal(tag, std::array<BYTE, 4>{'I', 'D', 'A', 'T'}))
            return color;
        if (std::ranges::equal(tag, std::array<BYTE, 4>{'c', 'I', 'C', 'P'})) {
            if (color || size != 4)
                return {};
            std::array<BYTE, 12> data{};
            std::ranges::copy(tag, data.begin());
            readAt(file, offset + 8, std::span(data).subspan<4>());
            if (crc(std::span(data).first<8>()) != bigEndian(std::span(data).last<4>()) || data[6] || data[7] > 1 ||
                (data[4] != 1 && data[4] != 9 && data[4] != 12) || (data[5] != 16 && data[5] != 18))
                return {};
            color = PngColor{data[4], data[5], depth[0], data[7] == 0};
        }
        offset += std::uint64_t(size) + 12;
    }
    return {};
}

void scaleHdrPng(IWICImagingFactory* factory, IWICBitmapSource* source, Size size, const PngColor& color, Image& image,
                 const DecodeOptions& options)
{
    ComPtr<IWICFormatConverter> native;
    check(factory->CreateFormatConverter(native.put()));
    check(native->Initialize(source, GUID_WICPixelFormat64bppRGBA, WICBitmapDitherTypeNone, nullptr, 0,
                             WICBitmapPaletteTypeCustom));
    PngLightSource linear(native.get(), color, options);
    scaleBitmap(factory, &linear, size, nullptr, image, options);
}

}
