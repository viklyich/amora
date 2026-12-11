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

struct GainMap {
    Image image;
    Channels low{0, 0, 0};
    Channels high{1, 1, 1};
    Channels gamma{1, 1, 1};
    Channels baseOffset{1.0f / 64, 1.0f / 64, 1.0f / 64};
    Channels hdrOffset{1.0f / 64, 1.0f / 64, 1.0f / 64};
    float capacityLow{};
    float capacityHigh{1};
};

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
        const auto number = [&](std::size_t offset, unsigned bytes) {
            std::uint32_t value{};
            for (unsigned i = 0; i < bytes && offset + i < index.size(); ++i)
                value |= std::uint32_t(index[offset + i]) << 8 * (little ? i : bytes - 1 - i);
            return value;
        };
        const std::size_t directory = number(4, 4);
        const unsigned count = number(directory, 2);
        for (std::size_t entry = directory + 2; entry < directory + 2 + std::size_t{count} * 12; entry += 12) {
            if (number(entry, 2) != 0xb002 || number(entry + 4, 4) < 32)
                continue;
            const std::size_t second = std::size_t{number(entry + 8, 4)} + 16;
            found = {start + 4 + number(second + 8, 4), number(second + 4, 4)};
        }
    });
    return found;
}

std::string_view description(Bytes jpeg)
{
    std::string_view found;
    forEachSegment(jpeg, [&found](unsigned marker, std::size_t, Bytes segment) {
        const auto text = characters(segment);
        if (marker == 0xe1 && text.starts_with("http://ns.adobe.com/xap/1.0/"))
            found = text;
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

std::optional<GainMap> readGainMap(const std::wstring& path, unsigned orientation, const DecodeOptions& options)
{
    constexpr std::uint64_t headerBytes = 256ull * 1024;
    const auto [offset, size] = secondImage(readFile(path, headerBytes));
    if (!size)
        return {};
    const auto file = readFile(path);
    if (offset >= file.size() || size > file.size() - offset)
        return {};
    const Bytes jpeg = Bytes(file).subspan(offset, size);
    const auto text = description(jpeg);
    if (text.find("hdrgm:GainMapMax") == std::string_view::npos ||
        text.find("hdrgm:BaseRenditionIsHDR=\"True\"") != std::string_view::npos)
        return {};
    GainMap map;
    readChannels(text, "hdrgm:GainMapMin", map.low);
    readChannels(text, "hdrgm:GainMapMax", map.high);
    readChannels(text, "hdrgm:Gamma", map.gamma);
    readChannels(text, "hdrgm:OffsetSDR", map.baseOffset);
    readChannels(text, "hdrgm:OffsetHDR", map.hdrOffset);
    Channels capacity{map.high};
    readChannels(text, "hdrgm:HDRCapacityMax", capacity);
    map.capacityHigh = capacity[0];
    capacity = {};
    readChannels(text, "hdrgm:HDRCapacityMin", capacity);
    map.capacityLow = capacity[0];
    map.image = decodeJpeg(jpeg, options);
    applyOrientation(map.image, orientation, options);
    return map;
}

}

void applyGainMap(const std::wstring& path, unsigned orientation, Image& image, const DecodeOptions& options)
{
    std::optional<GainMap> map;
    try {
        map = readGainMap(path, orientation, options);
    } catch (const Failure&) {
        checkCancel(options);
        return;
    }
    if (!map || map->capacityHigh <= map->capacityLow)
        return;
    const float weight = std::clamp(
        (std::log2(options.headroom()) - map->capacityLow) / (map->capacityHigh - map->capacityLow), 0.0f, 1.0f);
    if (weight <= 0)
        return;

    constexpr std::size_t steps = 1024;
    std::array<std::array<float, steps>, 3> boost{};
    std::array<float, 256> light{};
    for (unsigned i = 0; i < light.size(); ++i)
        light[i] = linearSrgb(float(i) / 255);
    for (unsigned c = 0; c < 3; ++c)
        for (std::size_t i = 0; i < steps; ++i) {
            const float position = std::pow(float(i) / float(steps - 1), map->gamma[c] > 0 ? 1 / map->gamma[c] : 1.0f);
            boost[c][i] = std::exp2(weight * std::lerp(map->low[c], map->high[c], position));
        }

    const auto& gain = map->image;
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
            std::array<std::uint16_t, 4> pixel{0, 0, 0, halfFloat(1)};
            for (unsigned c = 0; c < 3; ++c) {
                const auto sample = [&](unsigned sx, unsigned sy) {
                    return float(gain.pixels[(std::size_t(sy) * gain.size.width + sx) * 4 + 2 - c]);
                };
                const float level = std::lerp(std::lerp(sample(left, top), sample(right, top), gx - float(left)),
                                              std::lerp(sample(left, bottom), sample(right, bottom), gx - float(left)),
                                              gy - float(top));
                const float value = (light[base[2 - c]] + map->baseOffset[c]) *
                                        boost[c][std::size_t(std::lround(level * float(steps - 1) / 255))] -
                                    map->hdrOffset[c];
                peak = std::max(peak, value);
                pixel[c] = halfFloat(value * options.white);
            }
            std::copy_n(reinterpret_cast<const std::uint8_t*>(pixel.data()), sizeof(pixel),
                        output.data() + (std::size_t(y) * width + x) * 8);
        }
    }
    image.pixels = std::move(output);
    image.tone = {1, std::max(1.0f, peak)};
    image.hdr = true;
    image.metadata.dynamicRange = L"JPEG gain map";
    image.metadata.format += L", HDR";
}

}
