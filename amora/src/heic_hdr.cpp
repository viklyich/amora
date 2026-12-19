#include "windows_codec.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace qview {
namespace {

using Bytes = std::span<const BYTE>;
using Pixel = std::array<std::uint16_t, 4>;

unsigned integer(Bytes bytes, std::size_t at, unsigned count, bool little = false)
{
    if (at > bytes.size() || count > bytes.size() - at)
        return 0;
    unsigned value{};
    for (unsigned i = 0; i < count; ++i)
        value = (value << 8) | bytes[at + (little ? count - 1 - i : i)];
    return value;
}

class Property {
    PROPVARIANT value_{};

public:
    Property(IWICMetadataQueryReader* reader, const wchar_t* key)
    {
        if (reader && FAILED(reader->GetMetadataByName(key, &value_)))
            PropVariantClear(&value_);
    }
    Property(const Property&) = delete;
    Property& operator=(const Property&) = delete;
    ~Property() { PropVariantClear(&value_); }
    Bytes bytes() const
    {
        if (value_.vt == VT_BLOB && value_.blob.pBlobData)
            return {value_.blob.pBlobData, value_.blob.cbSize};
        if (value_.vt == (VT_VECTOR | VT_UI1) && value_.caub.pElems)
            return {value_.caub.pElems, value_.caub.cElems};
        return {};
    }
};

}

std::optional<Gain> adaptiveGain(Bytes bytes)
{
    if (bytes.size() < 5 || integer(bytes, 0, 2) != 0)
        return {};
    const unsigned flags = bytes[4];
    if (!(flags & 0x40) || (flags & ~0xc8u))
        return {};
    Gain map;
    map.components = flags & 0x80 ? 3 : 1;
    const bool shared = (flags & 8) != 0;
    const unsigned count = 2 + 5 * map.components;
    if (bytes.size() < 5 + 4 * (shared ? 1 + count : 2 * count))
        return {};
    std::size_t offset = 5;
    const auto take = [&] {
        const auto value = integer(bytes, offset, 4);
        offset += 4;
        return value;
    };
    const auto common = shared ? take() : 0;
    const auto fraction = [&](bool signedValue) {
        const auto numerator = take();
        const auto denominator = shared ? common : take();
        if (!denominator)
            return std::numeric_limits<float>::infinity();
        const auto value = signedValue ? float(std::bit_cast<std::int32_t>(numerator)) : float(numerator);
        return value / float(denominator);
    };
    map.capacityLow = fraction(false);
    map.capacityHigh = fraction(false);
    if (!(map.capacityHigh > map.capacityLow) || map.capacityHigh > 16)
        return {};
    for (unsigned c = 0; c < map.components; ++c) {
        auto& curve = map.channels[c];
        curve = {fraction(true), fraction(true), fraction(false), fraction(true), fraction(true)};
        if (!(curve.low <= curve.high) || curve.low < -16 || curve.high > 16 || !(curve.gamma > 0) ||
            curve.gamma > 100 || std::abs(curve.base) > 1 || std::abs(curve.alternate) > 1)
            return {};
    }
    return map;
}

