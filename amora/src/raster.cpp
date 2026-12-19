#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mfapi.h>
#include <mftransform.h>
#include <propvarutil.h>
#include <span>

namespace qview {
namespace {

class Property {
    PROPVARIANT value_{};

public:
    Property(IWICMetadataQueryReader* reader, const wchar_t* key)
    {
        if (reader)
            reader->GetMetadataByName(key, &value_);
    }
    Property(const Property&) = delete;
    Property& operator=(const Property&) = delete;
    ~Property() { PropVariantClear(&value_); }
    const PROPVARIANT& get() const { return value_; }
};

std::wstring text(IWICMetadataQueryReader* reader, std::initializer_list<const wchar_t*> keys)
{
    for (const auto* key : keys) {
        const Property property(reader, key);
        const auto& value = property.get();
        if (value.vt == VT_LPWSTR && value.pwszVal) {
            const auto length = wcsnlen(value.pwszVal, 4096);
            if (length < 4096)
                return {value.pwszVal, length};
        }
        if (value.vt == VT_LPSTR && value.pszVal) {
            const auto bytes = strnlen(value.pszVal, 4096);
            if (!bytes || bytes == 4096)
                continue;
            const int length = MultiByteToWideChar(CP_ACP, 0, value.pszVal, int(bytes), nullptr, 0);
            if (!length)
                continue;
            std::wstring result(std::size_t(length), L'\0');
            if (MultiByteToWideChar(CP_ACP, 0, value.pszVal, int(bytes), result.data(), length) == length)
                return result;
        }
    }
    return {};
}

double rational(IWICMetadataQueryReader* reader, std::initializer_list<const wchar_t*> keys)
{
    for (const auto* key : keys) {
        const Property property(reader, key);
        const auto& value = property.get();
        if (value.vt == VT_UI8 && value.uhVal.HighPart)
            return double(value.uhVal.LowPart) / value.uhVal.HighPart;
    }
    return 0;
}

unsigned metadata(IWICMetadataQueryReader* reader, Metadata& meta)
{
    unsigned orientation = number(reader, L"/app1/ifd/{ushort=274}");
    if (!orientation)
        orientation = number(reader, L"/ifd/{ushort=274}");
    if (!orientation)
        orientation = number(reader, L"/eXIf/ifd/{ushort=274}");
    meta.orientation = orientationLabel(orientation);
    meta.make = text(reader, {L"/app1/ifd/{ushort=271}", L"/ifd/{ushort=271}", L"/eXIf/ifd/{ushort=271}"});
    meta.model = text(reader, {L"/app1/ifd/{ushort=272}", L"/ifd/{ushort=272}", L"/eXIf/ifd/{ushort=272}"});
    meta.captured =
        text(reader, {L"/app1/ifd/exif/{ushort=36867}", L"/ifd/exif/{ushort=36867}", L"/eXIf/ifd/exif/{ushort=36867}"});
    setExposure(meta, rational(reader, {L"/app1/ifd/exif/{ushort=33434}", L"/ifd/exif/{ushort=33434}",
                                        L"/eXIf/ifd/exif/{ushort=33434}"}));
    meta.lens =
        text(reader, {L"/app1/ifd/exif/{ushort=42036}", L"/ifd/exif/{ushort=42036}", L"/eXIf/ifd/exif/{ushort=42036}"});
    meta.focalLength = rational(
        reader, {L"/app1/ifd/exif/{ushort=37386}", L"/ifd/exif/{ushort=37386}", L"/eXIf/ifd/exif/{ushort=37386}"});
    meta.aperture = rational(
        reader, {L"/app1/ifd/exif/{ushort=33437}", L"/ifd/exif/{ushort=33437}", L"/eXIf/ifd/exif/{ushort=33437}"});
    for (const auto* key :
         {L"/app1/ifd/exif/{ushort=34855}", L"/ifd/exif/{ushort=34855}", L"/eXIf/ifd/exif/{ushort=34855}"}) {
        if (const unsigned iso = number(reader, key)) {
            meta.iso = std::to_wstring(iso);
            break;
        }
    }
    return orientation;
}

ComPtr<IWICColorContext> embeddedProfile(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame)
{
    UINT count{};
    if (FAILED(frame->GetColorContexts(0, nullptr, &count)) || !count || count > 8)
        return {};
    std::array<ComPtr<IWICColorContext>, 8> owners;
    std::array<IWICColorContext*, 8> contexts{};
    for (UINT i = 0; i < count; ++i) {
        if (FAILED(factory->CreateColorContext(owners[i].put())))
            return {};
        contexts[i] = owners[i].get();
    }
    if (FAILED(frame->GetColorContexts(count, contexts.data(), &count)))
        return {};
    for (UINT i = 0; i < count && i < owners.size(); ++i) {
        WICColorContextType type{};
        UINT bytes{};
        if (SUCCEEDED(owners[i]->GetType(&type)) && type == WICColorContextProfile &&
            SUCCEEDED(owners[i]->GetProfileBytes(0, nullptr, &bytes)) && bytes <= maxProfileBytes)
            return std::move(owners[i]);
    }
    return {};
}

constexpr GUID jpegXlDecoder{0xfc6ceece, 0xaef5, 0x4a23, {0x96, 0xec, 0x59, 0x84, 0xff, 0xb4, 0x86, 0xd9}};

struct Codec {
    CLSID decoder{};
    const wchar_t* format{};
    Error missing{Error::system};
};

enum class HeifBrand { unknown, generic, hevc, av1 };

HeifBrand heifBrand(std::string_view brand)
{
    if (brand == "avif" || brand == "avis")
        return HeifBrand::av1;
    for (const auto* known : {"heic", "heix", "hevc", "hevx", "heim", "heis"})
        if (brand == known)
            return HeifBrand::hevc;
    return brand == "mif1" || brand == "msf1" || brand == "mif2" ? HeifBrand::generic : HeifBrand::unknown;
}

std::uint64_t boxSize(std::string_view encoded)
{
    std::uint64_t size{};
    for (const char byte : encoded)
        size = (size << 8) | static_cast<unsigned char>(byte);
    return size;
}

std::optional<Codec> heifCodec(HANDLE file, std::uint64_t bytes, std::string_view signature)
{
    const auto declared = boxSize(signature.substr(0, 4));
    const std::size_t brandOffset = declared == 1 ? 16 : 8;
    const std::size_t compatibleOffset = brandOffset + 8;
    if (signature.size() < compatibleOffset)
        throw Failure(Error::corrupt);
    const auto size = declared == 1 ? boxSize(signature.substr(8, 8)) : declared;
    if (size < compatibleOffset || size > bytes || size % 4)
        throw Failure(Error::corrupt);

    auto brand = heifBrand(signature.substr(brandOffset, 4));
    if (brand < HeifBrand::hevc) {
        constexpr std::uint64_t maxFileTypeBytes = 64ull * 1024;
        if (size > maxFileTypeBytes)
            throw Failure(Error::tooLarge);
        std::vector<char> box;
        if (size > signature.size()) {
            box.resize(std::size_t(size));
            const LARGE_INTEGER start{};
            DWORD read{};
            if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN) ||
                !ReadFile(file, box.data(), DWORD(box.size()), &read, nullptr) || read != box.size())
                throw Failure(Error::unreadable);
            signature = {box.data(), box.size()};
        }
        for (auto offset = compatibleOffset; offset < size && brand != HeifBrand::av1; offset += 4)
            brand = std::max(brand, heifBrand(signature.substr(offset, 4)));
    }
    switch (brand) {
    case HeifBrand::av1:
        return Codec{CLSID_WICHeifDecoder, L"AVIF", Error::needsAv1};
    case HeifBrand::hevc:
        return Codec{CLSID_WICHeifDecoder, L"HEIC", Error::needsHevc};
    case HeifBrand::generic:
        return Codec{CLSID_WICHeifDecoder, L"HEIF"};
    case HeifBrand::unknown:
        return {};
    }
    return {};
}

