#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <span>

namespace qview {
namespace {

using Bytes = std::span<const std::uint8_t>;
using Channels = std::array<float, 3>;

template<class Visit>
void forEachSegment(Bytes jpeg, Visit visit)
{
    std::size_t at = 2;
    while (at + 4 <= jpeg.size() && jpeg[at] == 0xff && jpeg[at + 1] != 0xda && jpeg[at + 1] != 0xd9) {
        const std::size_t length = std::size_t(jpeg[at + 2]) << 8 | jpeg[at + 3];
        if (length < 2 || at + 2 + length > jpeg.size())
            return;
        visit(jpeg[at + 1], at + 4, jpeg.subspan(at + 4, length - 2));
        at += 2 + length;
    }
}

std::string_view characters(Bytes bytes)
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

struct Slice {
    std::size_t offset{};
    std::size_t size{};
};

Slice secondImage(Bytes file)
{
    Slice found;
    forEachSegment(file, [&](unsigned marker, std::size_t start, Bytes segment) {
        if (marker != 0xe2 || !characters(segment).starts_with(std::string_view("MPF\0", 4)) || segment.size() < 12)
            return;
        const Bytes index = segment.subspan(4);
        const bool little = index[0] == 'I';
        if ((little && !characters(index).starts_with(std::string_view("II*\0", 4))) ||
            (!little && !characters(index).starts_with(std::string_view("MM\0*", 4))))
            return;
        const auto number = [&](std::size_t offset, unsigned bytes) {
            std::uint32_t value{};
            for (unsigned i = 0; i < bytes && offset + i < index.size(); ++i)
                value |= std::uint32_t(index[offset + i]) << 8 * (little ? i : bytes - 1 - i);
            return value;
        };
        const std::size_t directory = number(4, 4);
        if (directory > index.size() - 2)
            return;
        const unsigned count = number(directory, 2);
        if (count > (index.size() - directory - 2) / 12)
            return;
        for (std::size_t entry = directory + 2; entry < directory + 2 + std::size_t{count} * 12; entry += 12) {
            if (number(entry, 2) != 0xb002 || number(entry + 4, 4) < 32)
                continue;
            const std::size_t second = std::size_t{number(entry + 8, 4)} + 16;
            if (second + 16 > index.size())
                return;
            found = {start + 4 + number(second + 8, 4), number(second + 4, 4)};
        }
    });
    return found;
}

void readChannels(std::string_view text, std::string_view name, Channels& values)
{
    const auto start = text.find(name);
    if (start == std::string_view::npos)
        return;
    text.remove_prefix(start + name.size());
    text = text.substr(0, text.starts_with('=') ? text.find_first_of("\"'", 2) : text.find(name));
    unsigned found{};
    while (found < values.size()) {
        const auto number = text.find_first_of("-0123456789");
        if (number == std::string_view::npos)
            break;
        text.remove_prefix(number);
        float value{};
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || !std::isfinite(value))
            return;
        values[found++] = value;
        text.remove_prefix(std::size_t(end - text.data()));
    }
    if (found == 1)
        values[1] = values[2] = values[0];
}

std::optional<Gain> xmpGain(std::string_view text)
{
    if (text.find("hdrgm:GainMapMax") == std::string_view::npos ||
        text.find("hdrgm:BaseRenditionIsHDR=\"True\"") != std::string_view::npos)
        return {};
    Channels low{}, high{1, 1, 1}, gamma{1, 1, 1};
    Channels base{1.0f / 64, 1.0f / 64, 1.0f / 64}, alternate = base;
    readChannels(text, "hdrgm:GainMapMin", low);
    readChannels(text, "hdrgm:GainMapMax", high);
    readChannels(text, "hdrgm:Gamma", gamma);
    readChannels(text, "hdrgm:OffsetSDR", base);
    readChannels(text, "hdrgm:OffsetHDR", alternate);
    Channels capacity{high};
    readChannels(text, "hdrgm:HDRCapacityMax", capacity);
    Gain gain;
    gain.capacityHigh = capacity[0];
    capacity = {};
    readChannels(text, "hdrgm:HDRCapacityMin", capacity);
    gain.capacityLow = capacity[0];
    gain.components = 3;
    for (unsigned c = 0; c < 3; ++c)
        gain.channels[c] = {low[c], high[c], gamma[c], base[c], alternate[c]};
    return gain;
}

}

std::optional<JpegGain> jpegGain(HANDLE file, std::uint64_t bytes, unsigned orientation, Metadata& metadata,
                                 const DecodeOptions& options)
