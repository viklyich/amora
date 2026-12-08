#include "windows_codec.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
#include <webp/decode.h>
#include <webp/demux.h>

namespace qview {
namespace {

struct Mapping {
    const void* data;
    ~Mapping() { if (data) UnmapViewOfFile(data); }
};

struct Frame {
    WebPIterator item{};
    ~Frame() { WebPDemuxReleaseIterator(&item); }
};

struct Chunk {
    WebPChunkIterator item{};
    ~Chunk() { WebPDemuxReleaseChunkIterator(&item); }
};

struct WebpConfig {
    WebPDecoderConfig value{};
    WebpConfig() { if (!WebPInitDecoderConfig(&value)) throw Failure(Error::system); }
    ~WebpConfig() { WebPFreeDecBuffer(&value.output); }
};

class Exif {
    std::span<const std::uint8_t> data_;
    bool little_{};

    std::uint32_t read(std::size_t offset, unsigned bytes) const
    {
        if (offset > data_.size() || bytes > data_.size() - offset)
            return 0;
        std::uint32_t value = 0;
        for (unsigned i = 0; i < bytes; ++i)
            value = (value << 8) | data_[offset + (little_ ? bytes - i - 1 : i)];
        return value;
    }

    std::wstring string(std::size_t offset, unsigned count) const
    {
        if (!count || count > 1024 || offset > data_.size() || count > data_.size() - offset)
            return {};
        const auto field = data_.subspan(offset, count);
        const auto end = std::find(field.begin(), field.end(), 0);
        return std::wstring(field.begin(), end);
    }

    unsigned fields(std::size_t offset, Metadata& meta, bool camera) const
    {
        const unsigned count = read(offset, 2);
        if (count > 512 || offset > data_.size() || 2 + count * 12 > data_.size() - offset)
            return 0;
        unsigned orientation = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto entry = offset + 2 + i * 12;
            const auto tag = read(entry, 2);
            const auto type = read(entry + 2, 2);
            const auto length = read(entry + 4, 4);
            const auto value = read(entry + 8, type == 3 && length == 1 ? 2 : 4);
            if (type == 2) {
                const auto start = length <= 4 ? entry + 8 : value;
                if (!camera && tag == 271) meta.make = string(start, length);
                if (!camera && tag == 272) meta.model = string(start, length);
                if (camera && tag == 36867) meta.captured = string(start, length);
            }
            if (!camera && tag == 274 && type == 3 && length == 1)
                orientation = value;
            if (!camera && tag == 34665 && type == 4 && length == 1)
                fields(value, meta, true);
            if (camera && tag == 34855 && type == 3 && length == 1 && value)
                meta.iso = std::to_wstring(value);
            if (camera && tag == 33434 && type == 5 && length == 1) {
                const auto denominator = read(std::size_t(value) + 4, 4);
                if (denominator)
                    meta.exposure = exposureLabel(double(read(value, 4)) / denominator);
            }
        }
        return orientation;
    }

public:
    explicit Exif(std::span<const std::uint8_t> data) : data_(data) {}

    unsigned parse(Metadata& meta)
    {
        if (data_.size() >= 6 && std::memcmp(data_.data(), "Exif\0\0", 6) == 0)
            data_ = data_.subspan(6);
        if (data_.size() < 8)
            return 0;
        little_ = data_[0] == 'I' && data_[1] == 'I';
        if ((!little_ && (data_[0] != 'M' || data_[1] != 'M')) || read(2, 2) != 42)
            return 0;
        return fields(read(4, 4), meta, false);
    }
};

}

