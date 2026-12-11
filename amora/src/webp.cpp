#include "windows_codec.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
#include <webp/decode.h>
#include <webp/demux.h>

namespace qview {
namespace {

struct Frame {
    WebPIterator item{};
    Frame() = default;
    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;
    ~Frame() { WebPDemuxReleaseIterator(&item); }
};

struct Chunk {
    WebPChunkIterator item{};
    Chunk() = default;
    Chunk(const Chunk&) = delete;
    Chunk& operator=(const Chunk&) = delete;
    ~Chunk() { WebPDemuxReleaseChunkIterator(&item); }
};

struct WebpConfig {
    WebPDecoderConfig value{};
    WebpConfig()
    {
        if (!WebPInitDecoderConfig(&value))
            throw Failure(Error::system);
    }
    WebpConfig(const WebpConfig&) = delete;
    WebpConfig& operator=(const WebpConfig&) = delete;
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
        const auto end = std::ranges::find(field, 0);
        return std::wstring(field.begin(), end);
    }

    unsigned fields(std::size_t offset, Metadata& meta, bool camera) const
    {
        const unsigned count = read(offset, 2);
        if (count > 512 || offset > data_.size() || 2 + std::size_t{count} * 12 > data_.size() - offset)
            return 0;
        unsigned orientation = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto entry = offset + 2 + std::size_t{i} * 12;
            const auto tag = read(entry, 2);
            const auto type = read(entry + 2, 2);
            const auto length = read(entry + 4, 4);
            const auto value = read(entry + 8, type == 3 && length == 1 ? 2 : 4);
            if (type == 2) {
                const auto start = length <= 4 ? entry + 8 : value;
                if (!camera && tag == 271)
                    meta.make = string(start, length);
                if (!camera && tag == 272)
                    meta.model = string(start, length);
                if (camera && tag == 36867)
                    meta.captured = string(start, length);
                if (camera && tag == 42036)
                    meta.lens = string(start, length);
            }
            if (!camera && tag == 274 && type == 3 && length == 1)
                orientation = value;
            if (!camera && tag == 34665 && type == 4 && length == 1)
                fields(value, meta, true);
            if (camera && tag == 34855 && type == 3 && length == 1 && value)
                meta.iso = std::to_wstring(value);
            if (camera && (tag == 33434 || tag == 33437 || tag == 37386) && type == 5 && length == 1) {
                const auto denominator = read(std::size_t(value) + 4, 4);
                if (denominator) {
                    const double quantity = double(read(value, 4)) / denominator;
                    if (tag == 33434)
                        setExposure(meta, quantity);
                    else if (tag == 33437)
                        meta.aperture = quantity;
                    else
                        meta.focalLength = quantity;
                }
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

void convertColors(const WebPDemuxer* demux, Image& image)
{
    Chunk icc;
    if (!WebPDemuxGetChunk(demux, "ICCP", 1, &icc.item) || icc.item.chunk.size > maxProfileBytes)
        return;
    const auto factory = imagingFactory();
    ComPtr<IWICBitmap> source;
    ComPtr<IWICColorContext> profile;
    check(factory->CreateBitmapFromMemory(image.size.width, image.size.height, GUID_WICPixelFormat32bppBGRA,
                                          image.size.width * 4, UINT(image.pixels.size()), image.pixels.data(),
                                          source.put()));
    if (FAILED(factory->CreateColorContext(profile.put())) ||
        FAILED(profile->InitializeFromMemory(icc.item.chunk.bytes, UINT(icc.item.chunk.size))))
        return;
    image.metadata.colorSpace = profileInfo(profile.get()).name;
    if (const auto transformed = colorTransform(factory.get(), source.get(), profile.get()))
        check(transformed->CopyPixels(nullptr, image.size.width * 4, UINT(image.pixels.size()), image.pixels.data()));
}

unsigned readOrientation(const WebPDemuxer* demux, Metadata& metadata)
{
    Chunk exif;
    if (!WebPDemuxGetChunk(demux, "EXIF", 1, &exif.item))
        return 0;
    return Exif({exif.item.chunk.bytes, exif.item.chunk.size}).parse(metadata);
}

class WebpAnimation : public Animation {
    std::vector<std::uint8_t> contents_;
    std::unique_ptr<WebPAnimDecoder, decltype(&WebPAnimDecoderDelete)> decoder_{nullptr, WebPAnimDecoderDelete};
    Size canvas_;
    unsigned orientation_{};
    int shown_{};

public:
    explicit WebpAnimation(std::vector<std::uint8_t> contents) : contents_(std::move(contents))
    {
        WebPAnimDecoderOptions settings{};
        WebPAnimInfo info{};
        const WebPData data{contents_.data(), contents_.size()};
        int width{}, height{};
        if (!WebPGetInfo(contents_.data(), contents_.size(), &width, &height))
            throw Failure(Error::corrupt);
        checkDimensions({unsigned(width), unsigned(height)}, maxRasterPixels);
        if (!WebPAnimDecoderOptionsInit(&settings))
            throw Failure(Error::system);
        settings.color_mode = MODE_BGRA;
        decoder_.reset(WebPAnimDecoderNew(&data, &settings));
        if (!decoder_ || !WebPAnimDecoderGetInfo(decoder_.get(), &info))
            throw Failure(Error::corrupt);
        canvas_ = {info.canvas_width, info.canvas_height};
        Metadata unused;
        orientation_ = readOrientation(WebPAnimDecoderGetDemuxer(decoder_.get()), unused);
    }

    std::chrono::milliseconds next(Image& frame, const DecodeOptions& options) override
    {
        if (!WebPAnimDecoderHasMoreFrames(decoder_.get())) {
            WebPAnimDecoderReset(decoder_.get());
            shown_ = 0;
        }
        std::uint8_t* pixels{};
        int timestamp{};
        if (!WebPAnimDecoderGetNext(decoder_.get(), &pixels, &timestamp))
            throw Failure(Error::corrupt);
        scaleCanvas({pixels, bufferBytes(canvas_)}, canvas_, orientation_, frame, options);
        convertColors(WebPAnimDecoderGetDemuxer(decoder_.get()), frame);
        applyOrientation(frame, orientation_, options);
        return std::chrono::milliseconds(timestamp - std::exchange(shown_, timestamp));
    }
};

}

Image decodeWebp(std::span<const std::uint8_t> contents, const DecodeOptions& options)
{
    const WebPData data{contents.data(), contents.size()};
    const std::unique_ptr<WebPDemuxer, decltype(&WebPDemuxDelete)> demux(WebPDemux(&data), WebPDemuxDelete);
    if (!demux)
        throw Failure(Error::corrupt);

    const Size canvas{WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_WIDTH),
                      WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_HEIGHT)};
    checkDimensions(canvas, maxRasterPixels);
    Image image;
    image.metadata.format = L"WebP";
    image.metadata.bitDepth = 8;
    image.metadata.stored = canvas;
    image.metadata.frames = WebPDemuxGetI(demux.get(), WEBP_FF_FRAME_COUNT);
    const unsigned orientation = readOrientation(demux.get(), image.metadata);
    image.metadata.orientation = orientationLabel(orientation);
    image.metadata.oriented = orientedSize(canvas, orientation);
    if (options.metadataOnly) {
        image.size = image.metadata.oriented;
        return image;
    }
    image.area = viewOf(image.metadata.oriented, options);
    Region view = storedRegion(image.area, canvas, orientation);
    image.size = previewSize(view.size, orientation, options);
    if ((view.left | view.top) & 1) {
        const Region even{
            view.left & ~1u, view.top & ~1u, {view.size.width + (view.left & 1), view.size.height + (view.top & 1)}};
        image.size.width = (image.size.width * even.size.width + view.size.width - 1) / view.size.width;
        image.size.height = (image.size.height * even.size.height + view.size.height - 1) / view.size.height;
        view = even;
        const unsigned inverse = orientation == 6 ? 8 : orientation == 8 ? 6 : orientation;
        image.area = storedRegion(view, image.metadata.oriented, inverse);
    }
    image.pixels.resize(bufferBytes(image.size));

