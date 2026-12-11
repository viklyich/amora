#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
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

    std::string word()
    {
        std::string text;
        for (;;) {
            const char c = char(input_.byte());
            if (c == '#' && text.empty()) {
                while (input_.byte() != '\n') {}
            } else if (c == ' ' || (c >= '\t' && c <= '\r')) {
                if (!text.empty())
                    return text;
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

Picture readFloatMap(const Context& context, bool color)
{
    auto& input = context.input;
    NetpbmHeader header(input);
    const unsigned width = header.number();
    const Size size{width, header.number()};
    const bool little = header.word().starts_with('-');
    Canvas canvas(context.factory, size, 8, GUID_WICPixelFormat64bppRGBAHalf);
    const unsigned samples = color ? 3 : 1;
    std::vector<std::uint8_t> line(std::size_t(size.width) * samples * 4);
    for (unsigned y = size.height; y-- > 0;) {
        checkCancel(context.options);
        input.read(line);
        auto* out = canvas.row(y);
        for (unsigned x = 0; x < size.width; ++x, out += 8) {
            std::array<std::uint16_t, 4> pixel{0, 0, 0, halfFloat(1)};
            for (unsigned c = 0; c < 3; ++c) {
                std::array<std::uint8_t, 4> bytes{};
                std::memcpy(bytes.data(), line.data() + (std::size_t(x) * samples + (color ? c : 0)) * 4, 4);
                if (!little)
                    std::ranges::reverse(bytes);
                pixel[c] = halfFloat(std::bit_cast<float>(bytes));
            }
            std::memcpy(out, pixel.data(), sizeof(pixel));
        }
    }
    return {L"PFM", size, canvas.finish(), {}};
}

Picture readNetpbm(const Context& context)
{
    auto& input = context.input;
    NetpbmHeader header(input);
    const char kind = header.word()[1];
    if (kind == 'F' || kind == 'f')
        return readFloatMap(context, kind == 'F');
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
        ((signature[1] >= '1' && signature[1] <= '7') || signature[1] == 'F' || signature[1] == 'f'))
        return readNetpbm;
    return suffix == L".tga" ? readTga : nullptr;
}

}

std::optional<Image> decodePlain(HANDLE file, std::uint64_t bytes, std::string_view signature,
                                 const std::wstring& suffix, const DecodeOptions& options)
{
    const auto read = readerFor(signature, suffix);
    if (!read)
        return {};
    const auto factory = imagingFactory();
    Reader input(file, bytes);
    const Picture picture = read({input, factory.get(), options});
    Image image;
    image.metadata.format = picture.format;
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