Image decodeWebp(HANDLE file, std::uint64_t bytes, const DecodeOptions& options)
{
    const Handle mapping(CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr));
    if (!mapping.valid())
        throw Failure(Error::unreadable);
    const Mapping view{MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0)};
    if (!view.data)
        throw Failure(Error::unreadable);
    const WebPData data{static_cast<const std::uint8_t*>(view.data), std::size_t(bytes)};
    const std::unique_ptr<WebPDemuxer, decltype(&WebPDemuxDelete)> demux(WebPDemux(&data), WebPDemuxDelete);
    if (!demux)
        throw Failure(Error::corrupt);

    const Size canvas{WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_WIDTH),
                      WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_HEIGHT)};
    checkDimensions(canvas, maxRasterPixels);
    Image image;
    image.metadata.format = L"WebP";
    image.metadata.stored = canvas;
    unsigned orientation = 0;
    Chunk exif;
    if (WebPDemuxGetChunk(demux.get(), "EXIF", 1, &exif.item))
        orientation = Exif({exif.item.chunk.bytes, exif.item.chunk.size}).parse(image.metadata);
    image.metadata.orientation = orientationLabel(orientation);
    image.metadata.oriented = orientedSize(canvas, orientation);
    image.size = previewSize(canvas, orientation, options);
    image.pixels.resize(bufferBytes(image.size));

    Frame frame;
    if (!WebPDemuxGetFrame(demux.get(), 1, &frame.item) || !frame.item.complete ||
        frame.item.width <= 0 || frame.item.height <= 0 || frame.item.x_offset < 0 || frame.item.y_offset < 0 ||
        unsigned(frame.item.x_offset + frame.item.width) > canvas.width ||
        unsigned(frame.item.y_offset + frame.item.height) > canvas.height)
        throw Failure(Error::corrupt);
    const auto& part = frame.item;
    const unsigned left = unsigned(part.x_offset) * image.size.width / canvas.width;
    const unsigned top = unsigned(part.y_offset) * image.size.height / canvas.height;
    const unsigned width = std::max(1u, unsigned(part.x_offset + part.width) * image.size.width / canvas.width - left);
    const unsigned height = std::max(1u, unsigned(part.y_offset + part.height) * image.size.height / canvas.height - top);
    const auto offset = (std::size_t(top) * image.size.width + left) * 4;

    WebpConfig config;
    auto& decoder = config.value;
    decoder.options.use_scaling = width != unsigned(part.width) || height != unsigned(part.height);
    decoder.options.scaled_width = int(width);
    decoder.options.scaled_height = int(height);
    decoder.output.colorspace = MODE_BGRA;
    decoder.output.is_external_memory = 1;
    decoder.output.u.RGBA.rgba = image.pixels.data() + offset;
    decoder.output.u.RGBA.stride = int(image.size.width * 4);
    decoder.output.u.RGBA.size = image.pixels.size() - offset;
    checkCancel(options);
    const auto result = WebPDecode(part.fragment.bytes, part.fragment.size, &decoder);
    if (result != VP8_STATUS_OK)
        throw Failure(result == VP8_STATUS_OUT_OF_MEMORY ? Error::tooLarge : Error::corrupt);

    Chunk icc;
    if (WebPDemuxGetChunk(demux.get(), "ICCP", 1, &icc.item) && icc.item.chunk.size <= 4 * 1024 * 1024) {
        auto factory = imagingFactory();
        ComPtr<IWICBitmap> source;
        ComPtr<IWICColorContext> profile;
        check(factory->CreateBitmapFromMemory(image.size.width, image.size.height, GUID_WICPixelFormat32bppBGRA,
            image.size.width * 4, UINT(image.pixels.size()), image.pixels.data(), source.put()));
        if (SUCCEEDED(factory->CreateColorContext(profile.put())) &&
            SUCCEEDED(profile->InitializeFromMemory(icc.item.chunk.bytes, UINT(icc.item.chunk.size)))) {
            auto transformed = colorTransform(factory.get(), source.get(), profile.get());
            if (transformed) {
                Image converted;
                scaleBitmap(factory.get(), transformed.get(), image.size, converted, options);
                image.pixels = std::move(converted.pixels);
            }
        }
    }
    applyOrientation(image, orientation, options);
    return image;
}

}