std::optional<Codec> codecFor(HANDLE file, std::uint64_t bytes, std::string_view signature, bool rawCandidate)
{
    using namespace std::string_view_literals;
    if (signature.starts_with("\xff\xd8"sv))
        return Codec{CLSID_WICJpegDecoder, L"JPEG"};
    if (signature.starts_with("\x89PNG\r\n\x1a\n"sv))
        return Codec{CLSID_WICPngDecoder, L"PNG"};
    if (signature.starts_with("BM"sv))
        return Codec{CLSID_WICBmpDecoder, L"BMP"};
    if (signature.starts_with("GIF87a"sv) || signature.starts_with("GIF89a"sv))
        return Codec{CLSID_WICGifDecoder, L"GIF"};
    if (!rawCandidate && (signature.starts_with("II\x2a\0"sv) || signature.starts_with("MM\0\x2a"sv)))
        return Codec{CLSID_WICTiffDecoder, L"TIFF"};
    if (signature.starts_with("\0\0\x01\0"sv))
        return Codec{CLSID_WICIcoDecoder, L"ICO"};
    if (signature.starts_with("II\xbc"sv))
        return Codec{CLSID_WICWmpDecoder, L"JPEG XR"};
    if (signature.starts_with("DDS "sv))
        return Codec{CLSID_WICDdsDecoder, L"DDS"};
    if (signature.starts_with("\xff\x0a"sv) || signature.starts_with("\0\0\0\x0cJXL \r\n\x87\n"sv))
        return Codec{jpegXlDecoder, L"JPEG XL", Error::needsJpegXl};
    if (signature.size() >= 8 && signature.substr(4, 4) == "ftyp"sv)
        return heifCodec(file, bytes, signature);
    return {};
}