    Frame frame;
    if (!WebPDemuxGetFrame(demux.get(), 1, &frame.item) || !frame.item.complete || frame.item.width <= 0 ||
        frame.item.height <= 0 || frame.item.x_offset < 0 || frame.item.y_offset < 0 ||
        std::cmp_greater(frame.item.x_offset + frame.item.width, canvas.width) ||
        std::cmp_greater(frame.item.y_offset + frame.item.height, canvas.height))
        throw Failure(Error::corrupt);
    const auto& part = frame.item;
    const Region covered{
        unsigned(part.x_offset), unsigned(part.y_offset), {unsigned(part.width), unsigned(part.height)}};
    const unsigned partLeft = std::max(covered.left, view.left);
    const unsigned partTop = std::max(covered.top, view.top);
    const unsigned partRight = std::min(covered.left + covered.size.width, view.left + view.size.width);
    const unsigned partBottom = std::min(covered.top + covered.size.height, view.top + view.size.height);
    if (partLeft < partRight && partTop < partBottom) {
        const Size crop{partRight - partLeft, partBottom - partTop};
        const unsigned left = (partLeft - view.left) * image.size.width / view.size.width;
        const unsigned top = (partTop - view.top) * image.size.height / view.size.height;
        const unsigned width = std::max(1u, (partRight - view.left) * image.size.width / view.size.width - left);
        const unsigned height = std::max(1u, (partBottom - view.top) * image.size.height / view.size.height - top);
        image.opaque = !part.has_alpha && width == image.size.width && height == image.size.height;
        const auto offset = (std::size_t(top) * image.size.width + left) * 4;

        WebpConfig config;
        auto& decoder = config.value;
        decoder.options.use_threads = 1;
        decoder.options.use_cropping = crop != covered.size;
        decoder.options.crop_left = int(partLeft - covered.left);
        decoder.options.crop_top = int(partTop - covered.top);
        decoder.options.crop_width = int(crop.width);
        decoder.options.crop_height = int(crop.height);
        decoder.options.use_scaling = Size{width, height} != crop;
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
    }
    convertColors(demux.get(), image);
    applyOrientation(image, orientation, options);
    return image;
}

std::unique_ptr<Animation> animateWebp(std::vector<std::uint8_t> contents)
{
    return std::make_unique<WebpAnimation>(std::move(contents));
}

}
