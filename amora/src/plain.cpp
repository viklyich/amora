#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <set>
#include <span>

#define ZLIB_CONST
#include <zlib.h>

namespace qview {
namespace {

class Reader {
    HANDLE file_;
    std::uint64_t size_;
    std::uint64_t loaded_{};
    std::vector<std::uint8_t> buffer_ = std::vector<std::uint8_t>(65536);
    std::size_t at_{};
    std::size_t filled_{};

    void fill()
    {
        DWORD read{};
        if (!ReadFile(file_, buffer_.data(), DWORD(buffer_.size()), &read, nullptr))
            throw Failure(Error::unreadable);
        if (!read)
            throw Failure(Error::corrupt);
        loaded_ += read;
        filled_ = read;
        at_ = 0;
    }

public:
    Reader(HANDLE file, std::uint64_t size) : file_(file), size_(size) { seek(0); }

    std::uint64_t position() const { return loaded_ - (filled_ - at_); }
    std::uint64_t remaining() const { return size_ - position(); }

    std::span<const std::uint8_t> takeBuffered()
    {
        if (at_ == filled_ && loaded_ < size_)
            fill();
        const auto bytes = std::span(buffer_).subspan(at_, filled_ - at_);
        at_ = filled_;
        return bytes;
    }

    void seek(std::uint64_t offset)
    {
        if (offset >= loaded_ - filled_ && offset <= loaded_ && filled_) {
            at_ = filled_ - std::size_t(loaded_ - offset);
            return;
        }
        LARGE_INTEGER target{};
        target.QuadPart = LONGLONG(offset);
        if (offset > size_)
            throw Failure(Error::corrupt);
        if (!SetFilePointerEx(file_, target, nullptr, FILE_BEGIN))
            throw Failure(Error::unreadable);
        loaded_ = offset;
        at_ = filled_ = 0;
    }

    void skip(std::uint64_t bytes)
    {
        if (bytes > size_)
            throw Failure(Error::corrupt);
        seek(position() + bytes);
    }

    std::uint8_t byte()
    {
        if (at_ == filled_)
            fill();
        return buffer_[at_++];
    }

    void read(std::span<std::uint8_t> output)
    {
        while (!output.empty()) {
            if (at_ == filled_)
                fill();
            const auto count = std::min(output.size(), filled_ - at_);
            std::memcpy(output.data(), buffer_.data() + at_, count);
            at_ += count;
            output = output.subspan(count);
        }
    }

    unsigned little16()
    {
        const unsigned low = byte();
        return low | unsigned(byte()) << 8;
    }

    unsigned little32()
    {
        const auto low = little16();
        return low | little16() << 16;
    }

    unsigned big16()
    {
        const unsigned high = byte();
        return high << 8 | byte();
    }

    unsigned big32()
    {
        const unsigned high = big16();
        return high << 16 | big16();
    }

    std::uint64_t big64()
    {
        const std::uint64_t high = big32();
        return high << 32 | big32();
    }
};

class Canvas {
    ComPtr<IWICBitmap> bitmap_;
    ComPtr<IWICBitmapLock> lock_;
    UINT stride_{};
    BYTE* pixels_{};

public:
    Canvas(IWICImagingFactory* factory, Size size, unsigned bytesPerPixel, REFWICPixelFormatGUID format)
    {
        checkDimensions(size, std::min(maxRasterPixels, maxBufferBytes / bytesPerPixel));
        check(factory->CreateBitmap(size.width, size.height, format, WICBitmapCacheOnLoad, bitmap_.put()));
        UINT bytes{};
        check(bitmap_->Lock(nullptr, WICBitmapLockWrite, lock_.put()));
        check(lock_->GetStride(&stride_));
        check(lock_->GetDataPointer(&bytes, &pixels_));
    }

    std::uint8_t* row(unsigned y) { return pixels_ + std::size_t(y) * stride_; }