bool videoDecoderInstalled(const GUID& format)
{
    const MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, format};
    IMFActivate** found{};
    UINT32 count{};
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                         MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE, &input, nullptr,
                         &found, &count)))
        return true;
    for (auto* item : std::span(found, count))
        item->Release();
    CoTaskMemFree(static_cast<void*>(found));
    return count != 0;
}

ComPtr<IWICColorTransform> convertToSrgb(IWICImagingFactory* factory, IWICBitmapSource* source,
                                         IWICColorContext* profile)
{
    ComPtr<IWICColorTransform> transform;
    ComPtr<IWICColorContext> srgb;
    if (SUCCEEDED(factory->CreateColorContext(srgb.put())) && SUCCEEDED(srgb->InitializeFromExifColorSpace(1)) &&
        SUCCEEDED(factory->CreateColorTransformer(transform.put())) &&
        SUCCEEDED(transform->Initialize(source, profile, srgb.get(), GUID_WICPixelFormat32bppBGRA)))
        return transform;
    return {};
}

bool rendersAsSrgb(IWICImagingFactory* factory, IWICColorContext* profile)
{
    constexpr std::size_t levels = 6;
    constexpr std::size_t count = levels * levels * levels;
    std::array<std::uint8_t, count * 4> swatches{};
    for (std::size_t i = 0; i < count; ++i) {
        swatches[i * 4] = std::uint8_t(i % levels * 51);
        swatches[i * 4 + 1] = std::uint8_t(i / levels % levels * 51);
        swatches[i * 4 + 2] = std::uint8_t(i / (levels * levels) * 51);
        swatches[i * 4 + 3] = 255;
    }
    ComPtr<IWICBitmap> source;
    if (FAILED(factory->CreateBitmapFromMemory(count, 1, GUID_WICPixelFormat32bppBGRA, UINT(swatches.size()),
                                               UINT(swatches.size()), swatches.data(), source.put())))
        return false;
    const auto transform = convertToSrgb(factory, source.get(), profile);
    auto converted = swatches;
    if (!transform ||
        FAILED(transform->CopyPixels(nullptr, UINT(converted.size()), UINT(converted.size()), converted.data())))
        return false;
    return std::ranges::equal(swatches, converted, [](int before, int after) { return std::abs(before - after) <= 1; });
}

}

unsigned number(IWICMetadataQueryReader* reader, const wchar_t* key)
{
    const Property property(reader, key);
    const auto& value = property.get();
    if (value.vt == VT_UI1)
        return value.bVal;
    if (value.vt == VT_UI2)
        return value.uiVal;
    if (value.vt == VT_UI4)
        return value.ulVal;
    return 0;
}

ComPtr<IWICImagingFactory> imagingFactory()
{
    ComPtr<IWICImagingFactory> factory;
    check(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                           reinterpret_cast<void**>(factory.put())),
          Error::system);
    return factory;
}

ComPtr<IWICColorTransform> colorTransform(IWICImagingFactory* factory, IWICBitmapSource* source,
                                          IWICColorContext* profile)
{
    if (!profile || rendersAsSrgb(factory, profile))
        return {};
    return convertToSrgb(factory, source, profile);
}

