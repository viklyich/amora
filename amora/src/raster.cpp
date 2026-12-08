#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <propvarutil.h>

namespace qview {
namespace {

#ifndef __IWICBitmapSourceTransform_INTERFACE_DEFINED__
struct IWICBitmapSourceTransform : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CopyPixels(const WICRect*, UINT, UINT, WICPixelFormatGUID*,
                                                 WICBitmapTransformOptions, UINT, UINT, BYTE*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetClosestSize(UINT*, UINT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetClosestPixelFormat(WICPixelFormatGUID*) = 0;
    virtual HRESULT STDMETHODCALLTYPE DoesSupportTransform(WICBitmapTransformOptions, BOOL*) = 0;
};
#endif
constexpr GUID bitmapSourceTransformId{0x3b16811b, 0x6a43, 0x4ec9,
                                       {0xb7, 0x13, 0x3d, 0x5a, 0x0c, 0x13, 0xb9, 0x40}};

class Property {
    PROPVARIANT value_{};

public:
    Property(IWICMetadataQueryReader* reader, const wchar_t* key)
    {
        if (reader)
            reader->GetMetadataByName(key, &value_);
    }
    ~Property() { PropVariantClear(&value_); }
    const PROPVARIANT& get() const { return value_; }
};

unsigned number(IWICMetadataQueryReader* reader, const wchar_t* key)
{
    const Property property(reader, key);
    const auto& value = property.get();
    if (value.vt == VT_UI1) return value.bVal;
    if (value.vt == VT_UI2) return value.uiVal;
    if (value.vt == VT_UI4) return value.ulVal;
    return 0;
}

std::wstring text(IWICMetadataQueryReader* reader, std::initializer_list<const wchar_t*> keys)
{
    for (const auto* key : keys) {
        const Property property(reader, key);
        const auto& value = property.get();
        if (value.vt == VT_LPWSTR && value.pwszVal)
            return value.pwszVal;
        if (value.vt == VT_LPSTR && value.pszVal) {
            const int length = MultiByteToWideChar(CP_ACP, 0, value.pszVal, -1, nullptr, 0);
            if (length <= 1 || length > 4096)
                continue;
            std::wstring result(length, L'\0');
            MultiByteToWideChar(CP_ACP, 0, value.pszVal, -1, result.data(), length);
            result.pop_back();
            return result;
        }
    }
    return {};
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
    meta.captured = text(reader, {L"/app1/ifd/exif/{ushort=36867}", L"/ifd/exif/{ushort=36867}",
                                  L"/eXIf/ifd/exif/{ushort=36867}"});
    for (const auto* key : {L"/app1/ifd/exif/{ushort=33434}", L"/ifd/exif/{ushort=33434}",
                            L"/eXIf/ifd/exif/{ushort=33434}"}) {
        const Property value(reader, key);
        if (value.get().vt == VT_UI8) {
            const auto rational = value.get().uhVal;
            if (rational.HighPart)
                meta.exposure = exposureLabel(double(rational.LowPart) / rational.HighPart);
            break;
        }
    }
    for (const auto* key : {L"/app1/ifd/exif/{ushort=34855}", L"/ifd/exif/{ushort=34855}",
                            L"/eXIf/ifd/exif/{ushort=34855}"}) {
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
            SUCCEEDED(owners[i]->GetProfileBytes(0, nullptr, &bytes)) && bytes <= 4 * 1024 * 1024)
            return std::move(owners[i]);
    }
    return {};
}

ComPtr<IWICBitmap> jpegPyramid(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame,
                              Size original, Size target)
{
    if (target == original)
        return {};
    ComPtr<IWICBitmapSourceTransform> transform;
    if (FAILED(frame->QueryInterface(bitmapSourceTransformId,
                                    reinterpret_cast<void**>(transform.put()))))
        return {};

    UINT width = target.width;
    UINT height = target.height;
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    if (FAILED(transform->GetClosestSize(&width, &height)) ||
        width < target.width || height < target.height || width >= original.width ||
        height >= original.height || std::uint64_t(width) * height > 16'000'000 ||
        FAILED(transform->GetClosestPixelFormat(&format)))
        return {};
    ComPtr<IWICBitmap> reduced;
    ComPtr<IWICBitmapLock> lock;
    UINT stride{}, bytes{};
    BYTE* data{};
    if (FAILED(factory->CreateBitmap(width, height, format, WICBitmapCacheOnLoad, reduced.put())) ||
        FAILED(reduced->Lock(nullptr, WICBitmapLockWrite, lock.put())) ||
        FAILED(lock->GetStride(&stride)) || FAILED(lock->GetDataPointer(&bytes, &data)) ||
        FAILED(transform->CopyPixels(nullptr, width, height, &format, WICBitmapTransformRotate0,
                                     stride, bytes, data)))
        return {};
    return reduced;
}

std::wstring formatName(REFGUID container)
{
    if (container == GUID_ContainerFormatJpeg) return L"JPEG";
    if (container == GUID_ContainerFormatPng) return L"PNG";
    if (container == GUID_ContainerFormatBmp) return L"BMP";
    if (container == GUID_ContainerFormatGif) return L"GIF";
    if (container == GUID_ContainerFormatTiff) return L"TIFF";
    if (container == GUID_ContainerFormatIco) return L"ICO";
    throw Failure(Error::unsupported);
}

const CLSID& rasterDecoder(std::span<const char> signature, const std::wstring& path)
{
    const auto startsWith = [signature](const char* bytes, std::size_t count) {
        return signature.size() >= count && std::memcmp(signature.data(), bytes, count) == 0;
    };
    if (startsWith("\xff\xd8", 2)) return CLSID_WICJpegDecoder;
    if (startsWith("\x89PNG\r\n\x1a\n", 8)) return CLSID_WICPngDecoder;
    if (startsWith("BM", 2)) return CLSID_WICBmpDecoder;
    if (startsWith("GIF87a", 6) || startsWith("GIF89a", 6)) return CLSID_WICGifDecoder;
    if (startsWith("II\x2a\0", 4) || startsWith("MM\0\x2a", 4)) return CLSID_WICTiffDecoder;
    if (startsWith("\0\0\x01\0", 4)) return CLSID_WICIcoDecoder;
    const auto suffix = extension(path);
    for (const auto* known : {L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".tif", L".tiff", L".ico", L".webp"}) {
        if (suffix == known)
            throw Failure(Error::corrupt);
    }
    throw Failure(Error::unsupported);
}

}

ComPtr<IWICImagingFactory> imagingFactory()
{
    ComPtr<IWICImagingFactory> factory;
    check(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER,
                           IID_IWICImagingFactory, reinterpret_cast<void**>(factory.put())), Error::system);
    return factory;
}

