#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cwchar>
#include <span>
#include <webp/encode.h>

namespace qview {
namespace {

using Bytes = std::vector<std::uint8_t>;

class TemporaryOutput {
    std::wstring path_;

public:
    TemporaryOutput(const std::wstring& destination, const Bytes& contents)
    {
        GUID guid{};
        wchar_t name[40]{};
        check(CoCreateGuid(&guid), Error::writeFailed);
        if (!StringFromGUID2(guid, name, int(std::size(name))))
            throw Failure(Error::writeFailed);
        const auto path = destination.substr(0, destination.find_last_of(L'\\') + 1) + L".qview-" + name + L".tmp";
        const Handle file(
            CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file.valid())
            throw Failure(Error::writeFailed);
        DWORD written{};
        if (!std::in_range<DWORD>(contents.size()) ||
            !WriteFile(file.get(), contents.data(), DWORD(contents.size()), &written, nullptr) ||
            written != contents.size()) {
            const FILE_DISPOSITION_INFO remove{TRUE};
            SetFileInformationByHandle(file.get(), FileDispositionInfo, const_cast<FILE_DISPOSITION_INFO*>(&remove),
                                       sizeof(remove));
            throw Failure(Error::writeFailed);
        }
        path_ = path;
    }

    TemporaryOutput(const TemporaryOutput&) = delete;
    TemporaryOutput& operator=(const TemporaryOutput&) = delete;
    ~TemporaryOutput()
    {
        if (!path_.empty())
            DeleteFileW(path_.c_str());
    }

    void publish(const std::wstring& destination)
    {
        if (!MoveFileExW(path_.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
            const DWORD error = GetLastError();
            throw Failure(error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS ? Error::outputExists
                                                                                      : Error::writeFailed);
        }
        path_.clear();
    }
};

void appendLittle(Bytes& output, std::uint64_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i)
        output.push_back(std::uint8_t(value >> 8 * i));
}

void appendBig(Bytes& output, std::uint64_t value, unsigned bytes)
{
    for (unsigned i = bytes; i-- > 0;)
        output.push_back(std::uint8_t(value >> 8 * i));
}

void appendText(Bytes& output, std::string_view text)
{
    output.insert(output.end(), text.begin(), text.end());
}

struct ExifField {
    enum Type : unsigned { ascii = 2, shortNumber = 3, longNumber = 4, rational = 5 };