    ComPtr<IWICBitmap> finish()
    {
        lock_ = {};
        return std::move(bitmap_);
    }
};

struct Picture {
    const wchar_t* format{};
    Size size;
    ComPtr<IWICBitmap> bitmap;
    std::vector<std::uint8_t> profile;
    unsigned bitDepth{};
};

struct Context {
    Reader& input;
    IWICImagingFactory* factory{};
    const DecodeOptions& options;
};

Picture readQoi(const Context& context)
{
    auto& input = context.input;
    input.skip(4);
    const unsigned width = input.big32();
    const Size size{width, input.big32()};
    const unsigned channels = input.byte();
    input.skip(1);
    if (channels != 3 && channels != 4)
        throw Failure(Error::corrupt);
    Canvas canvas(context.factory, size, channels,
                  channels == 4 ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR);
    using Pixel = std::array<std::uint8_t, 4>;
    std::array<Pixel, 64> seen{};
    Pixel pixel{0, 0, 0, 255};
    unsigned run{};
    for (unsigned y = 0; y < size.height; ++y) {
        checkCancel(context.options);
        auto* out = canvas.row(y);
        for (unsigned x = 0; x < size.width; ++x, out += channels) {
            if (run) {
                --run;
            } else {
                const unsigned tag = input.byte();
                if (tag == 0xfe || tag == 0xff) {
                    for (unsigned c = 3; c-- > 0;)
                        pixel[c] = input.byte();
                    if (tag == 0xff)
                        pixel[3] = input.byte();
                } else if (tag < 0x40) {
                    pixel = seen[tag];
                } else if (tag < 0x80) {
                    pixel[2] = std::uint8_t(pixel[2] + (tag >> 4 & 3) - 2);
                    pixel[1] = std::uint8_t(pixel[1] + (tag >> 2 & 3) - 2);
                    pixel[0] = std::uint8_t(pixel[0] + (tag & 3) - 2);
                } else if (tag < 0xc0) {
                    const unsigned second = input.byte();
                    const unsigned green = (tag & 63) - 32;
                    pixel[2] = std::uint8_t(pixel[2] + green - 8 + (second >> 4));
                    pixel[1] = std::uint8_t(pixel[1] + green);
                    pixel[0] = std::uint8_t(pixel[0] + green - 8 + (second & 15));
                } else {
                    run = tag & 63;
                }
                seen[(pixel[2] * 3u + pixel[1] * 5u + pixel[0] * 7u + pixel[3] * 11u) % 64] = pixel;
            }
            std::memcpy(out, pixel.data(), channels);
        }
    }
    return {L"QOI", size, canvas.finish(), {}};
}

Picture readTga(const Context& context)
{
    auto& input = context.input;
    const unsigned identifier = input.byte();
    const unsigned mapped = input.byte();
    const unsigned type = input.byte();
    const unsigned mapStart = input.little16();
    const unsigned mapLength = input.little16();
    const unsigned mapBits = input.byte();
    input.skip(4);
    const unsigned width = input.little16();
    const Size size{width, input.little16()};
    const unsigned bits = input.byte();
    const unsigned descriptor = input.byte();
    const unsigned kind = type & 7;
    if (mapped > 1 || (type & ~11u) || !kind || kind > 3 || (kind == 1) != (mapped && bits == 8) ||
        (kind == 2 && bits != 15 && bits != 16 && bits != 24 && bits != 32) || (kind == 3 && bits != 8))
        throw Failure(Error::corrupt);
    input.skip(identifier);

    using Pixel = std::array<std::uint8_t, 4>;
    const auto readColor = [&input](unsigned depth) {
        Pixel color{0, 0, 0, 255};
        if (depth == 8) {
            color.fill(input.byte());
            color[3] = 255;
        } else if (depth == 15 || depth == 16) {
            const unsigned value = input.little16();
            for (unsigned c = 0; c < 3; ++c)
                color[c] = std::uint8_t((value >> (5 * c) & 31) * 255 / 31);
        } else {
            input.read(std::span(color).first(depth / 8));
        }
        return color;
    };
    std::array<Pixel, 256> palette{};
    if (mapped) {
        if (mapBits != 15 && mapBits != 16 && mapBits != 24 && mapBits != 32)
            throw Failure(Error::corrupt);
        for (unsigned i = 0; i < mapLength; ++i) {
            const Pixel color = readColor(mapBits);
            if (mapStart + i < palette.size())
                palette[mapStart + i] = color;
        }
    }

    const bool alpha = (bits == 32 || (kind == 1 && mapBits == 32)) && (descriptor & 15);
    const unsigned channels = alpha ? 4 : 3;
    Canvas canvas(context.factory, size, channels, alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR);
    const auto next = [&] { return kind == 1 ? palette[input.byte()] : readColor(bits); };
    unsigned packet{};
    bool repeated{};
    Pixel pixel{};
    unsigned opacity{};
    for (unsigned line = 0; line < size.height; ++line) {
        checkCancel(context.options);
        auto* row = canvas.row(descriptor & 32 ? line : size.height - 1 - line);
        for (unsigned x = 0; x < size.width; ++x) {
            if (type < 8) {
                pixel = next();
            } else {
                if (!packet) {
                    const unsigned header = input.byte();
                    repeated = header & 128;
                    packet = (header & 127) + 1;
                    if (repeated)
                        pixel = next();
                }
                if (!repeated)
                    pixel = next();
                --packet;
            }
            opacity |= pixel[3];
            std::memcpy(row + std::size_t(descriptor & 16 ? size.width - 1 - x : x) * channels, pixel.data(), channels);
        }
    }
    if (!opacity)
        for (unsigned y = 0; y < size.height; ++y)
            for (unsigned x = 0; x < size.width; ++x)
                canvas.row(y)[std::size_t(x) * channels + 3] = 255;
    return {L"TGA", size, canvas.finish(), {}};
}

class NetpbmHeader {
    Reader& input_;

public:
    explicit NetpbmHeader(Reader& input) : input_(input) {}

    std::string word(bool endLine = false)
    {
        std::string text;
        for (;;) {
            const char c = char(input_.byte());
            if (c == '#' && text.empty()) {
                while (input_.byte() != '\n') {}
            } else if (c == ' ' || (c >= '\t' && c <= '\r')) {
                if (!text.empty()) {
                    if (endLine && c == '\r' && input_.byte() != '\n')
                        throw Failure(Error::corrupt);
                    return text;
                }
            } else if (text.size() < 32) {
                text += c;
            } else {
                throw Failure(Error::corrupt);
            }
        }
    }

