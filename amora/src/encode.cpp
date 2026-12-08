#include "windows_codec.h"

#include <algorithm>
#include <limits>
#include <shlwapi.h>
#include <webp/encode.h>

namespace qview {
namespace {

class TemporaryOutput {
public:
    std::wstring path;

    explicit TemporaryOutput(const std::wstring& destination)
    {
        GUID guid{};
        wchar_t name[40]{};
        check(CoCreateGuid(&guid), Error::writeFailed);
        if (!StringFromGUID2(guid, name, int(std::size(name))))
            throw Failure(Error::writeFailed);
        path = destination.substr(0, destination.find_last_of(L'\\') + 1) + L".qview-" + name + L".tmp";
        const Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file.valid())
            throw Failure(Error::writeFailed);
    }

    ~TemporaryOutput() { if (!path.empty()) DeleteFileW(path.c_str()); }

    void publish(const std::wstring& destination)
    {
        if (!MoveFileExW(path.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
            const DWORD error = GetLastError();
            throw Failure(error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS
                          ? Error::outputExists : Error::writeFailed);
        }
        path.clear();
    }
};

struct WebpPicture {
    WebPPicture value{};
    WebpPicture() { if (!WebPPictureInit(&value)) throw Failure(Error::system); }
    ~WebpPicture() { WebPPictureFree(&value); }
};

int writeWebpBytes(const std::uint8_t* data, std::size_t size, const WebPPicture* picture)
{
    if (size > std::numeric_limits<ULONG>::max())
        return 0;
    auto* stream = static_cast<IStream*>(picture->custom_ptr);
    ULONG written{};
    return SUCCEEDED(stream->Write(data, ULONG(size), &written)) && written == size;
}

void encodeWebp(const Image& image, IStream* stream, float quality)
{
    const auto [width, height] = image.size;
    checkDimensions(image.size, 32'000'000);
    if (width > WEBP_MAX_DIMENSION || height > WEBP_MAX_DIMENSION)
        throw Failure(Error::tooLarge);
    WebPConfig config{};
    if (!WebPConfigInit(&config))
        throw Failure(Error::system);
    config.lossless = quality == 0;
    config.exact = 1;
    config.quality = config.lossless ? 70.0f : quality * 100.0f;
    config.method = 3;
    config.low_memory = 1;
    WebpPicture owned;
    auto& picture = owned.value;
    picture.width = int(width);
    picture.height = int(height);
    picture.use_argb = config.lossless;
    picture.writer = writeWebpBytes;
    picture.custom_ptr = stream;
    if (!WebPPictureImportBGRA(&picture, image.pixels.data(), int(width * 4)))
        throw Failure(Error::tooLarge);
    if (!WebPEncode(&config, &picture)) {
        const auto error = picture.error_code;
        throw Failure(error == VP8_ENC_ERROR_OUT_OF_MEMORY || error == VP8_ENC_ERROR_BITSTREAM_OUT_OF_MEMORY
                      ? Error::tooLarge : Error::writeFailed);
    }
}

}

void encode(const Image& image, const std::wstring& output, float quality)
{
    const auto suffix = extension(output);
    const bool jpeg = suffix == L".jpg" || suffix == L".jpeg";
    const bool webp = suffix == L".webp";
    if (!jpeg && !webp && suffix != L".png")
        throw Failure(Error::outputFormat);

    const auto native = ioPath(output);
    if (GetFileAttributesW(native.c_str()) != INVALID_FILE_ATTRIBUTES)
        throw Failure(Error::outputExists);
    const auto [width, height] = image.size;
    if (image.pixels.size() != bufferBytes(image.size))
        throw Failure(Error::corrupt);

    Apartment apartment(COINIT_MULTITHREADED);
    if (!apartment.available())
        throw Failure(Error::system);
    TemporaryOutput temporary(native);
    if (webp) {
        {
            ComPtr<IStream> stream;
            check(SHCreateStreamOnFileEx(temporary.path.c_str(), STGM_WRITE | STGM_SHARE_EXCLUSIVE,
                FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, stream.put()), Error::writeFailed);
            encodeWebp(image, stream.get(), quality);
            check(stream->Commit(STGC_DEFAULT), Error::writeFailed);
        }
        temporary.publish(native);
        return;
    }
    {
        auto factory = imagingFactory();
        ComPtr<IStream> stream;
        check(SHCreateStreamOnFileEx(temporary.path.c_str(), STGM_WRITE | STGM_SHARE_EXCLUSIVE,
                                      FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, stream.put()), Error::writeFailed);
        ComPtr<IWICBitmapEncoder> encoder;
        check(factory->CreateEncoder(jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng,
                                     &GUID_VendorMicrosoft, encoder.put()), Error::writeFailed);
        check(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache), Error::writeFailed);
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> properties;
        check(encoder->CreateNewFrame(frame.put(), properties.put()), Error::writeFailed);
        if (jpeg) {
            wchar_t name[] = L"ImageQuality";
            PROPBAG2 setting{};
            setting.pstrName = name;
            VARIANT value{};
            value.vt = VT_R4;
            value.fltVal = quality > 0 ? quality : 0.90f;
            check(properties->Write(1, &setting, &value), Error::writeFailed);
        }
        check(frame->Initialize(properties.get()), Error::writeFailed);
        check(frame->SetSize(width, height), Error::writeFailed);
        const auto expected = jpeg ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
        auto format = expected;
        check(frame->SetPixelFormat(&format), Error::writeFailed);
        if (format != expected)
            throw Failure(Error::writeFailed);

        constexpr unsigned batch = 32;
        const unsigned stride = width * (jpeg ? 3 : 4);
        std::vector<std::uint8_t> scanlines(std::size_t(stride) * std::min(batch, height));
        for (unsigned y = 0; y < height; y += batch) {
            const unsigned rows = std::min(batch, height - y);
            const auto* pixels = image.pixels.data() + std::size_t(y) * width * 4;
            if (jpeg) {
                for (std::size_t i = 0; i < std::size_t(rows) * width; ++i) {
                    const unsigned alpha = pixels[i * 4 + 3];
                    for (unsigned c = 0; c < 3; ++c)
                        scanlines[i * 3 + c] = std::uint8_t((pixels[i * 4 + c] * alpha + 127) / 255 + 255 - alpha);
                }
            } else {
                std::copy_n(pixels, std::size_t(rows) * stride, scanlines.data());
            }
            check(frame->WritePixels(rows, stride, rows * stride, scanlines.data()), Error::writeFailed);
        }
        check(frame->Commit(), Error::writeFailed);
        check(encoder->Commit(), Error::writeFailed);
        check(stream->Commit(STGC_DEFAULT), Error::writeFailed);
    }
    temporary.publish(native);
}

}