namespace {

bool extendedRange(IWICImagingFactory* factory, REFWICPixelFormatGUID format)
{
    ComPtr<IWICComponentInfo> component;
    ComPtr<IWICPixelFormatInfo2> info;
    WICPixelFormatNumericRepresentation numbers{};
    return SUCCEEDED(factory->CreateComponentInfo(format, component.put())) &&
           SUCCEEDED(component->QueryInterface(IID_IWICPixelFormatInfo2, reinterpret_cast<void**>(info.put()))) &&
           SUCCEEDED(info->GetNumericRepresentation(&numbers)) &&
           (numbers == WICPixelFormatNumericRepresentationFloat || numbers == WICPixelFormatNumericRepresentationFixed);
}

void scaleExtended(IWICImagingFactory* factory, IWICBitmapSource* source, Size size, Image& image, bool scaled)
{
    ComPtr<IWICFormatConverter> linear;
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> output;
    if (scaled) {
        check(factory->CreateFormatConverter(linear.put()));
        check(linear->Initialize(source, GUID_WICPixelFormat64bppPRGBAHalf, WICBitmapDitherTypeNone, nullptr, 0,
                                 WICBitmapPaletteTypeCustom));
        check(factory->CreateBitmapScaler(scaler.put()));
        check(scaler->Initialize(linear.get(), size.width, size.height, WICBitmapInterpolationModeFant));
        source = scaler.get();
    }
    check(factory->CreateFormatConverter(output.put()));
    check(output->Initialize(source, GUID_WICPixelFormat64bppRGBAHalf, WICBitmapDitherTypeNone, nullptr, 0,
                             WICBitmapPaletteTypeCustom));
    image.hdr = true;
    image.opaque = false;
    image.pixels.resize(bufferBytes(size, 8));
    check(output->CopyPixels(nullptr, size.width * 8, UINT(image.pixels.size()), image.pixels.data()));
}

}

void scaleBitmap(IWICImagingFactory* factory, IWICBitmapSource* source, Size size, IWICColorContext* profile,
                 Image& image, const DecodeOptions& options)
{
    checkCancel(options);
    image.size = size;
    WICPixelFormatGUID format{};
    check(source->GetPixelFormat(&format));
    Size sourceSize;
    check(source->GetSize(&sourceSize.width, &sourceSize.height));
    const bool scaled = sourceSize != size;
    if (extendedRange(factory, format) || (format == GUID_WICPixelFormat32bppRGBE && options.wantsHdr())) {
        scaleExtended(factory, source, size, image, scaled);
        return;
    }
    image.pixels.resize(bufferBytes(size));
    image.opaque = format == GUID_WICPixelFormat24bppBGR || format == GUID_WICPixelFormat24bppRGB ||
                   format == GUID_WICPixelFormat32bppBGR || format == GUID_WICPixelFormat8bppGray;
    const bool convertLast = scaled && (image.opaque || format == GUID_WICPixelFormat32bppBGRA);

    ComPtr<IWICColorTransform> color;
    const auto convertColors = [&] {
        color = colorTransform(factory, source, profile);
        if (color)
            source = color.get();
    };
    if (!convertLast) {
        convertColors();
        check(source->GetPixelFormat(&format));
    }
    ComPtr<IWICFormatConverter> premultiplied;
    ComPtr<IWICBitmapScaler> scaler;
    if (scaled) {
        if (!image.opaque && format != GUID_WICPixelFormat32bppPBGRA) {
            check(factory->CreateFormatConverter(premultiplied.put()));
            check(premultiplied->Initialize(source, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                            WICBitmapPaletteTypeCustom));
            source = premultiplied.get();
        }
        check(factory->CreateBitmapScaler(scaler.put()));
        check(scaler->Initialize(source, size.width, size.height, WICBitmapInterpolationModeFant));
        source = scaler.get();
        check(source->GetPixelFormat(&format));
    }

    ComPtr<IWICFormatConverter> bgra;
    if (format != GUID_WICPixelFormat32bppBGRA) {
        check(factory->CreateFormatConverter(bgra.put()));
        check(bgra->Initialize(source, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                               WICBitmapPaletteTypeCustom));
        source = bgra.get();
    }
    if (convertLast)
        convertColors();
    check(source->CopyPixels(nullptr, size.width * 4, UINT(image.pixels.size()), image.pixels.data()));
    checkCancel(options);
}