    unsigned number()
    {
        unsigned value{};
        for (const char c : word()) {
            if (c < '0' || c > '9' || value > 10'000'000)
                throw Failure(Error::corrupt);
            value = value * 10 + unsigned(c - '0');
        }
        return value;
    }
};

Picture readFloatMap(const Context& context, char kind)
{
    auto& input = context.input;
    NetpbmHeader header(input);
    const unsigned width = header.number();
    const Size size{width, header.number()};
    const auto scale = header.word(true);
    float value{};
    const auto* end = scale.data() + scale.size();
    const bool little = scale.front() == '-';
    const auto parsed = std::from_chars(scale.data() + (little || scale.front() == '+'), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(value) || value <= 0)
        throw Failure(Error::corrupt);
    const bool half = kind == 'H' || kind == 'h';
    const unsigned samples = kind == 'F' || kind == 'H' ? 3 : 1;
    const unsigned bytes = half ? 2 : 4;
    checkDimensions(size, maxBufferBytes / 8);
    const auto stride = std::size_t(size.width) * samples * bytes;
    if (stride * size.height > input.remaining())
        throw Failure(Error::corrupt);
    Canvas canvas(context.factory, size, 8, GUID_WICPixelFormat64bppRGBAHalf);
    std::vector<std::uint8_t> line(stride);
    for (unsigned y = size.height; y-- > 0;) {
        checkCancel(context.options);
        input.read(line);
        auto* out = canvas.row(y);
        for (unsigned x = 0; x < size.width; ++x, out += 8) {
            std::array<std::uint16_t, 4> pixel{0, 0, 0, halfFloat(1)};
            for (unsigned c = 0; c < samples; ++c) {
                const auto* sample = line.data() + (std::size_t(x) * samples + c) * bytes;
                if (half) {
                    const auto bits = std::uint16_t(unsigned(sample[little ? 1 : 0]) << 8 | sample[little ? 0 : 1]);
                    pixel[c] = (bits & 0x7c00) == 0x7c00 ? halfFloat(fullFloat(bits)) : bits;
                } else {
                    std::array<std::uint8_t, 4> data{};
                    std::memcpy(data.data(), sample, data.size());
                    if (!little)
                        std::ranges::reverse(data);
                    pixel[c] = halfFloat(std::bit_cast<float>(data));
                }
            }
            if (samples == 1)
                pixel[1] = pixel[2] = pixel[0];
            std::memcpy(out, pixel.data(), sizeof(pixel));
        }
    }
    return {half ? L"PHM" : L"PFM", size, canvas.finish(), {}, bytes * 8};
}

Picture readNetpbm(const Context& context)
{
    auto& input = context.input;
    NetpbmHeader header(input);
    const char kind = header.word()[1];
    if (kind < '1' || kind > '7')
        return readFloatMap(context, kind);
    Size size;
    unsigned channels = kind == '3' || kind == '6' ? 3 : 1;
    unsigned maximum = 1;
    if (kind == '7') {
        for (std::string word = header.word(); word != "ENDHDR"; word = header.word()) {
            if (word == "WIDTH")
                size.width = header.number();
            else if (word == "HEIGHT")
                size.height = header.number();
            else if (word == "DEPTH")
                channels = header.number();
            else if (word == "MAXVAL")
                maximum = header.number();
            else if (word == "TUPLTYPE")
                header.word();
        }
    } else {
        size.width = header.number();
        size.height = header.number();
        if (kind != '1' && kind != '4')
            maximum = header.number();
    }
    if (!channels || channels > 4 || !maximum || maximum > 65535)
        throw Failure(Error::corrupt);

    const bool text = kind < '4';
    const bool bitmap = kind == '1' || kind == '4';
    const bool alpha = channels == 2 || channels == 4;
    const unsigned output = alpha ? 4 : 3;
    Canvas canvas(context.factory, size, output, alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR);
    const auto sample = [&]() -> std::uint8_t {
        unsigned value{};
        if (kind == '1') {
            do
                value = input.byte();
            while (value != '0' && value != '1');
            return value == '0' ? 255 : 0;
        }
        if (text)
            value = header.number();
        else
            value = maximum > 255 ? input.big16() : input.byte();
        return std::uint8_t((std::min(value, maximum) * 255 + maximum / 2) / maximum);
    };
    for (unsigned y = 0; y < size.height; ++y) {
        checkCancel(context.options);
        auto* out = canvas.row(y);
        unsigned packed{};
        for (unsigned x = 0; x < size.width; ++x, out += output) {
            std::array<std::uint8_t, 4> values{};
            if (bitmap && !text) {
                if (x % 8 == 0)
                    packed = input.byte();
                values[0] = packed & (128u >> x % 8) ? 0 : 255;
            } else {
                for (unsigned c = 0; c < channels; ++c)
                    values[c] = sample();
            }
            const bool color = channels > 2;
            for (unsigned c = 0; c < 3; ++c)
                out[c] = values[color ? 2 - c : 0];
            if (alpha)
                out[3] = values[channels - 1];
        }
    }
    const wchar_t* names[]{L"PBM", L"PGM", L"PPM", L"PBM", L"PGM", L"PPM", L"PAM"};
    return {names[kind - '1'], size, canvas.finish(), {}};
}

Picture readRadiance(const Context& context)
{
    auto& input = context.input;
    const auto line = [&input] {
        std::string text;
        for (char c = char(input.byte()); c != '\n'; c = char(input.byte())) {
            if (text.size() == 1024)
                throw Failure(Error::corrupt);
            text += c;
        }
        return text;
    };
    for (std::string text = line(); !text.empty(); text = line())
        if (text.starts_with("FORMAT=") && text != "FORMAT=32-bit_rle_rgbe")
            throw Failure(Error::unsupported);
    NetpbmHeader header(input);
    if (header.word() != "-Y")
        throw Failure(Error::unsupported);
    const unsigned height = header.number();
    if (header.word() != "+X")
        throw Failure(Error::unsupported);
    const Size size{header.number(), height};
    Canvas canvas(context.factory, size, 4, GUID_WICPixelFormat32bppRGBE);
    for (unsigned y = 0; y < size.height; ++y) {
        checkCancel(context.options);
        auto* row = canvas.row(y);
        std::array<std::uint8_t, 4> pixel{};
        input.read(pixel);
        if (pixel[0] == 2 && pixel[1] == 2 && (unsigned(pixel[2]) << 8 | pixel[3]) == size.width) {
            for (unsigned c = 0; c < 4; ++c)
                for (unsigned x = 0; x < size.width;) {
                    const unsigned code = input.byte();
                    const unsigned count = code > 128 ? code - 128 : code;
                    if (!count || count > size.width - x)
                        throw Failure(Error::corrupt);
                    std::uint8_t value = input.byte();
                    for (unsigned i = 0; i < count; ++i, ++x) {
                        if (i && code <= 128)
                            value = input.byte();
                        row[std::size_t(x) * 4 + c] = value;
                    }
                }
            continue;
        }
        unsigned shift{};
        for (unsigned x = 0; x < size.width;) {
            if (pixel[0] == 1 && pixel[1] == 1 && pixel[2] == 1) {
                const std::uint64_t count = std::uint64_t(pixel[3]) << shift;
                if (!x || shift > 24 || count > size.width - x)
                    throw Failure(Error::corrupt);
                for (std::uint64_t i = 0; i < count; ++i, ++x)
                    std::memcpy(row + std::size_t(x) * 4, row + std::size_t(x - 1) * 4, 4);
                shift += 8;
            } else {
                std::memcpy(row + std::size_t(x++) * 4, pixel.data(), 4);
                shift = 0;
            }
            if (x < size.width)
                input.read(pixel);
        }
    }
    return {L"Radiance HDR", size, canvas.finish(), {}};
}

void unpackRow(Reader& input, std::span<std::uint8_t> line, std::uint32_t packed, const DecodeOptions& options)
{
    if (packed > input.remaining())
        throw Failure(Error::corrupt);
    while (packed) {
        checkCancel(options);
        const unsigned code = input.byte();
        --packed;
        if (code == 128)
            continue;
        const bool repeat = code > 128;
        const unsigned count = repeat ? 257 - code : code + 1;
        const unsigned consumed = repeat ? 1 : count;
        if (count > line.size() || consumed > packed)
            throw Failure(Error::corrupt);
        if (repeat)
            std::ranges::fill(line.first(count), input.byte());
        else
            input.read(line.first(count));
        line = line.subspan(count);
        packed -= consumed;
    }
    if (!line.empty())
        throw Failure(Error::corrupt);
}

class PsdZip {
    Reader& input_;
    const DecodeOptions& options_;
    z_stream stream_{};
    bool ended_{};