namespace {

std::optional<Gain> appleGain(Bytes bytes)
{
    constexpr char header[] = "Apple iOS";
    if (bytes.size() < 16 || bytes.size() > maxProfileBytes || std::memcmp(bytes.data(), header, sizeof(header)) != 0)
        return {};
    const bool little = bytes[12] == 'I' && bytes[13] == 'I';
    if (!little && (bytes[12] != 'M' || bytes[13] != 'M'))
        return {};
    const unsigned count = integer(bytes, 14, 2, little);
    if (count > (bytes.size() - 16) / 12 || count > 512)
        return {};
    std::optional<float> maker33, maker48;
    for (unsigned i = 0; i < count; ++i) {
        const std::size_t entry = 16 + 12 * i;
        const auto tag = integer(bytes, entry, 2, little);
        if ((tag != 33 && tag != 48) || integer(bytes, entry + 2, 2, little) != 10 ||
            integer(bytes, entry + 4, 4, little) != 1)
            continue;
        const auto at = std::size_t(integer(bytes, entry + 8, 4, little));
        if (at > bytes.size() || bytes.size() - at < 8)
            return {};
        const auto numerator = std::bit_cast<std::int32_t>(integer(bytes, at, 4, little));
        const auto denominator = std::bit_cast<std::int32_t>(integer(bytes, at + 4, 4, little));
        if (!denominator)
            return {};
        (tag == 33 ? maker33 : maker48) = float(numerator) / float(denominator);
    }
    if (!maker33 || !maker48)
        return {};
    const auto value = *maker48;
    float stops{};
    if (*maker33 < 1)
        stops = value <= 0.01f ? 1.8f - 20 * value : 1.601f - 0.101f * value;
    else
        // NOLINTNEXTLINE(modernize-use-std-numbers)
        stops = value <= 0.01f ? 3 - 70 * value : 2.303f - 0.303f * value;
    if (!(stops > 0) || stops > 16)
        return {};
    Gain map;
    map.apple = true;
    map.capacityHigh = stops;
    return map;
}

class FrameChain : public IUnknown {
public:
    FrameChain(const FrameChain&) = delete;
    FrameChain& operator=(const FrameChain&) = delete;
    virtual HRESULT STDMETHODCALLTYPE GetChainedFrameCount(UINT type, UINT* count) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetChainedFrame(UINT type, UINT index, IWICBitmapFrameDecode** frame) = 0;

protected:
    FrameChain() = default;
    ~FrameChain() = default;
};

constexpr GUID frameChainId{0x0c599495, 0xa120, 0x4222, {0x91, 0x30, 0xa8, 0xc2, 0x94, 0x10, 0xbd, 0x0b}};
constexpr GUID gainFormat{0xa884022a, 0xaf13, 0x4c16, {0xb7, 0x46, 0x61, 0x9b, 0xf6, 0x18, 0xb8, 0x78}};
constexpr UINT gainChain = 7;

struct GainPixels {
    Size size;
    std::vector<BYTE> pixels;
    unsigned channels{};

