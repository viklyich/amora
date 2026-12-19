#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

namespace qview {

float fullFloat(std::uint16_t half)
{
    const std::uint32_t magnitude = half & 0x7fff;
    if (magnitude > 0x7c00)
        return 0;
    if (magnitude == 0x7c00)
        return half & 0x8000 ? -65504.0f : 65504.0f;
    const float value =
        magnitude < 0x400 ? float(magnitude) * 0x1p-24f : std::bit_cast<float>((magnitude << 13) + 0x38000000);
    return half & 0x8000 ? -value : value;
}

namespace {

using Pixel = std::array<std::uint16_t, 4>;

float brightest(const Pixel& pixel)
{
    return std::max({fullFloat(pixel[0]), fullFloat(pixel[1]), fullFloat(pixel[2])});
}

struct Peaks {
    float luminance{};
    float channel{};
};

Peaks measurePeaks(const std::vector<std::uint8_t>& pixels)
{
    constexpr std::size_t steps = 32;
    using Histogram = std::array<std::uint32_t, 256 * steps>;
    Histogram luminance{};
    Histogram channel{};
    const auto count = [](Histogram& histogram, float value) {
        ++histogram[std::size_t(std::clamp(value * float(steps), 0.0f, float(histogram.size() - 1)))];
    };
    for (std::size_t i = 0; i < pixels.size(); i += sizeof(Pixel)) {
        Pixel pixel{};
        std::memcpy(pixel.data(), pixels.data() + i, sizeof(pixel));
        const float alpha = fullFloat(pixel[3]);
        count(luminance,
              alpha * (0.2126f * fullFloat(pixel[0]) + 0.7152f * fullFloat(pixel[1]) + 0.0722f * fullFloat(pixel[2])));
        count(channel, alpha * brightest(pixel));
    }
    const auto peak = [allowed = pixels.size() / sizeof(Pixel) / 10000](const Histogram& histogram) {
        std::size_t above{};
        std::size_t bucket = histogram.size() - 1;
        while (bucket && (above += histogram[bucket]) <= allowed)
            --bucket;
        return float(bucket) / float(steps);
    };
    return {peak(luminance), peak(channel)};
}

std::uint8_t encodeSrgb(float linear)
{
    static const auto table = [] {
        std::array<std::uint8_t, 16385> values{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            const float x = float(i) / float(values.size() - 1);
            const float encoded = x <= 0.0031308f ? x * 12.92f : 1.055f * std::pow(x, 1 / 2.4f) - 0.055f;
            values[i] = std::uint8_t(std::lround(encoded * 255));
        }
        return values;
    }();
    return table[std::size_t(std::lround(std::clamp(linear, 0.0f, 1.0f) * float(table.size() - 1)))];
}

}

float linearSrgb(float encoded)
{
    return encoded <= 0.04045f ? encoded / 12.92f : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
}

std::array<float, 3> toScRgb(std::array<float, 3> rgb, unsigned primaries)
{
    const auto [r, g, b] = rgb;
    if (primaries == 9)
        return {1.660491f * r - 0.587641f * g - 0.072850f * b, -0.124550f * r + 1.132900f * g - 0.008349f * b,
                -0.018151f * r - 0.100579f * g + 1.118730f * b};
    if (primaries == 12)
        return {1.224940f * r - 0.224940f * g, -0.042057f * r + 1.042057f * g,
                -0.019638f * r - 0.078636f * g + 1.098274f * b};
    return rgb;
}

std::uint16_t halfFloat(float value)
{
    const auto bits = std::bit_cast<std::uint32_t>(value);
    const auto sign = std::uint16_t(bits >> 16 & 0x8000);
    const std::uint32_t magnitude = bits & 0x7fffffff;
    if (magnitude >= 0x477fe000)
        return std::uint16_t(sign | (magnitude > 0x7f800000 ? 0 : 0x7bff));
    if (magnitude >= 0x38800000)
        return std::uint16_t(sign | ((magnitude - 0x38000000) >> 13));
    if (magnitude < 0x33800000)
        return sign;
    const std::uint32_t mantissa = (magnitude & 0x7fffff) | 0x800000;
    return std::uint16_t(sign | (mantissa >> (126 - (magnitude >> 23))));
}

float gainWeight(float low, float high, const DecodeOptions& options)
{
    if (options.preserveHdr)
        return 1;
    const float headroom = options.headroom();
    return headroom > 1 ? std::clamp((std::log2(headroom) - low) / (high - low), 0.0f, 1.0f) : 0;
}

void toneMap(Image& image, Light light, const DecodeOptions& options)
{
    constexpr float referenceWhite = referenceWhiteNits / scRgbWhite;
    auto& pixels = image.pixels;
    image.tone = options.tone;
    if (options.preserveHdr && light != Light::either)
        image.tone.white = light == Light::absolute ? referenceWhite : 1;
    else if (image.tone.white <= 0) {
        const auto [luminance, channel] = measurePeaks(pixels);
        const bool absolute = light == Light::absolute || (light == Light::either && luminance > 1);
        image.tone.white = absolute ? referenceWhite : 1;
        const bool useChannel = luminance > image.tone.white || (options.headroom && light != Light::either);
        image.tone.peak = (useChannel ? channel : luminance) / image.tone.white;
    }
    const float scale = 1 / image.tone.white;
    const float peak = image.tone.peak;
    const float target = peak > 1 && options.headroom ? options.headroom() : 1;
    const bool compress = !options.preserveHdr && peak > target;
    const bool keep = options.preserveHdr || target > 1;
    const float knee = target * 0.7f;
    const float span = target - knee;
    const float reach = (peak - knee) / span;
    std::size_t output{};
    bool opaque = true;
    for (std::size_t i = 0; i < pixels.size(); i += sizeof(Pixel)) {
        if (i % (std::size_t{1} << 20) == 0)
            checkCancel(options);
        Pixel pixel{};
        std::memcpy(pixel.data(), pixels.data() + i, sizeof(pixel));
        float gain = scale;
        if (compress) {
            const float level = brightest(pixel) * scale;
            if (level > knee) {
                const float x = std::min((level - knee) / span, reach);
                gain = scale * (knee + span * x * (1 + x / (reach * reach)) / (1 + x)) / level;
            }
        }
        if (keep) {
            const float alpha = std::clamp(fullFloat(pixel[3]), 0.0f, 1.0f);
            opaque &= alpha == 1;
            for (unsigned c = 0; c < 3; ++c)
                pixel[c] = halfFloat(fullFloat(pixel[c]) * gain * options.white * alpha);
            std::memcpy(pixels.data() + output, pixel.data(), sizeof(pixel));
            output += sizeof(pixel);
        } else {
            for (unsigned c = 0; c < 3; ++c)
                pixels[output + c] = encodeSrgb(fullFloat(pixel[2 - c]) * gain);
            pixels[output + 3] = std::uint8_t(std::lround(std::clamp(fullFloat(pixel[3]), 0.0f, 1.0f) * 255));
            output += 4;
        }
    }
    pixels.resize(output);
    pixels.shrink_to_fit();
    image.hdr = keep;
    if (keep)
        image.opaque = opaque;
    if (peak > 1) {
        if (!image.metadata.format.ends_with(L" HDR"))
            image.metadata.format += L", HDR";
        if (image.metadata.dynamicRange.empty())
            image.metadata.dynamicRange = L"HDR";
    }
}

}