ComPtr<IWICColorTransform> colorTransform(IWICImagingFactory* factory,
                                         IWICBitmapSource* source, IWICColorContext* profile)
{
    ComPtr<IWICColorTransform> transform;
    ComPtr<IWICColorContext> srgb;
    if (profile && SUCCEEDED(factory->CreateColorContext(srgb.put())) &&
        SUCCEEDED(srgb->InitializeFromExifColorSpace(1)) &&
        SUCCEEDED(factory->CreateColorTransformer(transform.put())) &&
        SUCCEEDED(transform->Initialize(source, profile, srgb.get(), GUID_WICPixelFormat32bppBGRA)))
        return transform;
    return {};
}

void scaleBitmap(IWICImagingFactory* factory, IWICBitmapSource* source, Size size,
                 Image& image, const DecodeOptions& options)
{
    checkCancel(options);
    image.size = size;
    image.pixels.resize(bufferBytes(size));
    Size sourceSize;
    check(source->GetSize(&sourceSize.width, &sourceSize.height));
    WICPixelFormatGUID format{};
    check(source->GetPixelFormat(&format));

    ComPtr<IWICFormatConverter> premultiplied;
    ComPtr<IWICBitmapScaler> scaler;
    if (sourceSize != size) {
        const bool opaque = format == GUID_WICPixelFormat24bppBGR ||
                            format == GUID_WICPixelFormat24bppRGB ||
                            format == GUID_WICPixelFormat8bppGray;
        if (!opaque && format != GUID_WICPixelFormat32bppPBGRA) {
            check(factory->CreateFormatConverter(premultiplied.put()));
            check(premultiplied->Initialize(source, GUID_WICPixelFormat32bppPBGRA,
                                            WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom));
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
        check(bgra->Initialize(source, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                               nullptr, 0, WICBitmapPaletteTypeCustom));
        source = bgra.get();
    }
    check(source->CopyPixels(nullptr, size.width * 4, UINT(image.pixels.size()), image.pixels.data()));
    checkCancel(options);
}

Image decodeRaster(const std::wstring& path, std::span<const char> signature,
                   const DecodeOptions& options)
{
    const CLSID& clsid = rasterDecoder(signature, path);
    auto factory = imagingFactory();
    ComPtr<IWICStream> stream;
    check(factory->CreateStream(stream.put()), Error::system);
    check(stream->InitializeFromFilename(path.c_str(), GENERIC_READ), Error::unreadable);
    ComPtr<IWICBitmapDecoder> decoder;
    check(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_IWICBitmapDecoder,
                           reinterpret_cast<void**>(decoder.put())), Error::system);
    check(decoder->Initialize(stream.get(), WICDecodeMetadataCacheOnDemand));
    WICPixelFormatGUID container{};
    check(decoder->GetContainerFormat(&container));
    Image image;
    image.metadata.format = formatName(container);
    ComPtr<IWICBitmapFrameDecode> frame;
    check(decoder->GetFrame(0, frame.put()));
    Size stored;
    check(frame->GetSize(&stored.width, &stored.height));
    checkDimensions(stored, maxRasterPixels);
    ComPtr<IWICMetadataQueryReader> reader;
    frame->GetMetadataQueryReader(reader.put());
    const unsigned orientation = metadata(reader.get(), image.metadata);
    Size canvas = stored;
    unsigned left{}, top{};
    if (container == GUID_ContainerFormatGif) {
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

    const Size target = previewSize(canvas, orientation, options);
    const unsigned targetLeft = left * target.width / canvas.width;
    const unsigned targetTop = top * target.height / canvas.height;
    const Size region{std::max(1u, (left + stored.width) * target.width / canvas.width - targetLeft),
                      std::max(1u, (top + stored.height) * target.height / canvas.height - targetTop)};
    auto reduced = container == GUID_ContainerFormatJpeg
        ? jpegPyramid(factory.get(), frame.get(), stored, region) : ComPtr<IWICBitmap>();
    IWICBitmapSource* source = reduced ? static_cast<IWICBitmapSource*>(reduced.get()) : frame.get();
    const auto profile = embeddedProfile(factory.get(), frame.get());
    auto color = colorTransform(factory.get(), source, profile.get());
    scaleBitmap(factory.get(), color ? color.get() : source, region, image, options);

    if (canvas != stored || left || top) {
        std::vector<std::uint8_t> pixels(bufferBytes(target));
        for (unsigned y = 0; y < region.height; ++y)
            if (targetTop + y < target.height && targetLeft < target.width)
                std::memcpy(pixels.data() + (std::size_t(targetTop + y) * target.width + targetLeft) * 4,
                            image.pixels.data() + std::size_t(y) * region.width * 4,
                            std::min(region.width, target.width - targetLeft) * 4);
        image.pixels = std::move(pixels);
        image.size = target;
    }
    applyOrientation(image, orientation, options);
    return image;
}

}