    unsigned tag{};
    Type type{ascii};
    std::size_t count{};
    Bytes data;
};

ExifField textField(unsigned tag, const std::wstring& text)
{
    ExifField field{tag, ExifField::ascii, text.size() + 1, {}};
    for (const wchar_t c : text)
        field.data.push_back(c < 128 ? std::uint8_t(c) : std::uint8_t('?'));
    field.data.push_back(0);
    return field;
}

ExifField numberField(unsigned tag, ExifField::Type type, std::uint64_t value)
{
    ExifField field{tag, type, 1, {}};
    appendLittle(field.data, value, type == ExifField::rational ? 8 : type == ExifField::longNumber ? 4 : 2);
    return field;
}

void appendDirectory(Bytes& output, const std::vector<ExifField>& fields)
{
    const std::size_t start = output.size() + 2 + fields.size() * 12 + 4;
    Bytes overflow;
    appendLittle(output, fields.size(), 2);
    for (const auto& field : fields) {
        appendLittle(output, field.tag, 2);
        appendLittle(output, field.type, 2);
        appendLittle(output, field.count, 4);
        if (field.data.size() > 4) {
            appendLittle(output, start + overflow.size(), 4);
            overflow.insert(overflow.end(), field.data.begin(), field.data.end());
            overflow.resize(overflow.size() + overflow.size() % 2);
        } else {
            Bytes value = field.data;
            value.resize(4);
            output.insert(output.end(), value.begin(), value.end());
        }
    }
    appendLittle(output, 0, 4);
    output.insert(output.end(), overflow.begin(), overflow.end());
}

Bytes exifBlock(const Metadata& metadata)
{
    std::vector<ExifField> camera;
    std::vector<ExifField> main;
    if (const double seconds = metadata.exposureSeconds; seconds > 0 && seconds < 86400) {
        const auto numerator = std::uint64_t(seconds < 1 ? 1 : std::llround(seconds * 1000));
        const auto denominator = std::uint64_t(seconds < 1 ? std::llround(1 / seconds) : 1000);
        camera.push_back(numberField(33434, ExifField::rational, denominator << 32 | numerator));
    }
    if (!metadata.iso.empty())
        camera.push_back(numberField(34855, ExifField::shortNumber,
                                     std::min(std::wcstoul(metadata.iso.c_str(), nullptr, 10), 65535ul)));
    if (auto captured = metadata.captured; captured.size() == 19) {
        captured[4] = captured[7] = L':';
        camera.push_back(textField(36867, captured));
    }
    if (!metadata.make.empty())
        main.push_back(textField(271, metadata.make));
    if (!metadata.model.empty())
        main.push_back(textField(272, metadata.model));
    if (camera.empty() && main.empty())
        return {};

    Bytes directory;
    appendText(directory, std::string_view("II*\0", 4));
    directory.resize(8);
    if (!camera.empty()) {
        main.push_back(numberField(34665, ExifField::longNumber, directory.size()));
        appendDirectory(directory, camera);
    }
    Bytes header;
    appendText(header, std::string_view("II*\0", 4));
    appendLittle(header, directory.size(), 4);
    std::ranges::copy(header, directory.begin());
    appendDirectory(directory, main);
    return directory;
}

std::uint32_t checksum(std::span<const std::uint8_t> data)
{
    std::uint32_t value = ~0u;
    for (const auto byte : data) {
        value ^= byte;
        for (int bit = 0; bit < 8; ++bit)
            value = value >> 1 ^ (value & 1 ? 0xedb88320 : 0);
    }
    return ~value;
}

void addJpegExif(Bytes& file, const Bytes& exif)
{
    constexpr std::string_view identifier("Exif\0\0", 6);
    Bytes segment{0xff, 0xe1};
    appendBig(segment, 2 + identifier.size() + exif.size(), 2);
    appendText(segment, identifier);
    segment.insert(segment.end(), exif.begin(), exif.end());
    file.insert(file.begin() + 2, segment.begin(), segment.end());
}

void addPngExif(Bytes& file, const Bytes& exif)
{
    constexpr std::ptrdiff_t afterHeader = 33;
    Bytes chunk;
    appendBig(chunk, exif.size(), 4);
    appendText(chunk, "eXIf");
    chunk.insert(chunk.end(), exif.begin(), exif.end());
    appendBig(chunk, checksum(std::span(chunk).subspan(4)), 4);
    file.insert(file.begin() + afterHeader, chunk.begin(), chunk.end());
}

void addWebpExif(Bytes& file, const Bytes& exif, const Image& image)
{
    constexpr std::size_t header = 12;
    constexpr std::uint8_t exifFlag = 8;
    constexpr std::uint8_t alphaFlag = 16;
    if (std::string_view(reinterpret_cast<const char*>(file.data()) + header, 4) != "VP8X") {
        Bytes features;
        appendText(features, "VP8X");
        appendLittle(features, 10, 4);
        appendLittle(features, image.opaque ? 0 : alphaFlag, 4);
        appendLittle(features, image.size.width - 1, 3);
        appendLittle(features, image.size.height - 1, 3);
        file.insert(file.begin() + header, features.begin(), features.end());
    }
    file[header + 8] |= exifFlag;
    appendText(file, "EXIF");
    appendLittle(file, exif.size(), 4);
    file.insert(file.end(), exif.begin(), exif.end());
    file.resize(file.size() + file.size() % 2);
    Bytes length;
    appendLittle(length, file.size() - 8, 4);
    std::ranges::copy(length, file.begin() + 4);
}

struct WebpPicture {
    WebPPicture value{};
    WebpPicture()
    {
        if (!WebPPictureInit(&value))
            throw Failure(Error::system);
    }
    WebpPicture(const WebpPicture&) = delete;
    WebpPicture& operator=(const WebpPicture&) = delete;
    ~WebpPicture() { WebPPictureFree(&value); }
};

int writeWebpBytes(const std::uint8_t* data, std::size_t size, const WebPPicture* picture) noexcept
try {
    auto& output = *static_cast<Bytes*>(picture->custom_ptr);
    output.insert(output.end(), data, data + size);
    return 1;
} catch (const std::exception&) {
    return 0;
}

Bytes encodeWebp(const Image& image, float quality)
{
    const auto [width, height] = image.size;
    checkDimensions(image.size, maxRasterPixels);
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
    Bytes output;
    WebpPicture owned;
    auto& picture = owned.value;
    picture.width = int(width);
    picture.height = int(height);
    picture.use_argb = config.lossless;
    picture.writer = writeWebpBytes;
    picture.custom_ptr = &output;
    if (!WebPPictureImportBGRA(&picture, image.pixels.data(), int(width * 4)))
        throw Failure(Error::tooLarge);
    if (!WebPEncode(&config, &picture)) {
        const auto error = picture.error_code;
        throw Failure(error == VP8_ENC_ERROR_OUT_OF_MEMORY || error == VP8_ENC_ERROR_BITSTREAM_OUT_OF_MEMORY ||
                              error == VP8_ENC_ERROR_BAD_WRITE
                          ? Error::tooLarge
                          : Error::writeFailed);
    }
    return output;
}

Bytes encodeRaster(const Image& image, bool jpeg, float quality)
{
    const auto [width, height] = image.size;
    auto factory = imagingFactory();
    ComPtr<IStream> stream;
    check(CreateStreamOnHGlobal(nullptr, TRUE, stream.put()), Error::writeFailed);
    ComPtr<IWICBitmapEncoder> encoder;
    check(factory->CreateEncoder(jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, &GUID_VendorMicrosoft,
                                 encoder.put()),
          Error::writeFailed);
    check(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache), Error::writeFailed);
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> properties;
    check(encoder->CreateNewFrame(frame.put(), properties.put()), Error::writeFailed);
    if (jpeg) {
        const float level = quality > 0 ? quality : 0.90f;
        wchar_t qualityName[] = L"ImageQuality";
        wchar_t samplingName[] = L"JpegYCrCbSubsampling";
        std::array<PROPBAG2, 2> settings{};
        std::array<VARIANT, 2> values{};
        settings[0].pstrName = qualityName;
        values[0].vt = VT_R4;
        values[0].fltVal = level;
        settings[1].pstrName = samplingName;
        values[1].vt = VT_UI1;
        values[1].bVal = level >= 0.9f ? WICJpegYCrCbSubsampling444 : WICJpegYCrCbSubsampling420;
        check(properties->Write(ULONG(settings.size()), settings.data(), values.data()), Error::writeFailed);
    }
    check(frame->Initialize(properties.get()), Error::writeFailed);
    check(frame->SetSize(width, height), Error::writeFailed);
    const bool solid = jpeg || image.opaque;
    const auto expected = solid ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
    auto format = expected;
    check(frame->SetPixelFormat(&format), Error::writeFailed);
    if (format != expected)
        throw Failure(Error::writeFailed);