    float at(float x, float y, unsigned c) const
    {
        x = std::clamp(x * float(size.width) - 0.5f, 0.0f, float(size.width - 1));
        y = std::clamp(y * float(size.height) - 0.5f, 0.0f, float(size.height - 1));
        const auto left = unsigned(x), top = unsigned(y);
        const auto right = std::min(left + 1, size.width - 1);
        const auto bottom = std::min(top + 1, size.height - 1);
        const auto read = [&](unsigned sx, unsigned sy) {
            return float(pixels[(std::size_t(sy) * size.width + sx) * channels + c]);
        };
        return std::lerp(std::lerp(read(left, top), read(right, top), x - float(left)),
                         std::lerp(read(left, bottom), read(right, bottom), x - float(left)), y - float(top)) /
               255;
    }
};

GainPixels readChainedGain(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame, unsigned channels)
{
    GainPixels map{.size = {}, .pixels = {}, .channels = channels};
    check(frame->GetSize(&map.size.width, &map.size.height));
    map.pixels.resize(bufferBytes(map.size, channels));
    ComPtr<IWICFormatConverter> convert;
    check(factory->CreateFormatConverter(convert.put()));
    check(convert->Initialize(frame, channels == 1 ? GUID_WICPixelFormat8bppGray : GUID_WICPixelFormat24bppRGB,
                              WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom));
    check(convert->CopyPixels(nullptr, map.size.width * channels, UINT(map.pixels.size()), map.pixels.data()));
    return map;
}

GainPixels readApple(FrameTransform* transform, Size whole)
{
    GainPixels map{
        .size = {std::max(1u, whole.width / 2), std::max(1u, whole.height / 2)}, .pixels = {}, .channels = 1};
    map.pixels.resize(bufferBytes(map.size, 1));
    auto format = gainFormat;
    check(transform->CopyPixels(nullptr, map.size.width, map.size.height, &format, WICBitmapTransformRotate0,
                                map.size.width, UINT(map.pixels.size()), map.pixels.data()));
    return map;
}

std::wstring description(Bytes bytes)
{
    if (bytes.size() < 12)
        return {};
    const auto type = integer(bytes, 0, 4);
    if (type == 0x64657363) {
        const auto count = integer(bytes, 8, 4);
        if (count > 1 && count <= 256 && count <= bytes.size() - 12)
            return {bytes.begin() + 12, bytes.begin() + 12 + count - 1};
    } else if (type == 0x6d6c7563 && bytes.size() >= 28 && integer(bytes, 8, 4) > 0 && integer(bytes, 12, 4) == 12) {
        const auto count = integer(bytes, 20, 4);
        const auto start = std::size_t(integer(bytes, 24, 4));
        if (count && count <= 512 && !(count & 1) && start <= bytes.size() && count <= bytes.size() - start) {
            std::wstring text;
            for (unsigned i = 0; i < count; i += 2)
                text.push_back(wchar_t(integer(bytes, start + i, 2)));
            return text;
        }
    }
    return {};
}

float gainAt(const Gain& gain, float code, unsigned channel, float weight)
{
    if (gain.apple) {
        const float level = code < 0.081f ? code / 4.5f : std::pow((code + 0.099f) / 1.099f, 1 / 0.45f);
        return 1 + (std::exp2(gain.capacityHigh * weight) - 1) * level;
    }
    const auto& curve = gain.channels[channel];
    return std::exp2(weight * std::lerp(curve.low, curve.high, std::pow(code, 1 / curve.gamma)));
}

void renderGain(const Gain& gain, const GainPixels& map, float weight, unsigned primaries, Image& image,
                const DecodeOptions& options)
{
    std::array<float, 256> light{};
    for (unsigned i = 0; i < light.size(); ++i)
        light[i] = linearSrgb(float(i) / 255);
    const auto [width, height] = image.size;
    const auto whole = image.metadata.oriented;
    std::vector<BYTE> output(bufferBytes(image.size, 8));
    for (unsigned y = 0; y < height; ++y) {
        checkCancel(options);
        const float gy = (float(image.area.top) + (float(y) + 0.5f) * float(image.area.size.height) / float(height)) /
                         float(whole.height);
        for (unsigned x = 0; x < width; ++x) {
            const float gx =
                (float(image.area.left) + (float(x) + 0.5f) * float(image.area.size.width) / float(width)) /
                float(whole.width);
            const std::size_t at = std::size_t(y) * width + x;
            const auto* base = image.pixels.data() + at * 4;
            std::array<float, 3> boosted{};
            const float first = gainAt(gain, map.at(gx, gy, 0), 0, weight);
            for (unsigned c = 0; c < 3; ++c) {
                const unsigned channel = gain.components == 1 ? 0 : c;
                const auto& curve = gain.channels[channel];
                const float factor = channel ? gainAt(gain, map.at(gx, gy, channel), channel, weight) : first;
                boosted[c] = (light[base[2 - c]] + curve.base) * factor - curve.alternate;
            }
            const auto rgb = toScRgb(boosted, primaries);
            const Pixel pixel{halfFloat(rgb[0]), halfFloat(rgb[1]), halfFloat(rgb[2]), halfFloat(float(base[3]) / 255)};
            std::memcpy(output.data() + at * sizeof(pixel), pixel.data(), sizeof(pixel));
        }
    }
    image.pixels = std::move(output);
    toneMap(image, Light::relative, options);
}

bool matches(Bytes bytes, std::size_t start, std::span<const float> values)
{
    if (start > bytes.size() || values.size() > (bytes.size() - start) / 4)
        return false;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto word = std::bit_cast<std::int32_t>(integer(bytes, start + i * 4, 4));
        if (std::abs(float(word) / 65536 - values[i]) > 0.001f)
            return false;
    }
    return true;
}

bool srgbCurve(Bytes transfer)
{
    const unsigned type = integer(transfer, 0, 4);
    if (type == 0x63757276) {
        const unsigned count = integer(transfer, 8, 4);
        if (count < 256 || count > 4096 || 12 + count * 2 > transfer.size())
            return false;
        for (unsigned i = 0; i < count; ++i) {
            const float expected = linearSrgb(float(i) / float(count - 1)) * 65535;
            if (std::abs(float(integer(transfer, 12 + i * 2, 2)) - expected) > 1)
                return false;
        }
        return true;
    }
    constexpr std::array curve{2.4f, 1 / 1.055f, 0.055f / 1.055f, 1 / 12.92f, 0.04045f};
    const unsigned function = integer(transfer, 8, 2);
    return type == 0x70617261 && (function == 3 || (function == 4 && matches(transfer, 32, std::array{0.0f, 0.0f}))) &&
           matches(transfer, 12, curve);
}

unsigned rgbProfile(const std::array<Bytes, 3>& xyz, const std::array<Bytes, 3>& transfer)
{
    constexpr std::array<std::array<float, 3>, 3> p3{
        // NOLINTNEXTLINE(modernize-use-std-numbers)
        {{0.51512f, 0.24120f, -0.00105f}, {0.29198f, 0.69224f, 0.04188f}, {0.15710f, 0.06657f, 0.78407f}}};
    constexpr std::array<std::array<float, 3>, 3> srgb{
        {{0.43607f, 0.22249f, 0.01392f}, {0.38506f, 0.71690f, 0.09708f}, {0.14308f, 0.06061f, 0.71410f}}};
    bool isP3 = true, isSrgb = true;
    for (std::size_t i = 0; i < xyz.size(); ++i) {
        if (!srgbCurve(transfer[i]) || integer(xyz[i], 0, 4) != 0x58595a20)
            return 0;
        isP3 &= matches(xyz[i], 8, p3[i]);
        isSrgb &= matches(xyz[i], 8, srgb[i]);
    }
    return isP3 ? 12 : isSrgb ? 1 : 0;
}

}