    std::size_t inflateInto(std::span<std::uint8_t> output)
    {
        stream_.next_out = output.data();
        stream_.avail_out = static_cast<uInt>(output.size());
        while (stream_.avail_out && !ended_) {
            checkCancel(options_);
            if (!stream_.avail_in) {
                const auto bytes = input_.takeBuffered();
                stream_.next_in = bytes.data();
                stream_.avail_in = static_cast<uInt>(bytes.size());
            }
            const int result = inflate(&stream_, Z_NO_FLUSH);
            if (result == Z_MEM_ERROR)
                throw Failure(Error::tooLarge);
            if (result != Z_OK && result != Z_STREAM_END)
                throw Failure(Error::corrupt);
            ended_ = result == Z_STREAM_END;
        }
        return output.size() - stream_.avail_out;
    }

public:
    explicit PsdZip(const Context& context) : input_(context.input), options_(context.options)
    {
        const int result = inflateInit(&stream_);
        if (result != Z_OK)
            throw Failure(result == Z_MEM_ERROR ? Error::tooLarge : Error::system);
    }
    PsdZip(const PsdZip&) = delete;
    PsdZip& operator=(const PsdZip&) = delete;
    ~PsdZip() { inflateEnd(&stream_); }

    void read(std::span<std::uint8_t> row)
    {
        if (inflateInto(row) != row.size())
            throw Failure(Error::corrupt);
    }

