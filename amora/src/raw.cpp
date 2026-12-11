#include "windows_codec.h"

#include <cmath>
#include <ctime>
#include <libraw/libraw.h>

namespace qview {
namespace {

void checkRaw(int code)
{
    if (code == LIBRAW_SUCCESS)
        return;
    switch (code) {
    case LIBRAW_FILE_UNSUPPORTED:
        throw Failure(Error::unsupported);
    case LIBRAW_TOO_BIG:
    case LIBRAW_UNSUFFICIENT_MEMORY:
        throw Failure(Error::tooLarge);
    case LIBRAW_CANCELLED_BY_CALLBACK:
        throw Failure(Error::cancelled);
    default:
        throw Failure(Error::corrupt);
    }
}

// NOLINTNEXTLINE(misc-const-correctness)
int onRawProgress(void* context, LibRaw_progress, int, int)
{
    const auto* options = static_cast<const DecodeOptions*>(context);
    return options->cancelled && options->cancelled->load(std::memory_order_relaxed);
}

void readNormalOrientation(void* context, int tag, int type, int count, unsigned order, void* stream, INT64)
{
    if ((tag & 0xffff) != 0x0112 || type != 3 || count != 1)
        return;
    unsigned char value[2]{};
    auto* input = static_cast<LibRaw_abstract_datastream*>(stream);
    if (input->read(value, 1, sizeof(value)) == sizeof(value)) {
        const bool normal = order == 0x4949 ? value[0] == 1 && value[1] == 0 : value[0] == 0 && value[1] == 1;
        if (normal)
            *static_cast<bool*>(context) = true;
    }
}

std::wstring cameraString(const char* text)
{
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    if (count > 1) {
        std::wstring result(std::size_t(count), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, result.data(), count);
        result.pop_back();
        return result;
    }
    std::wstring result;
    for (; *text; ++text)
        result.push_back(static_cast<unsigned char>(*text));
    return result;
}

}

Image decodeRaw(const std::wstring& path, const std::wstring& format, const DecodeOptions& options)
{
    Image image;
    const auto factory = imagingFactory();
    ComPtr<IWICBitmap> source;
    {
        bool normalOrientationTagged{};
        LibRaw raw;
        raw.set_progress_handler(onRawProgress, const_cast<DecodeOptions*>(&options));
        raw.set_exifparser_handler(readNormalOrientation, &normalOrientationTagged);
        raw.imgdata.rawparams.max_raw_memory_mb = 384;
        checkRaw(raw.open_file(path.c_str()));

        const auto& sizes = raw.imgdata.sizes;
        auto& param = raw.imgdata.params;
        const auto& other = raw.imgdata.other;
        constexpr unsigned orientations[] = {1, 2, 4, 3, 5, 8, 6, 7};
        const unsigned orientation = sizes.flip >= 0 && sizes.flip < 8 ? orientations[sizes.flip] : 0;
        checkDimensions({sizes.raw_width, sizes.raw_height}, 64'000'000);
        checkDimensions({sizes.width, sizes.height}, 64'000'000);
        image.metadata.stored = {sizes.raw_width, sizes.raw_height};
        image.metadata.oriented = orientedSize({sizes.width, sizes.height}, orientation);
        if (orientation != 1 || normalOrientationTagged)
            image.metadata.orientation = orientationLabel(orientation);
        image.metadata.format = format + L" (sensor RAW)";
        image.metadata.make = cameraString(raw.imgdata.idata.make);
        image.metadata.model = cameraString(raw.imgdata.idata.model);
        image.metadata.lens = cameraString(raw.imgdata.lens.Lens);
        image.metadata.focalLength = other.focal_len;
        image.metadata.aperture = other.aperture;
        if (raw.imgdata.color.raw_bps <= 32)
            image.metadata.bitDepth = raw.imgdata.color.raw_bps;
        setExposure(image.metadata, other.shutter);
        if (other.iso_speed > 0 && other.iso_speed < 1'000'000)
            image.metadata.iso = std::to_wstring(std::lround(other.iso_speed));
        if (other.timestamp > 0) {
            std::tm captured{};
            wchar_t date[32]{};
            if (localtime_s(&captured, &other.timestamp) == 0 &&
                std::wcsftime(date, std::size(date), L"%Y-%m-%d %H:%M:%S", &captured))
                image.metadata.captured = date;
        }
        if (options.metadataOnly) {
            int width{}, height{}, colors{}, bits{};
            raw.get_mem_image_format(&width, &height, &colors, &bits);
            image.size = image.metadata.oriented = {unsigned(width), unsigned(height)};
            return image;
        }

        const Region view = viewOf(image.metadata.oriented, options);
        const Size shown = previewSize(view.size, 1, options);
        const Size requested{unsigned(std::uint64_t(image.metadata.oriented.width) * shown.width / view.size.width),
                             unsigned(std::uint64_t(image.metadata.oriented.height) * shown.height / view.size.height)};
        if (raw.imgdata.idata.filters >= 1000 && image.metadata.oriented.width / 2 >= requested.width &&
            image.metadata.oriented.height / 2 >= requested.height)
            param.half_size = 1;
        if (std::uint64_t(requested.width) * 4 < std::uint64_t(image.metadata.oriented.width) * 3)
            param.user_qual = raw.imgdata.idata.filters >= 1000 ? 2 : 0;
        param.output_color = 1;
        param.output_bps = 8;
        param.gamm[0] = 1.0 / 2.4;
        param.gamm[1] = 12.92;
        const auto* wb = raw.imgdata.color.cam_mul;
        param.use_camera_wb = wb[0] > 0 && wb[1] > 0 && wb[2] > 0;

        checkCancel(options);
        checkRaw(raw.unpack());
        checkRaw(raw.dcraw_process());
        checkCancel(options);
        int width{}, height{}, colors{}, bits{};
        raw.get_mem_image_format(&width, &height, &colors, &bits);
        if (width <= 0 || height <= 0 || (colors != 1 && colors != 3) || bits != 8)
            throw Failure(Error::unsupported);
        const Size processed{unsigned(width), unsigned(height)};
        if (!param.half_size)
            image.metadata.oriented = processed;
        checkDimensions(processed, maxBufferBytes / unsigned(colors));
        check(factory->CreateBitmap(processed.width, processed.height,
                                    colors == 3 ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat8bppGray,
                                    WICBitmapCacheOnLoad, source.put()));
        ComPtr<IWICBitmapLock> lock;
        UINT stride{}, bytes{};
        BYTE* pixels{};
        check(source->Lock(nullptr, WICBitmapLockWrite, lock.put()));
        check(lock->GetStride(&stride));
        check(lock->GetDataPointer(&bytes, &pixels));
        checkRaw(raw.copy_mem_image(pixels, int(stride), 1));
    }
    scaleView(factory.get(), source.get(), nullptr, image, options);
    return image;
}

}