ComPtr<IWICBitmapSource> clipped(IWICImagingFactory* factory, IWICBitmapSource* source, const Region& region)
{
    ComPtr<IWICBitmapClipper> clipper;
    const WICRect area{INT(region.left), INT(region.top), INT(region.size.width), INT(region.size.height)};
    check(factory->CreateBitmapClipper(clipper.put()));
    check(clipper->Initialize(source, &area));
    ComPtr<IWICBitmapSource> result;
    check(clipper->QueryInterface(IID_IWICBitmapSource, reinterpret_cast<void**>(result.put())));
    return result;
}

void scaleView(IWICImagingFactory* factory, IWICBitmapSource* source, IWICColorContext* profile, Image& image,
               const DecodeOptions& options)
{
    const Size oriented = image.metadata.oriented;
    const Region view = viewOf(oriented, options);
    image.area = view;
    ComPtr<IWICBitmapSource> part;
    if (options.region) {
        Size available;
        check(source->GetSize(&available.width, &available.height));
        const auto across = [&](unsigned x) { return unsigned(std::uint64_t(x) * available.width / oriented.width); };
        const auto down = [&](unsigned y) { return unsigned(std::uint64_t(y) * available.height / oriented.height); };
        const unsigned left = std::min(across(view.left), available.width - 1);
        const unsigned top = std::min(down(view.top), available.height - 1);
        part = clipped(factory, source,
                       {left,
                        top,
                        {std::max(1u, across(view.left + view.size.width) - left),
                         std::max(1u, down(view.top + view.size.height) - top)}});
        source = part.get();
    }
    Size size;
    check(source->GetSize(&size.width, &size.height));
    scaleBitmap(factory, source, previewSize(size, 1, options), profile, image, options);
}