try {
    constexpr std::size_t headerBytes = 256ull * 1024;
    std::vector<BYTE> data(std::min<std::size_t>(bytes, headerBytes));
    readAt(file, 0, data);
    const auto [offset, size] = secondImage(data);
    if (size < 4 || offset >= bytes || size > bytes - offset)
        return {};
    checkCancel(options);
    data.resize(options.metadataOnly ? std::min(size, headerBytes) : size);
    readAt(file, offset, data);
    if (data[0] != 0xff || data[1] != 0xd8)
        return {};
    std::string_view text;
    std::optional<Gain> iso;
    forEachSegment(data, [&](unsigned marker, std::size_t, Bytes segment) {
        constexpr char prefix[] = "urn:iso:std:iso:ts:21496:-1";
        if (marker == 0xe2 && characters(segment).starts_with(std::string_view(prefix, sizeof(prefix))))
            iso = adaptiveGain(segment.subspan(sizeof(prefix)));
        if (marker == 0xe1 && characters(segment).starts_with("http://ns.adobe.com/xap/1.0/"))
            text = characters(segment);
    });
    const auto gain = iso ? iso : xmpGain(text);
    if (!gain || gain->capacityHigh <= gain->capacityLow)
        return {};
    metadata.dynamicRange = iso ? L"ISO 21496-1 JPEG gain map" : L"JPEG gain map";
    if (options.metadataOnly)
        return {};
    const float weight = gainWeight(gain->capacityLow, gain->capacityHigh, options);
    if (weight <= 0)
        return {};
    JpegGain map{*gain, decodeJpeg(data, options), weight};
    applyOrientation(map.image, orientation, options);
    return map;
} catch (const Failure& failure) {
    checkCancel(options);
    if (failure.code != Error::corrupt && failure.code != Error::unsupported)
        throw;
    return {};
}

void applyGainMap(const JpegGain& map, unsigned primaries, Image& image, const DecodeOptions& options)
{
    constexpr std::size_t steps = 1024;
    std::array<std::array<float, steps>, 3> boost{};
    std::array<float, 256> light{};
    for (unsigned i = 0; i < light.size(); ++i)
        light[i] = linearSrgb(float(i) / 255);
    for (unsigned c = 0; c < map.gain.components; ++c)
        for (std::size_t i = 0; i < steps; ++i) {
            const auto& curve = map.gain.channels[c];
            const float position = std::pow(float(i) / float(steps - 1), curve.gamma > 0 ? 1 / curve.gamma : 1.0f);
            boost[c][i] = std::exp2(map.weight * std::lerp(curve.low, curve.high, position));
        }

    const auto& gain = map.image;
    const Size whole = image.metadata.oriented;
    const auto [width, height] = image.size;
    const auto position = [](unsigned pixel, unsigned start, unsigned extent, unsigned pixels, unsigned from,
                             unsigned to) {
        const float source = float(start) + (float(pixel) + 0.5f) * float(extent) / float(pixels);
        return std::clamp(source * float(to) / float(from) - 0.5f, 0.0f, float(to - 1));
    };
    std::vector<std::uint8_t> output(bufferBytes(image.size, 8));
    float peak{};
    for (unsigned y = 0; y < height; ++y) {
        checkCancel(options);
        const float gy = position(y, image.area.top, image.area.size.height, height, whole.height, gain.size.height);
        const auto top = unsigned(gy);
        const unsigned bottom = std::min(top + 1, gain.size.height - 1);
        for (unsigned x = 0; x < width; ++x) {
            const float gx = position(x, image.area.left, image.area.size.width, width, whole.width, gain.size.width);
            const auto left = unsigned(gx);
            const unsigned right = std::min(left + 1, gain.size.width - 1);
            const auto* base = image.pixels.data() + (std::size_t(y) * width + x) * 4;
            Channels values{};
            for (unsigned c = 0; c < 3; ++c) {
                const unsigned channel = map.gain.components == 1 ? 0 : c;
                const auto& curve = map.gain.channels[channel];
                const auto sample = [&](unsigned sx, unsigned sy) {
                    return float(gain.pixels[(std::size_t(sy) * gain.size.width + sx) * 4 + 2 - channel]);
                };
                const float level = std::lerp(std::lerp(sample(left, top), sample(right, top), gx - float(left)),
                                              std::lerp(sample(left, bottom), sample(right, bottom), gx - float(left)),
                                              gy - float(top));
                values[c] = (light[base[2 - c]] + curve.base) *
                                boost[channel][std::size_t(std::lround(level * float(steps - 1) / 255))] -
                            curve.alternate;
            }
            const auto rgb = toScRgb(values, primaries);
            std::array<std::uint16_t, 4> pixel{0, 0, 0, halfFloat(1)};
            for (unsigned c = 0; c < 3; ++c) {
                peak = std::max(peak, rgb[c]);
                pixel[c] = halfFloat(rgb[c] * options.white);
            }
            std::copy_n(reinterpret_cast<const std::uint8_t*>(pixel.data()), sizeof(pixel),
                        output.data() + (std::size_t(y) * width + x) * 8);
        }
    }
    image.pixels = std::move(output);
    image.tone = {1, std::max(1.0f, peak)};
    image.hdr = true;
    image.metadata.format += L", HDR";
}

}
