#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace qview {
namespace {

class GifAnimation : public Animation {
    enum Disposal : unsigned { background = 2, previous = 3 };

    std::vector<std::uint8_t> contents_;
    ComPtr<IWICImagingFactory> factory_ = imagingFactory();
    ComPtr<IWICStream> stream_;
    ComPtr<IWICBitmapDecoder> decoder_;
    UINT count_{};
    UINT index_{};
    Size canvas_;
    Region last_;
    unsigned disposal_{};
    std::vector<std::uint32_t> pixels_;
    std::vector<std::uint32_t> saved_;
    std::vector<std::uint8_t> indices_;

    std::uint32_t* row(const Region& area, unsigned y)
    {
        return pixels_.data() + std::size_t(area.top + y) * canvas_.width + area.left;
    }

    void dispose()
    {
        for (unsigned y = 0; y < last_.size.height; ++y) {
            if (disposal_ == background)
                std::fill_n(row(last_, y), last_.size.width, 0);
            else if (disposal_ == previous)
                std::copy_n(saved_.data() + std::size_t(y) * last_.size.width, last_.size.width, row(last_, y));
        }
    }

    std::chrono::milliseconds draw(UINT index)
    {
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICMetadataQueryReader> reader;
        check(decoder_->GetFrame(index, frame.put()));
        check(frame->GetMetadataQueryReader(reader.put()));
        Region area{number(reader.get(), L"/imgdesc/Left"), number(reader.get(), L"/imgdesc/Top"), {}};
        check(frame->GetSize(&area.size.width, &area.size.height));
        if (!area.size.width || !area.size.height || area.left + area.size.width > canvas_.width ||
            area.top + area.size.height > canvas_.height)
            throw Failure(Error::corrupt);
        std::array<WICColor, 256> colors{};
        ComPtr<IWICPalette> palette;
        UINT used{};
        check(factory_->CreatePalette(palette.put()));
        check(frame->CopyPalette(palette.get()));
        check(palette->GetColors(UINT(colors.size()), colors.data(), &used));
        indices_.resize(std::size_t(area.size.width) * area.size.height);
        check(frame->CopyPixels(nullptr, area.size.width, UINT(indices_.size()), indices_.data()));

        last_ = area;
        disposal_ = number(reader.get(), L"/grctlext/Disposal");
        if (disposal_ == previous) {
            saved_.resize(indices_.size());
            for (unsigned y = 0; y < area.size.height; ++y)
                std::copy_n(row(area, y), area.size.width, saved_.data() + std::size_t(y) * area.size.width);
        }
        for (unsigned y = 0; y < area.size.height; ++y) {
            const auto* source = indices_.data() + std::size_t(y) * area.size.width;
            auto* target = row(area, y);
            for (unsigned x = 0; x < area.size.width; ++x)
                if (const auto color = colors[source[x]]; color >> 24)
                    target[x] = color;
        }
        return std::chrono::milliseconds(number(reader.get(), L"/grctlext/Delay") * 10);
    }

public:
    explicit GifAnimation(std::vector<std::uint8_t> contents) : contents_(std::move(contents))
    {
        check(factory_->CreateStream(stream_.put()), Error::system);
        check(stream_->InitializeFromMemory(contents_.data(), DWORD(contents_.size())), Error::system);
        check(CoCreateInstance(CLSID_WICGifDecoder, nullptr, CLSCTX_INPROC_SERVER, IID_IWICBitmapDecoder,
                               reinterpret_cast<void**>(decoder_.put())),
              Error::system);
        check(decoder_->Initialize(stream_.get(), WICDecodeMetadataCacheOnDemand));
        check(decoder_->GetFrameCount(&count_));
        ComPtr<IWICMetadataQueryReader> global;
        check(decoder_->GetMetadataQueryReader(global.put()));
        canvas_ = {number(global.get(), L"/logscrdesc/Width"), number(global.get(), L"/logscrdesc/Height")};
        checkDimensions(canvas_, maxRasterPixels);
        pixels_.resize(bufferBytes(canvas_) / 4);
    }

    std::chrono::milliseconds next(Image& frame, const DecodeOptions& options) override
    {
        if (index_)
            dispose();
        else
            std::ranges::fill(pixels_, 0);
        const auto delay = draw(index_);
        index_ = (index_ + 1) % count_;
        scaleCanvas(std::span(reinterpret_cast<std::uint8_t*>(pixels_.data()), pixels_.size() * 4), canvas_, 1, frame,
                    options);
        return delay;
    }
};

}

void scaleCanvas(std::span<std::uint8_t> pixels, Size canvas, unsigned orientation, Image& frame,
                 const DecodeOptions& options)
{
    const Size target = previewSize(canvas, orientation, options);
    frame.area = {0, 0, orientedSize(canvas, orientation)};
    frame.opaque = false;
    if (target == canvas) {
        frame.size = canvas;
        frame.pixels.assign(pixels.begin(), pixels.end());
        return;
    }
    const auto factory = imagingFactory();
    ComPtr<IWICBitmap> source;
    check(factory->CreateBitmapFromMemory(canvas.width, canvas.height, GUID_WICPixelFormat32bppBGRA, canvas.width * 4,
                                          UINT(pixels.size()), pixels.data(), source.put()));
    scaleBitmap(factory.get(), source.get(), target, nullptr, frame, options);
}

std::unique_ptr<Animation> animateGif(std::vector<std::uint8_t> contents)
{
    return std::make_unique<GifAnimation>(std::move(contents));
}

}