    void finish()
    {
        std::array<std::uint8_t, 1> extra{};
        if (inflateInto(extra) || stream_.avail_in || input_.remaining())
            throw Failure(Error::corrupt);
    }
};

void undoPrediction(std::span<std::uint8_t> line, unsigned depth)
{
    if (depth == 8) {
        for (std::size_t x = 1; x < line.size(); ++x)
            line[x] = std::uint8_t(line[x] + line[x - 1]);
    } else {
        unsigned previous = (unsigned(line[0]) << 8) | line[1];
        for (std::size_t x = 2; x < line.size(); x += 2) {
            previous = (previous + (unsigned(line[x]) << 8) + line[x + 1]) & 0xffff;
            line[x] = std::uint8_t(previous >> 8);
            line[x + 1] = std::uint8_t(previous);
        }
    }
}

Picture readPsd(const Context& context)
{
    enum Mode : unsigned { bitmap = 0, gray = 1, indexed = 2, rgb = 3, cmyk = 4, duotone = 8 };
    enum Compression : unsigned { packbits = 1, zip = 2, predictedZip = 3 };
    auto& input = context.input;
    input.skip(4);
    const unsigned version = input.big16();
    if (version != 1 && version != 2)
        throw Failure(Error::corrupt);
    input.skip(6);
    const unsigned channels = input.big16();
    const unsigned height = input.big32();
    const Size size{input.big32(), height};
    const unsigned depth = input.big16();
    const unsigned mode = input.big16();
    Picture picture;
    picture.format = version == 1 ? L"PSD" : L"PSB";
    picture.size = size;

    const unsigned colorBytes = input.big32();
    const std::uint64_t resources = input.position() + colorBytes;
    std::array<std::uint8_t, 768> palette{};
    if (mode == indexed) {
        if (colorBytes < palette.size())
            throw Failure(Error::corrupt);
        input.read(palette);
    }
    input.seek(resources);
    const unsigned resourceBytes = input.big32();
    const std::uint64_t layers = input.position() + resourceBytes;
    while (input.position() + 12 <= layers) {
        if (input.big32() != 0x3842494d)
            break;
        const unsigned identifier = input.big16();
        const unsigned name = input.byte();
        input.skip(name | 1u);
        const unsigned bytes = input.big32();
        const std::uint64_t next = input.position() + bytes + (bytes & 1);
        if (identifier == 1039 && bytes <= maxProfileBytes) {
            picture.profile.resize(bytes);
            input.read(picture.profile);
        } else if (identifier == 1057 && bytes >= 5) {
            input.skip(4);
            if (!input.byte())
                throw Failure(Error::unsupported);
        }
        input.seek(next);
    }
    input.seek(layers);
    const auto sectionBytes = [&] { return version == 1 ? input.big32() : input.big64(); };
    const std::uint64_t layerBytes = sectionBytes();
    const std::uint64_t layerStart = input.position();
    bool transparent{};
    if (layerBytes > 8 && sectionBytes())
        transparent = input.big16() & 0x8000;
    if (layerBytes > maxFileBytes)
        throw Failure(Error::corrupt);
    input.seek(layerStart + layerBytes);

    const unsigned colors = mode == rgb ? 3 : mode == cmyk ? 4 : 1;
    if ((mode > cmyk && mode != duotone) || (mode == bitmap ? depth != 1 : depth != 8 && depth != 16) ||
        (mode == indexed && depth != 8))
        throw Failure(Error::unsupported);
    if (channels < colors || channels > 56)
        throw Failure(Error::corrupt);
    const bool alpha = transparent && channels > colors && mode != cmyk && mode != bitmap && mode != indexed;
    const unsigned used = colors + alpha;
    const unsigned compression = input.big16();
    if (compression > predictedZip || (compression == predictedZip && depth == 1))
        throw Failure(Error::unsupported);

    const std::size_t lineBytes =
        depth == 1 ? (std::size_t(size.width) + 7) / 8 : std::size_t(size.width) * (depth / 8);
    const unsigned pixelBytes = alpha || mode == cmyk ? 4 : 3;
    std::optional<PsdZip> inflater;
    if (compression >= zip) {
        checkDimensions(size, maxRasterPixels);
        if (std::uint64_t(lineBytes) * size.height * channels > maxBufferBytes)
            throw Failure(Error::tooLarge);
        inflater.emplace(context);
    }
    Canvas canvas(context.factory, size, pixelBytes,
                  alpha          ? GUID_WICPixelFormat32bppBGRA
                  : mode == cmyk ? GUID_WICPixelFormat32bppCMYK
                                 : GUID_WICPixelFormat24bppBGR);
    std::vector<std::uint32_t> packed;
    if (compression == packbits) {
        const unsigned entryBytes = version == 1 ? 2 : 4;
        const auto rows = std::uint64_t(used) * size.height;
        if (rows > maxBufferBytes / sizeof(std::uint32_t))
            throw Failure(Error::tooLarge);
        if (std::uint64_t(channels) * size.height * entryBytes > input.remaining())
            throw Failure(Error::corrupt);
        packed.resize(std::size_t(rows));
        for (auto& bytes : packed)
            bytes = version == 1 ? input.big16() : input.big32();
        input.skip(std::uint64_t(channels - used) * size.height * entryBytes);
    }
    std::vector<std::uint8_t> line(lineBytes);
    for (unsigned channel = 0; channel < used; ++channel) {
        for (unsigned y = 0; y < size.height; ++y) {
            checkCancel(context.options);
            if (inflater) {
                inflater->read(line);
                if (compression == predictedZip)
                    undoPrediction(line, depth);
            } else if (compression == packbits)
                unpackRow(input, line, packed[std::size_t(channel) * size.height + y], context.options);
            else
                input.read(line);
            auto* out = canvas.row(y);
            for (unsigned x = 0; x < size.width; ++x, out += pixelBytes) {
                const std::uint8_t value = depth == 1 ? std::uint8_t(line[x / 8] & (128u >> x % 8) ? 0 : 255)
                                                      : line[std::size_t(x) * (depth / 8)];
                if (mode == cmyk)
                    out[channel] = std::uint8_t(255 - value);
                else if (mode == rgb || channel == colors)
                    out[channel == colors ? 3 : 2 - channel] = value;
                else
                    for (unsigned c = 0; c < 3; ++c)
                        out[c] = mode == indexed ? palette[(2 - c) * 256 + value] : value;
            }
        }
    }
    if (inflater) {
        for (auto row = std::uint64_t(used) * size.height; row < std::uint64_t(channels) * size.height; ++row)
            inflater->read(line);
        inflater->finish();
    }
    if (alpha)
        for (unsigned y = 0; y < size.height; ++y) {
            auto* out = canvas.row(y);
            for (unsigned x = 0; x < size.width; ++x, out += 4)
                if (const int opacity = out[3]; opacity && opacity < 255)
                    for (unsigned c = 0; c < 3; ++c)
                        out[c] = std::uint8_t(std::clamp((out[c] - 255 + opacity) * 255 / opacity, 0, 255));
        }
    picture.bitmap = canvas.finish();
    return picture;
}

struct ExrHeader {
    Size size;
    int top{};
    unsigned compression{};
    unsigned primaries{1};
    unsigned pixelBytes{};
    unsigned depth{};
    bool decreasing{};
    struct Channel {
        unsigned index;
        unsigned bytes;
    };
    std::vector<Channel> channels;
};

ExrHeader exrHeader(Reader& input, const DecodeOptions& options)
{
    input.seek(4);
    const unsigned version = input.little32();
    if ((version & ~0x400u) != 2)
        throw Failure(Error::unsupported);
    const auto name = [&] {
        std::string value;
        while (const auto c = input.byte()) {
            if (value.size() >= (version & 0x400 ? 255u : 31u))
                throw Failure(Error::corrupt);
            value += char(c);
        }
        return value;
    };
    ExrHeader header;
    std::set<std::string> attributes;
    for (;;) {
        checkCancel(options);
        const auto key = name();
        if (key.empty())
            break;
        if (!attributes.insert(key).second)
            throw Failure(Error::corrupt);
        const auto type = name();
        const unsigned length = input.little32();
        const auto end = input.position() + length;
        if (type.empty() || length > input.remaining())
            throw Failure(Error::corrupt);
        if (end > maxProfileBytes || attributes.size() > 4096)
            throw Failure(Error::tooLarge);
        const auto require = [&](std::string_view expected, unsigned bytes) {
            if (type != expected || bytes != length)
                throw Failure(Error::corrupt);
        };
        if (key == "channels") {
            if (type != "chlist" || !length)
                throw Failure(Error::corrupt);
            std::string previous;
            unsigned mask{};
            for (;;) {
                const auto channel = name();
                if (channel.empty())
                    break;
                if (channel <= previous || input.position() + 16 > end)
                    throw Failure(Error::corrupt);
                previous = channel;
                const auto index = std::string_view("RGBA").find(channel);
                const unsigned kind = input.little32();
                input.skip(4);
                if (channel.size() != 1 || index == std::string_view::npos || (kind != 1 && kind != 2) ||
                    input.little32() != 1 || input.little32() != 1)
                    throw Failure(Error::unsupported);
                mask |= 1u << index;
                header.channels.push_back({unsigned(index), kind * 2});
                header.pixelBytes += kind * 2;
                header.depth = std::max(header.depth, kind * 16);
            }
            if ((mask & 7) != 7)
                throw Failure(Error::unsupported);
        } else if (key == "compression") {
            require("compression", 1);
            header.compression = input.byte();
            if (header.compression != 0 && header.compression != 2 && header.compression != 3)
                throw Failure(Error::unsupported);
        } else if (key == "dataWindow" || key == "displayWindow") {
            require("box2i", 16);
            const auto coordinate = [&] { return std::bit_cast<std::int32_t>(input.little32()); };
            const int left = coordinate(), top = coordinate();
            const auto width = std::int64_t(coordinate()) - left + 1;
            const auto height = std::int64_t(coordinate()) - top + 1;
            if (width <= 0 || height <= 0)
                throw Failure(Error::corrupt);
            if (!std::in_range<unsigned>(width) || !std::in_range<unsigned>(height))
                throw Failure(Error::tooLarge);
            if (key == "dataWindow") {
                header.size = {unsigned(width), unsigned(height)};
                checkDimensions(header.size, maxRasterPixels);
                header.top = top;
            }
        } else if (key == "lineOrder") {
            require("lineOrder", 1);
            const unsigned order = input.byte();
            if (order > 1)
                throw Failure(Error::unsupported);
            header.decreasing = order == 1;
        } else if (key == "chromaticities") {
            require("chromaticities", 32);
            std::array<float, 8> xy{};
            for (auto& value : xy)
                value = std::bit_cast<float>(input.little32());
            const auto matches = [&](const std::array<float, 8>& expected) {
                return std::ranges::equal(xy, expected, [](float a, float b) { return std::abs(a - b) < 0.0005f; });
            };
            if (matches({0.708f, 0.292f, 0.170f, 0.797f, 0.131f, 0.046f, 0.3127f, 0.329f}))
                header.primaries = 9;
            else if (matches({0.68f, 0.32f, 0.265f, 0.69f, 0.15f, 0.06f, 0.3127f, 0.329f}))
                header.primaries = 12;
            else if (!matches({0.64f, 0.33f, 0.30f, 0.60f, 0.15f, 0.06f, 0.3127f, 0.329f}))
                throw Failure(Error::unsupported);
        } else {
            if (key == "pixelAspectRatio" || key == "screenWindowWidth")
                require("float", 4);
            if (key == "screenWindowCenter")
                require("v2f", 8);
            input.seek(end);
        }
        if (input.position() != end)
            throw Failure(Error::corrupt);
    }
    for (const auto* key : {"channels", "compression", "dataWindow", "displayWindow", "lineOrder", "pixelAspectRatio",
                            "screenWindowWidth", "screenWindowCenter"})
        if (!attributes.contains(key))
            throw Failure(Error::corrupt);
    return header;
}

void unpackExr(Reader& input, unsigned packed, std::span<BYTE> output, std::vector<BYTE>& work)
{
    if (packed == output.size()) {
        input.read(output);
        return;
    }
    work.resize(output.size());
    input.read(std::span(work).first(packed));
    uLong source = packed;
    auto size = uLongf(output.size());
    const int status = uncompress2(output.data(), &size, work.data(), &source);
    if (status == Z_MEM_ERROR)
        throw Failure(Error::tooLarge);
    if (status != Z_OK || size != output.size() || source != packed)
        throw Failure(Error::corrupt);
    work[0] = output[0];
    for (std::size_t i = 1; i < size; ++i)
        work[i] = BYTE(work[i - 1] + output[i] - 128);
    for (std::size_t i = 0; i < size / 2; ++i) {
        output[i * 2] = work[i];
        output[i * 2 + 1] = work[i + size / 2];
    }
}

Image readExr(const Context& context)
{
    auto& input = context.input;
    const auto& options = context.options;
    const auto header = exrHeader(input, options);
    Image image;
    image.metadata.format = L"OpenEXR";
    image.metadata.colorSpace = header.primaries == 9    ? L"Linear BT.2020"
                                : header.primaries == 12 ? L"Linear Display P3"
                                                         : L"Linear BT.709";
    image.metadata.bitDepth = header.depth;
    image.metadata.stored = image.metadata.oriented = image.size = header.size;
    const auto [width, height] = header.size;
    const unsigned rows = header.compression == 3 ? 16 : 1;
    const unsigned count = (height + rows - 1) / rows;
    if (input.remaining() < std::uint64_t(count) * 17)
        throw Failure(Error::corrupt);
    const auto start = input.position() + 8ull * count;
    const auto end = input.position() + input.remaining();
    std::vector<std::uint64_t> offsets(count);
    for (auto& offset : offsets) {
        offset = input.little32();
        offset |= std::uint64_t(input.little32()) << 32;
        if (offset < start || offset > end - 8)
            throw Failure(Error::corrupt);
    }
    if (options.metadataOnly)
        return image;
    const Region view = viewOf(header.size, options);
    image.area = view;
    Canvas canvas(context.factory, view.size, 8, GUID_WICPixelFormat64bppPRGBAHalf);
    std::vector<BYTE> data, work;
    for (unsigned i = 0; i < count; ++i) {
        checkCancel(options);
        const auto limit = header.decreasing ? (i ? offsets[i - 1] : end) : (i + 1 < count ? offsets[i + 1] : end);
        const unsigned top = i * rows;
        const unsigned bottom = std::min(height, top + rows);
        if (offsets[i] + 9 > limit)
            throw Failure(Error::corrupt);
        if (bottom <= view.top || top >= view.top + view.size.height)
            continue;
        const std::size_t stride = std::size_t(width) * header.pixelBytes;
        const auto expected = stride * (bottom - top);
        input.seek(offsets[i]);
        const auto yCoord = std::bit_cast<std::int32_t>(input.little32());
        const unsigned packed = input.little32();
        if (yCoord != std::int64_t(header.top) + top || !packed || input.position() + packed > limit ||
            packed > expected || (!header.compression && packed != expected))
            throw Failure(Error::corrupt);
        data.resize(expected);
        unpackExr(input, packed, data, work);
        for (unsigned y = std::max(view.top, top); y < std::min(bottom, view.top + view.size.height); ++y) {
            checkCancel(options);
            auto* dest = canvas.row(y - view.top);
            for (unsigned x = view.left; x < view.left + view.size.width; ++x) {
                const auto* plane = data.data() + (y - top) * stride;
                std::array<float, 4> pixel{0, 0, 0, 1};
                for (const auto& channel : header.channels) {
                    const auto* sample = plane + std::size_t(x) * channel.bytes;
                    if (channel.bytes == 2) {
                        std::uint16_t half{};
                        std::memcpy(&half, sample, 2);
                        pixel[channel.index] = fullFloat(half);
                    } else
                        std::memcpy(&pixel[channel.index], sample, 4);
                    plane += std::size_t(width) * channel.bytes;
                }
                const auto rgb = toScRgb({pixel[0], pixel[1], pixel[2]}, header.primaries);
                const std::array<std::uint16_t, 4> result{halfFloat(rgb[0]), halfFloat(rgb[1]), halfFloat(rgb[2]),
                                                          halfFloat(std::clamp(pixel[3], 0.0f, 1.0f))};
                std::memcpy(dest, result.data(), sizeof(result));
                dest += sizeof(result);
            }
        }
    }
    const auto bitmap = canvas.finish();
    scaleBitmap(context.factory, bitmap.get(), previewSize(view.size, 1, options), nullptr, image, options);
    toneMap(image, Light::relative, options);
    return image;
}

std::array<BYTE, 16> blockChannel(Reader& input, bool signedData)
{
    const auto endpoint = [signedData](BYTE byte) {
        if (!signedData)
            return int(byte);
        return std::max(-127, int(std::bit_cast<std::int8_t>(byte)));
    };
    const int a = endpoint(input.byte()), b = endpoint(input.byte());
    const int steps = a > b ? 7 : 5;
    const auto encode = [signedData, steps](int sum) {
        const int range = signedData ? 254 : 255;
        const int value = signedData ? sum + 127 * steps : sum;
        return BYTE((value * 255 + range * steps / 2) / (range * steps));
    };
    std::array<BYTE, 8> table{encode(a * steps), encode(b * steps), 0, 0, 0, 0, 0, 255};
    for (int i = 1; i < steps; ++i)
        table[unsigned(i + 1)] = encode((steps - i) * a + i * b);
    std::uint64_t indices = input.little32();
    indices |= std::uint64_t(input.little16()) << 32;
    std::array<BYTE, 16> values{};
    for (auto& value : values) {
        value = table[indices & 7];
        indices >>= 3;
    }
    return values;
}

using PictureReader = Picture (*)(const Context&);

PictureReader readerFor(std::string_view signature, const std::wstring& suffix)
{
    if (signature.starts_with("8BPS"))
        return readPsd;
    if (signature.starts_with("qoif"))
        return readQoi;
    if (signature.starts_with("#?RADIANCE") || signature.starts_with("#?RGBE"))
        return readRadiance;
    if (signature.size() > 2 && signature[0] == 'P' &&
        (signature[2] == '\n' || signature[2] == ' ' || signature[2] == '\t' || signature[2] == '\r') &&
        std::string_view("1234567FfHh").find(signature[1]) != std::string_view::npos)
        return readNetpbm;
    return suffix == L".tga" ? readTga : nullptr;
}

}

std::optional<Image> decodeBlockDds(HANDLE file, std::uint64_t bytes, const DecodeOptions& options)
{
    Reader input(file, bytes);
    input.seek(4);
    const unsigned header = input.little32(), flags = input.little32();
    const unsigned height = input.little32();
    const Size size{input.little32(), height};
    input.seek(28);
    const unsigned levels = std::max(1u, input.little32());
    input.seek(76);
    const unsigned pixelHeader = input.little32(), formatFlags = input.little32();
    std::array<BYTE, 4> fourcc{};
    input.read(fourcc);
    const auto code = std::bit_cast<std::array<char, 4>>(fourcc);
    const std::string_view tag(code.data(), code.size());
    input.seek(108);
    const unsigned caps = input.little32(), caps2 = input.little32();
    input.seek(128);
    unsigned channels{};
    bool signedData{};
    if (tag == "DX10") {
        const unsigned format = input.little32();
        if (format != 80 && format != 81 && format != 83 && format != 84)
            return {};
        channels = format >= 83 ? 2 : 1;
        signedData = format == 81 || format == 84;
        const unsigned dimension = input.little32(), misc = input.little32(), layers = input.little32();
        input.skip(4);
        if (!layers)
            throw Failure(Error::corrupt);
        if (dimension != 3 || (misc & 4) || layers != 1)
            throw Failure(Error::unsupported);
    } else if (tag == "ATI1" || tag == "BC4U" || tag == "BC4S")
        channels = 1;
    else if (tag == "ATI2" || tag == "BC5U" || tag == "BC5S")
        channels = 2;
    else
        return {};
    signedData |= tag == "BC4S" || tag == "BC5S";
    if (header != 124 || pixelHeader != 32 || !(formatFlags & 4) || (flags & 0x1007) != 0x1007 || !(caps & 0x1000))
        throw Failure(Error::corrupt);
    if (caps2 & 0x20fe00)
        throw Failure(Error::unsupported);
    checkDimensions(size, maxRasterPixels);
    if (std::cmp_greater(levels, std::bit_width(std::max(size.width, size.height))))
        throw Failure(Error::corrupt);
    const auto blocks = [](unsigned side) { return (std::max(side, 1u) + 3) / 4; };
    std::uint64_t required{};
    for (unsigned i = 0; i < levels; ++i)
        required += std::uint64_t(blocks(size.width >> i)) * blocks(height >> i) * channels * 8;
    if (required > input.remaining())
        throw Failure(Error::corrupt);
    Image image;
    image.metadata.format = channels == 1 ? L"DDS (BC4" : L"DDS (BC5";
    image.metadata.format += signedData ? L" SNORM)" : L" UNORM)";
    image.metadata.stored = image.metadata.oriented = image.size = size;
    if (options.metadataOnly)
        return image;
    const auto factory = imagingFactory();
    const Region view = viewOf(size, options);
    image.area = view;
    Canvas canvas(factory.get(), view.size, 4, GUID_WICPixelFormat32bppBGR);
    const auto data = input.position();
    for (unsigned y = view.top & ~3u; y < view.top + view.size.height; y += 4) {
        checkCancel(options);
        const auto first = std::uint64_t(y / 4) * blocks(size.width) + view.left / 4;
        input.seek(data + first * channels * 8);
        for (unsigned x = view.left & ~3u; x < view.left + view.size.width; x += 4) {
            const auto red = blockChannel(input, signedData);
            const auto green = channels == 2 ? blockChannel(input, signedData) : red;
            for (unsigned j = std::max(y, view.top); j < std::min(y + 4, view.top + view.size.height); ++j) {
                auto* row = canvas.row(j - view.top);
                for (unsigned i = std::max(x, view.left); i < std::min(x + 4, view.left + view.size.width); ++i) {
                    auto* pixel = row + std::size_t(i - view.left) * 4;
                    const unsigned index = (j - y) * 4 + i - x;
                    pixel[0] = channels == 1 ? red[index] : 0;
                    pixel[1] = green[index];
                    pixel[2] = red[index];
                    pixel[3] = 255;
                }
            }
        }
    }
    const auto bitmap = canvas.finish();
    scaleBitmap(factory.get(), bitmap.get(), previewSize(view.size, 1, options), nullptr, image, options);
    return image;
}

std::optional<Image> decodePlain(HANDLE file, std::uint64_t bytes, std::string_view signature,
                                 const std::wstring& suffix, const DecodeOptions& options)
{
    const bool exr = signature.starts_with("\x76\x2f\x31\x01");
    const auto read = readerFor(signature, suffix);
    if (!read && !exr)
        return {};
    const auto factory = imagingFactory();
    Reader input(file, bytes);
    if (exr)
        return readExr({input, factory.get(), options});
    const Picture picture = read({input, factory.get(), options});
    Image image;
    image.metadata.format = picture.format;
    image.metadata.bitDepth = picture.bitDepth;
    image.metadata.stored = image.metadata.oriented = picture.size;
    ComPtr<IWICColorContext> profile;
    if (picture.profile.empty() || FAILED(factory->CreateColorContext(profile.put())) ||
        FAILED(profile->InitializeFromMemory(picture.profile.data(), UINT(picture.profile.size()))))
        profile = {};
    scaleView(factory.get(), picture.bitmap.get(), profile.get(), image, options);
    if (image.hdr)
        toneMap(image, Light::relative, options);
    return image;
}

}