namespace {

ComPtr<IWICBitmap> withAlpha(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame, Size size)
{
    ComPtr<FrameTransform> transform;
    WICPixelFormatGUID alpha = GUID_WICPixelFormat8bppAlpha;
    WICPixelFormatGUID color{};
    if (FAILED(frame->QueryInterface(frameTransformId, reinterpret_cast<void**>(transform.put()))) ||
        FAILED(transform->GetClosestPixelFormat(&alpha)) || alpha != GUID_WICPixelFormat8bppAlpha ||
        FAILED(frame->GetPixelFormat(&color)) || color != GUID_WICPixelFormat32bppBGR)
        return {};
    std::vector<std::uint8_t> opacity(std::size_t(size.width) * size.height);
    check(transform->CopyPixels(nullptr, size.width, size.height, &alpha, WICBitmapTransformRotate0, size.width,
                                UINT(opacity.size()), opacity.data()));
    ComPtr<IWICBitmap> merged;
    bufferBytes(size);
    check(factory->CreateBitmap(size.width, size.height, GUID_WICPixelFormat32bppBGRA, WICBitmapCacheOnLoad,
                                merged.put()));
    ComPtr<IWICBitmapLock> lock;
    UINT stride{}, bytes{};
    BYTE* pixels{};
    check(merged->Lock(nullptr, WICBitmapLockWrite, lock.put()));
    check(lock->GetStride(&stride));
    check(lock->GetDataPointer(&bytes, &pixels));
    check(frame->CopyPixels(nullptr, stride, bytes, pixels));
    for (unsigned y = 0; y < size.height; ++y)
        for (unsigned x = 0; x < size.width; ++x)
            pixels[std::size_t(y) * stride + std::size_t(x) * 4 + 3] = opacity[std::size_t(y) * size.width + x];
    return merged;
}

Image decodeFrame(const Codec& codec, const std::wstring& path, HANDLE file, std::uint64_t bytes,
                  std::string_view signature, const std::optional<PngColor>& png, const DecodeOptions& options)
{
    auto factory = imagingFactory();
    ComPtr<IWICStream> stream;
    check(factory->CreateStream(stream.put()), Error::system);
    check(stream->InitializeFromFilename(path.c_str(), GENERIC_READ), Error::unreadable);
    ComPtr<IWICBitmapDecoder> decoder;
    const bool heif = codec.decoder == CLSID_WICHeifDecoder;
    check(CoCreateInstance(codec.decoder, nullptr, CLSCTX_INPROC_SERVER, IID_IWICBitmapDecoder,
                           reinterpret_cast<void**>(decoder.put())),
          heif ? Error::needsHeif : codec.missing);
    check(decoder->Initialize(stream.get(), WICDecodeMetadataCacheOnDemand));
    Image image;
    image.metadata.format = codec.format;
    ComPtr<IWICBitmapFrameDecode> frame;
    check(decoder->GetFrame(0, frame.put()));
    Size stored;
    check(frame->GetSize(&stored.width, &stored.height));
    checkDimensions(stored, maxRasterPixels);
    ComPtr<IWICMetadataQueryReader> reader;
    frame->GetMetadataQueryReader(reader.put());
    const unsigned tagged = metadata(reader.get(), image.metadata);
    const unsigned orientation = heif ? 1 : tagged;
    Size canvas = stored;
    unsigned left{}, top{};
    if (codec.decoder == CLSID_WICGifDecoder) {
        check(decoder->GetFrameCount(&image.metadata.frames));
        ComPtr<IWICMetadataQueryReader> global;
        decoder->GetMetadataQueryReader(global.put());
        const Size logical{number(global.get(), L"/logscrdesc/Width"), number(global.get(), L"/logscrdesc/Height")};
        if (logical.width && logical.height) {
            canvas = logical;
            left = number(reader.get(), L"/imgdesc/Left");
            top = number(reader.get(), L"/imgdesc/Top");
            if (left + stored.width > canvas.width || top + stored.height > canvas.height)
                throw Failure(Error::corrupt);
        }
    }
    checkDimensions(canvas, maxRasterPixels);
    image.metadata.stored = canvas;
    image.metadata.oriented = orientedSize(canvas, orientation);
    WICPixelFormatGUID format{};
    check(frame->GetPixelFormat(&format));
    if (codec.decoder == CLSID_WICPngDecoder && signature.size() > 24)
        image.metadata.bitDepth = static_cast<unsigned char>(signature[24]);
    if (codec.decoder == CLSID_WICJpegDecoder)
        image.metadata.bitDepth = 8;
    if (png) {
        image.metadata.colorSpace = png->primaries == 9 ? L"BT.2020" : png->primaries == 12 ? L"Display P3" : L"BT.709";
        image.metadata.dynamicRange = png->transfer == 16 ? L"PQ HDR" : L"HLG HDR";
    }
    const auto profile = png ? ComPtr<IWICColorContext>() : embeddedProfile(factory.get(), frame.get());
    unsigned primaries{};
    if (profile) {
        auto info = profileInfo(profile.get());
        image.metadata.colorSpace = std::move(info.name);
        primaries = info.srgbTransferPrimaries;
    } else if (!png && (number(reader.get(), L"/app1/ifd/exif/{ushort=40961}") == 1 ||
                        number(reader.get(), L"/ifd/exif/{ushort=40961}") == 1)) {
        image.metadata.colorSpace = L"sRGB";
        primaries = 1;
    }
    std::optional<JpegGain> gain;
    if (codec.decoder == CLSID_WICJpegDecoder && (options.metadataOnly || options.wantsHdr()))
        gain = jpegGain(file, bytes, orientation, image.metadata, options);
    if (options.metadataOnly && !extendedRange(factory.get(), format)) {
        image.size = image.metadata.oriented;
        if (codec.missing == Error::needsHevc)
            applyHeicGainMap(factory.get(), frame.get(), frame.get(), reader.get(), image.size, primaries, image,
                             options);
        return image;
    }

    image.area = viewOf(image.metadata.oriented, options);
    const Region view = storedRegion(image.area, canvas, orientation);
    const unsigned partLeft = std::max(left, view.left);
    const unsigned partTop = std::max(top, view.top);
    const unsigned partRight = std::min(left + stored.width, view.left + view.size.width);
    const unsigned partBottom = std::min(top + stored.height, view.top + view.size.height);
    const Size target = previewSize(view.size, orientation, options);
    if (partLeft >= partRight || partTop >= partBottom) {
        image.size = target;
        image.pixels.resize(bufferBytes(target));
        applyOrientation(image, orientation, options);
        return image;
    }
    const auto toTarget = [](unsigned value, unsigned targetSide, unsigned viewSide) {
        return unsigned(std::uint64_t(value) * targetSide / viewSide);
    };
    const unsigned targetLeft = toTarget(partLeft - view.left, target.width, view.size.width);
    const unsigned targetTop = toTarget(partTop - view.top, target.height, view.size.height);
    const Size region{std::max(1u, toTarget(partRight - view.left, target.width, view.size.width) - targetLeft),
                      std::max(1u, toTarget(partBottom - view.top, target.height, view.size.height) - targetTop)};
    const Region part{partLeft - left, partTop - top, {partRight - partLeft, partBottom - partTop}};
    const auto merged = heif ? withAlpha(factory.get(), frame.get(), stored) : ComPtr<IWICBitmap>();
    IWICBitmapSource* source = merged ? static_cast<IWICBitmapSource*>(merged.get()) : frame.get();
    ComPtr<IWICBitmapSource> clip;
    if (part.size != stored) {
        clip = clipped(factory.get(), source, part);
        source = clip.get();
    }
    if (codec.missing == Error::needsHevc && !extendedRange(factory.get(), format) &&
        applyHeicGainMap(factory.get(), frame.get(), source, reader.get(), region, primaries, image, options))
        return image;
    if (png)
        scaleHdrPng(factory.get(), source, region, *png, image, options);
    else
        scaleBitmap(factory.get(), source, region, gain && primaries ? nullptr : profile.get(), image, options);
    if (image.hdr) {
        const bool relative = codec.decoder == CLSID_WICTiffDecoder || codec.decoder == CLSID_WICBmpDecoder;
        toneMap(image, heif || png ? Light::absolute : relative ? Light::relative : Light::either, options);
    }

    if (region != target) {
        std::vector<std::uint8_t> pixels(bufferBytes(target));
        for (unsigned y = 0; y < region.height; ++y)
            if (targetTop + y < target.height && targetLeft < target.width)
                std::memcpy(pixels.data() + (std::size_t(targetTop + y) * target.width + targetLeft) * 4,
                            image.pixels.data() + std::size_t(y) * region.width * 4,
                            std::size_t(std::min(region.width, target.width - targetLeft)) * 4);
        image.pixels = std::move(pixels);
        image.size = target;
        image.opaque = false;
    }
    applyOrientation(image, orientation, options);
    if (gain)
        applyGainMap(*gain, primaries, image, options);
    return image;
}

}