    constexpr unsigned batch = 32;
    const unsigned stride = width * (solid ? 3 : 4);
    Bytes scanlines(std::size_t(stride) * std::min(batch, height));
    for (unsigned y = 0; y < height; y += batch) {
        const unsigned rows = std::min(batch, height - y);
        const auto* pixels = image.pixels.data() + std::size_t(y) * width * 4;
        if (solid) {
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

    STATSTG information{};
    check(stream->Stat(&information, STATFLAG_NONAME), Error::writeFailed);
    check(stream->Seek({}, STREAM_SEEK_SET, nullptr), Error::writeFailed);
    Bytes output(std::size_t{information.cbSize.QuadPart});
    ULONG read{};
    check(stream->Read(output.data(), ULONG(output.size()), &read), Error::writeFailed);
    if (read != output.size())
        throw Failure(Error::writeFailed);
    return output;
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
    if (image.pixels.size() != bufferBytes(image.size))
        throw Failure(Error::corrupt);

    const Apartment apartment(COINIT_MULTITHREADED);
    if (!apartment.available())
        throw Failure(Error::system);
    Bytes file = webp ? encodeWebp(image, quality) : encodeRaster(image, jpeg, quality);
    if (const auto exif = exifBlock(image.metadata); !exif.empty()) {
        if (webp)
            addWebpExif(file, exif, image);
        else if (jpeg)
            addJpegExif(file, exif);
        else
            addPngExif(file, exif);
    }
    TemporaryOutput(native, file).publish(native);
}

}