ProfileInfo profileInfo(IWICColorContext* profile)
{
    ProfileInfo info{L"Embedded ICC profile"};
    UINT length{};
    if (FAILED(profile->GetProfileBytes(0, nullptr, &length)) || length < 132 || length > 256 * 1024)
        return info;
    std::vector<BYTE> bytes(length);
    if (FAILED(profile->GetProfileBytes(length, bytes.data(), &length)) || length != bytes.size())
        return info;
    const auto count = integer(bytes, 128, 4);
    if (count > (bytes.size() - 132) / 12 || count > 512)
        return info;
    std::array<Bytes, 3> xyz{}, transfer{};
    for (unsigned i = 0; i < count; ++i) {
        const std::size_t entry = 132 + i * 12;
        const auto tag = integer(bytes, entry, 4);
        const std::size_t offset = integer(bytes, entry + 4, 4), size = integer(bytes, entry + 8, 4);
        if (offset > bytes.size() || size > bytes.size() - offset)
            return info;
        const auto content = Bytes(bytes).subspan(offset, size);
        switch (tag) {
        case 0x64657363: {
            auto name = description(content);
            if (!name.empty() && std::ranges::none_of(name, [](wchar_t c) { return c < 32; }))
                info.name = std::move(name);
            break;
        }
        case 0x7258595a:
            xyz[0] = content;
            break;
        case 0x6758595a:
            xyz[1] = content;
            break;
        case 0x6258595a:
            xyz[2] = content;
            break;
        case 0x72545243:
            transfer[0] = content;
            break;
        case 0x67545243:
            transfer[1] = content;
            break;
        case 0x62545243:
            transfer[2] = content;
            break;
        case 0x41324230:
        case 0x44324230:
            return info;
        default:
            break;
        }
    }
    info.srgbTransferPrimaries = rgbProfile(xyz, transfer);
    return info;
}

bool applyHeicGainMap(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame, IWICBitmapSource* source,
                      IWICMetadataQueryReader* reader, Size target, unsigned primaries, Image& image,
                      const DecodeOptions& options)
{
    const Property adaptive(reader, L"/gainMap/GainMapMetadata");
    auto gain = adaptiveGain(adaptive.bytes());
    ComPtr<IWICBitmapFrameDecode> auxiliary;
    ComPtr<FrameTransform> transform;
    if (!gain) {
        const Property maker(reader, L"/ifd/exif/{ushort=37500}");
        gain = appleGain(maker.bytes());
        if (!gain)
            return false;
    }
    ComPtr<FrameChain> chain;
    UINT count{};
    if (FAILED(frame->QueryInterface(frameChainId, reinterpret_cast<void**>(chain.put()))) ||
        FAILED(chain->GetChainedFrameCount(gainChain, &count)) || !count ||
        FAILED(chain->GetChainedFrame(gainChain, 0, auxiliary.put()))) {
        auto format = gainFormat;
        if (!gain->apple ||
            FAILED(frame->QueryInterface(frameTransformId, reinterpret_cast<void**>(transform.put()))) ||
            FAILED(transform->GetClosestPixelFormat(&format)) || format != gainFormat)
            return false;
    }
    image.metadata.dynamicRange = gain->apple ? L"Apple HDR gain map" : L"Adaptive HDR gain map";
    if (!primaries || options.metadataOnly || !options.wantsHdr())
        return false;
    const float weight = gainWeight(gain->capacityLow, gain->capacityHigh, options);
    if (weight <= 0)
        return false;
    GainPixels map;
    try {
        map = auxiliary ? readChainedGain(factory, auxiliary.get(), gain->components)
                        : readApple(transform.get(), image.metadata.oriented);
    } catch (const Failure& failure) {
        checkCancel(options);
        if (failure.code != Error::corrupt && failure.code != Error::unsupported)
            throw;
        return false;
    }
    scaleBitmap(factory, source, target, nullptr, image, options);
    renderGain(*gain, map, weight, primaries, image, options);
    return true;
}

}