Image decodeJpeg(std::span<const std::uint8_t> contents, const DecodeOptions& options)
{
    const auto factory = imagingFactory();
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    Image image;
    Size size;
    check(factory->CreateStream(stream.put()), Error::system);
    check(stream->InitializeFromMemory(const_cast<BYTE*>(contents.data()), DWORD(contents.size())), Error::system);
    check(CoCreateInstance(CLSID_WICJpegDecoder, nullptr, CLSCTX_INPROC_SERVER, IID_IWICBitmapDecoder,
                           reinterpret_cast<void**>(decoder.put())),
          Error::system);
    check(decoder->Initialize(stream.get(), WICDecodeMetadataCacheOnDemand));
    check(decoder->GetFrame(0, frame.put()));
    check(frame->GetSize(&size.width, &size.height));
    checkDimensions(size, maxRasterPixels);
    scaleBitmap(factory.get(), frame.get(), size, nullptr, image, options);
    return image;
}

std::optional<Image> decodeRaster(const std::wstring& path, HANDLE file, std::uint64_t bytes,
                                  std::string_view signature, bool rawCandidate, const DecodeOptions& options)
{
    const auto codec = codecFor(file, bytes, signature, rawCandidate);
    if (!codec)
        return {};
    if (codec->decoder == CLSID_WICDdsDecoder) {
        if (auto image = decodeBlockDds(file, bytes, options))
            return image;
    }
    try {
        const auto png = codec->decoder == CLSID_WICPngDecoder ? pngColor(file, bytes, options) : std::nullopt;
        return decodeFrame(*codec, path, file, bytes, signature, png, options);
    } catch (const Failure& failure) {
        if (failure.code == Error::corrupt &&
            ((codec->missing == Error::needsHevc && !videoDecoderInstalled(MFVideoFormat_HEVC)) ||
             (codec->missing == Error::needsAv1 && !videoDecoderInstalled(MFVideoFormat_AV1))))
            throw Failure(codec->missing);
        throw;
    }
}

}
