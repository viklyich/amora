#include "../libraw/parallel.h"
#include "../libraw/xtrans_grid.h"
#include "windows_codec.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <libraw/libraw.h>

namespace qview {

struct RawCalibration {
    FileRevision revision;
    bool hdr{};
    unsigned short peak{};
    int saturation{};
    int fineWhite{};
    int fastWhite{};
};

namespace {

void checkRaw(int code);

class Sensor final : public LibRaw {
    static constexpr unsigned padding = 24;
    unsigned short fullPeak_{};
    unsigned split_{};
    Region retained_{};
    using Linear = std::array<unsigned short, 3>;
    std::unique_ptr<Linear[]> detail_;

    void checkProgress(LibRaw_progress stage, int row, int rows) const
    {
        if (callbacks.progress_cb && callbacks.progress_cb(callbacks.progresscb_data, stage, row, rows))
            throw Failure(Error::cancelled);
    }

protected:
    void copy_bayer(unsigned short black[4], unsigned short* maximum) override
    {
        const auto& s = imgdata.sizes;
        if (imgdata.idata.filters == 1 || s.width + s.left_margin > s.raw_width ||
            s.height + s.top_margin > s.raw_height)
            return LibRaw::copy_bayer(black, maximum);
        const int shrink = libraw_internal_data.internal_output_params.shrink;
        const bool commonBlack = black[0] == black[1] && black[0] == black[2] && black[0] == black[3];
        std::array<unsigned short, maxLanes> peaks{};
        parallelRaw(laneCount(s.iheight), s.iheight, [&](int index, int lane) {
            unsigned short peak{};
            const unsigned end = std::min(unsigned(s.height), unsigned(index + 1) << shrink);
            auto* row = imgdata.image + std::size_t(index) * s.iwidth;
            for (unsigned y = unsigned(index) << shrink; y < end; ++y) {
                checkProgress(LIBRAW_PROGRESS_RAW2_IMAGE, int(y), s.height);
                const auto* input =
                    imgdata.rawdata.raw_image + std::size_t(y + s.top_margin) * s.raw_pitch / 2 + s.left_margin;
                const auto copy = [&](unsigned x, int channel) {
                    const auto value = static_cast<unsigned short>(std::max(0, input[x] - black[channel]));
                    row[x >> shrink][channel] = value;
                    peak = std::max(peak, value);
                };
                if (imgdata.idata.filters == LIBRAW_XTRANS) {
                    const auto& pattern = imgdata.idata.xtrans[y % 6];
                    for (unsigned x = 0; x < s.width; ++x)
                        copy(x, pattern[x % 6]);
                } else {
                    const int even = FC(int(y), 0), odd = FC(int(y), 1);
                    unsigned x = 0;
                    for (; x + 1 < s.width; x += 2) {
                        copy(x, even);
                        copy(x + 1, odd);
                    }
                    if (x < s.width)
                        copy(x, even);
                }
                if (split_ && !imgdata.params.cropbox[0]) {
                    if (commonBlack) {
                        const auto high = *std::max_element(input + s.width, input + imgdata.rawdata.sizes.width);
                        peak = std::max(peak, static_cast<unsigned short>(std::max(0, high - black[0])));
                        continue;
                    }
                    for (unsigned x = s.width; x < imgdata.rawdata.sizes.width; ++x) {
                        const auto channel = imgdata.idata.filters == LIBRAW_XTRANS ? imgdata.idata.xtrans[y % 6][x % 6]
                                                                                    : FC(int(y), int(x));
                        peak = std::max(peak, static_cast<unsigned short>(std::max(0, input[x] - black[channel])));
                    }
                }
            }
            auto& high = peaks[std::size_t(lane)];
            high = std::max(high, peak);
        });
        *maximum = fullPeak_ ? fullPeak_ : std::ranges::max(peaks);
        if (split_)
            fullPeak_ = *maximum;
    }

    void scale_colors_loop(float scale[4]) override
    {
        const auto& s = imgdata.sizes;
        const auto* black = imgdata.color.cblack;
        if (black[0] || black[1] || black[2] || black[3] || (black[4] && black[5]))
            return LibRaw::scale_colors_loop(scale);
        parallelRaw(laneCount(s.iheight), s.iheight, [&](int y, int) {
            checkProgress(LIBRAW_PROGRESS_SCALE_COLORS, y, s.iheight);
            auto* row = imgdata.image + std::size_t(y) * s.iwidth;
            for (unsigned x = 0; x < s.iwidth; ++x)
                for (unsigned c = 0; c < 4; ++c)
                    row[x][c] =
                        static_cast<unsigned short>(std::min(65535.0f, std::max(0.0f, float(row[x][c]) * scale[c])));
        });
    }

    void lin_interpolate_loop(int* code, int period) override
    {
        const auto& s = imgdata.sizes;
        if (imgdata.idata.filters != LIBRAW_XTRANS || imgdata.idata.colors != 3 || period != 6 || s.height < 3)
            return LibRaw::lin_interpolate_loop(code, period);
        parallelRaw(laneCount(s.height - 2), s.height - 2, [&](int index, int) {
            const int y = index + 1;
            checkProgress(LIBRAW_PROGRESS_INTERPOLATE, y, s.height);
            const auto* row = code + std::size_t(y % period) * 16 * 32;
            for (int x = 1; x < s.width - 1; ++x) {
                const int pos = y * s.width + x;
                auto& pixel = imgdata.image[pos];
                const auto* entry = row + std::size_t(x % period) * 32;
                int sum[4]{};
                for (int n = *entry++; n > 0; --n, entry += 3) {
                    const int neighbor = pos + (entry[0] >> 2);
                    sum[entry[2]] += imgdata.image[neighbor][entry[2]] << entry[1];
                }
                pixel[entry[0]] = static_cast<unsigned short>(sum[entry[0]] * entry[1] >> 8);
                pixel[entry[2]] = static_cast<unsigned short>(sum[entry[2]] * entry[3] >> 8);
            }
        });
    }

    void convert_to_rgb_loop(float matrix[3][4]) override
    {
        if (libraw_internal_data.internal_output_params.raw_color || imgdata.idata.colors != 3) {
            if (split_)
                throw Failure(Error::unsupported);
            return LibRaw::convert_to_rgb_loop(matrix);
        }
        const auto& s = imgdata.sizes;
        const int lanes = laneCount(s.height);
        using Histogram = std::array<std::array<int, LIBRAW_HISTOGRAM_SIZE>, 3>;
        const auto counts = fullPeak_ && !split_ ? nullptr : std::make_unique<Histogram[]>(std::size_t(lanes));
        const unsigned offset = imgdata.params.cropbox[0];
        const unsigned start = split_ && offset ? split_ - offset : 0;
        const unsigned end = split_ && !offset ? split_ : unsigned(s.width);
        parallelRaw(lanes, s.height, [&](int y, int lane) {
            checkProgress(LIBRAW_PROGRESS_CONVERT_RGB, y, s.height);
            auto* row = imgdata.image + std::size_t(y) * s.width;
            for (unsigned x = start; x < end; ++x) {
                auto& pixel = row[x];
                const auto channel = [&](const float* m) {
                    const float value = m[0] * float(pixel[0]) + m[1] * float(pixel[1]) + m[2] * float(pixel[2]);
                    return static_cast<unsigned short>(std::min(65535.0f, std::max(0.0f, value)));
                };
                const auto red = channel(matrix[0]), green = channel(matrix[1]);
                pixel[2] = channel(matrix[2]);
                pixel[0] = red;
                pixel[1] = green;
                if (counts)
                    for (unsigned c = 0; c < 3; ++c)
                        ++counts[std::size_t(lane)][c][pixel[c] >> 3];
            }
            if (split_ && std::cmp_greater_equal(y, retained_.top) &&
                std::cmp_less(y, retained_.top + retained_.size.height)) {
                auto* dest = detail_.get() + std::size_t(unsigned(y) - retained_.top) * retained_.size.width;
                for (unsigned x = std::max(start + offset, retained_.left);
                     x < std::min(end + offset, retained_.left + retained_.size.width); ++x)
                    std::copy_n(row[x - offset], 3, dest[x - retained_.left].data());
            }
        });
        if (counts) {
            auto* histogram = libraw_internal_data.output_data.histogram;
            for (int lane = 0; lane < lanes; ++lane)
                for (unsigned c = 0; c < 3; ++c)
                    for (unsigned i = 0; i < LIBRAW_HISTOGRAM_SIZE; ++i)
                        histogram[c][i] += counts[std::size_t(lane)][c][i];
        }
    }

    bool needsRepair(Region region, const DecodeOptions& options) const
    {
        const auto& data = imgdata.rawdata;
        const auto& s = data.sizes;
        if (!data.ioparams.zero_is_bad)
            return false;
        for (unsigned y = region.top; y < region.top + region.size.height; ++y) {
            qview::checkCancel(options);
            const auto* line =
                data.raw_image + std::size_t(y + s.top_margin) * s.raw_pitch / 2 + s.left_margin + region.left;
            if (std::find(line, line + region.size.width, 0) != line + region.size.width)
                return true;
        }
        return false;
    }

public:
    void develop(Size full, const Region& view, unsigned orientation, bool bands, const DecodeOptions& options)
    {
        auto& data = imgdata.rawdata;
        if (!bands || data.ioparams.raw_color || full.width < 6 * LIBRAW_AHD_TILE ||
            std::uint64_t(view.size.width) * view.size.height * 3 > std::uint64_t(full.width) * full.height ||
            (data.ioparams.zero_is_bad && (data.color.cblack[4] || data.color.cblack[5])) ||
            needsRepair({0, 0, full}, options)) {
            checkRaw(dcraw_process());
            return;
        }
        data.ioparams.zero_is_bad = 0;
        libraw_internal_data.internal_output_params.zero_is_bad = 0;
        const bool xtrans = data.iparams.filters == LIBRAW_XTRANS;
        constexpr unsigned group = (LIBRAW_AHD_TILE - xtransOverlap) * maxLanes;
        constexpr unsigned border = 3 + xtransOverlap / 2;
        split_ = xtrans ? std::max(1u, full.width / 2 / group) * group + border : full.width / 4 * 2;
        const unsigned left = xtrans ? (split_ - padding) / 6 * 6 : split_ - padding;
        retained_ = storedRegion(view, full, orientation);
        detail_ =
            std::make_unique_for_overwrite<Linear[]>(bufferBytes(retained_.size, sizeof(Linear)) / sizeof(Linear));
        auto* box = imgdata.params.cropbox;
        box[2] = split_ + (xtrans ? border : padding);
        box[3] = full.height;
        checkRaw(dcraw_process());
        qview::checkCancel(options);
        free_image();
        box[0] = left;
        box[2] = full.width - left;
        checkRaw(dcraw_process());
        free_image();
        imgdata.sizes.width = data.sizes.width;
        imgdata.sizes.height = data.sizes.height;
    }

    bool canUnpackCrop() const
    {
        const auto& s = imgdata.sizes;
        return libraw_internal_data.unpacker_data.fuji_raw_type == 16 && imgdata.idata.filters == LIBRAW_XTRANS &&
               !libraw_internal_data.internal_output_params.zero_is_bad &&
               (!s.raw_pitch || s.raw_pitch == 2u * s.raw_width) &&
               std::ranges::none_of(s.mask, [](const auto& mask) { return mask[2] > 0 && mask[3] > 0; });
    }

    bool canCrop(Size active, int flip)
    {
        const auto& data = imgdata.rawdata;
        const auto& s = data.sizes;
        const auto& p = data.iparams;
        const auto* black = data.color.cblack;
        if (!data.raw_image || s.flip != flip || Size{s.width, s.height} != active || p.colors != 3 || p.is_foveon ||
            data.ioparams.fuji_width || s.pixel_aspect != 1 || s.flip < 0 || s.flip > 7 ||
            s.width + s.left_margin > s.raw_width || s.height + s.top_margin > s.raw_height ||
            is_phaseone_compressed() || is_canon_600() ||
            (imgdata.params.use_camera_wb && data.color.cam_mul[0] <= 0.00001f))
            return false;
        if (p.filters == LIBRAW_XTRANS)
            return !data.ioparams.zero_is_bad && (!black[4] || !black[5] || (6 % black[4] == 0 && 6 % black[5] == 0));
        if (p.filters != 0xb4b4b4b4 && p.filters != 0xe1e1e1e1 && p.filters != 0x1e1e1e1e && p.filters != 0x4b4b4b4b)
            return false;
        return black[4] <= 2 && black[5] <= 2;
    }

    std::optional<Region> crop(const Region& view, unsigned orientation, const DecodeOptions& options)
    {
        const auto& s = imgdata.sizes;
        const Size full{s.width, s.height};
        const Region needed = storedRegion(view, full, orientation);
        const bool xtrans = imgdata.idata.filters == LIBRAW_XTRANS;
        const unsigned period = xtrans ? 6 : 2;
        const unsigned minimum = xtrans ? LIBRAW_AHD_TILE : 32;
        if (full.width < minimum || full.height < minimum)
            return {};
        const auto start = [&](unsigned pos, unsigned extent) {
            unsigned offset = std::min(pos > padding ? pos - padding : 0, extent - minimum);
            if (xtrans && imgdata.params.user_qual < 0)
                offset -= offset % (LIBRAW_AHD_TILE - xtransOverlap);
            return offset - offset % period;
        };
        const unsigned x = start(needed.left, full.width);
        const unsigned y = start(needed.top, full.height);
        const unsigned right = std::min(full.width, std::max(x + minimum, needed.left + needed.size.width + padding));
        const unsigned bottom = std::min(full.height, std::max(y + minimum, needed.top + needed.size.height + padding));
        const Region window{x, y, {right - x, bottom - y}};
        if (window.size == full)
            return {};
        if (libraw_internal_data.internal_output_params.zero_is_bad && needsRepair(window, options))
            return {};
        auto& params = imgdata.params;
        params.cropbox[0] = x;
        params.cropbox[1] = y;
        params.cropbox[2] = window.size.width;
        params.cropbox[3] = window.size.height;
        params.user_sat = options.raw->saturation;
        fullPeak_ = options.raw->peak;
        const unsigned inverse = orientation == 6 ? 8 : orientation == 8 ? 6 : orientation;
        return storedRegion(window, orientedSize(full, orientation), inverse);
    }

    int whitePoint()
    {
        const auto& param = imgdata.params;
        const auto& s = imgdata.sizes;
        int limit = int(float(s.width * s.height) * param.auto_bright_thr);
        if (is_fuji_rotated())
            limit /= 2;
        int white = 32;
        for (int c = 0; c < 3; ++c) {
            const auto& histogram = libraw_internal_data.output_data.histogram[c];
            int total = 0;
            for (int i = LIBRAW_HISTOGRAM_SIZE - 1; i > white; --i) {
                total += histogram[i];
                if (total > limit) {
                    white = i;
                    break;
                }
            }
        }
        return white;
    }

    void copyPixels(BYTE* pixels, unsigned stride, const Region& area, int white, const DecodeOptions& options)
    {
        const auto& param = imgdata.params;
        auto& s = imgdata.sizes;
        const bool linear = options.wantsHdr();
        if (!linear)
            gamma_curve(param.gamm[0], param.gamm[1], 2, white * 8);
        const float scale = 1.0f / float(white * 8);
        s.iwidth = split_ ? static_cast<unsigned short>(retained_.size.width) : s.width;
        s.iheight = split_ ? static_cast<unsigned short>(retained_.size.height) : s.height;
        const int step = flip_index(0, 1) - flip_index(0, 0);
        const auto& curve = imgdata.color.curve;
        const int rows = int(area.size.height);
        parallelRaw(laneCount(rows), rows, [&](int y, int) {
            qview::checkCancel(options);
            auto* output = pixels + std::size_t(y) * stride;
            int index = split_ ? flip_index(y, 0) : flip_index(int(area.top) + y, int(area.left));
            for (std::size_t x = 0; x < area.size.width; ++x, index += step) {
                const auto* pixel = split_ ? detail_[std::size_t(index)].data() : imgdata.image[index];
                if (linear) {
                    const std::array<std::uint16_t, 4> rgba{halfFloat(float(pixel[0]) * scale),
                                                            halfFloat(float(pixel[1]) * scale),
                                                            halfFloat(float(pixel[2]) * scale), halfFloat(1)};
                    std::memcpy(output + x * sizeof(rgba), rgba.data(), sizeof(rgba));
                    continue;
                }
                output[x * 3] = std::uint8_t(curve[pixel[2]] >> 8);
                output[x * 3 + 1] = std::uint8_t(curve[pixel[1]] >> 8);
                output[x * 3 + 2] = std::uint8_t(curve[pixel[0]] >> 8);
            }
        });
    }
};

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

Image decodeRaw(const std::wstring& path, const std::wstring& format, const DecodeOptions& options,
                const std::optional<FileRevision>& revision)
{
    Image image;
    const auto factory = imagingFactory();
    ComPtr<IWICBitmap> source;
    bool detail{};
    {
        bool normalOrientationTagged{};
        Sensor raw;
        raw.set_progress_handler(onRawProgress, const_cast<DecodeOptions*>(&options));
        raw.set_exifparser_handler(readNormalOrientation, &normalOrientationTagged);
        raw.imgdata.rawparams.max_raw_memory_mb = 384;
        checkRaw(raw.open_file(path.c_str()));

        const auto& sizes = raw.imgdata.sizes;
        auto& param = raw.imgdata.params;
        const auto& other = raw.imgdata.other;
        constexpr unsigned orientations[] = {1, 2, 4, 3, 5, 8, 6, 7};
        const int flip = sizes.flip;
        const unsigned orientation = flip >= 0 && flip < 8 ? orientations[flip] : 0;
        const Size active{sizes.width, sizes.height};
        checkDimensions({sizes.raw_width, sizes.raw_height}, 64'000'000);
        checkDimensions(active, 64'000'000);
        image.metadata.stored = {sizes.raw_width, sizes.raw_height};
        image.metadata.oriented = orientedSize(active, orientation);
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
        param.highlight = options.wantsHdr() ? 1 : 0;
        param.output_bps = 8;
        param.gamm[0] = 1.0 / 2.4;
        param.gamm[1] = 12.92;
        const auto* wb = raw.imgdata.color.cam_mul;
        param.use_camera_wb = wb[0] > 0 && wb[1] > 0 && wb[2] > 0;

        if (revision && options.raw && options.raw->revision == *revision && options.raw->hdr == options.wantsHdr())
            image.raw = options.raw;
        const bool fine = param.user_qual < 0;
        int white = image.raw ? (fine ? image.raw->fineWhite : image.raw->fastWhite) : 0;
        std::optional<Region> window;
        const bool calibrated = options.region && white && !param.half_size;
        const bool earlyCrop = calibrated && raw.canUnpackCrop();
        if (earlyCrop)
            window = raw.crop(view, orientation, options);
        checkCancel(options);
        checkRaw(raw.unpack());
        checkCancel(options);
        const bool eligible = revision && !param.half_size && raw.canCrop(active, flip);
        if (window && !eligible)
            throw Failure(Error::corrupt);
        if (!earlyCrop && calibrated && eligible)
            window = raw.crop(view, orientation, options);
        raw.develop(active, view, orientation, eligible && options.region && !white && fine, options);
        checkCancel(options);
        int width{}, height{}, colors{}, bits{};
        raw.get_mem_image_format(&width, &height, &colors, &bits);
        if (width <= 0 || height <= 0 || (colors != 1 && colors != 3) || bits != 8)
            throw Failure(Error::unsupported);
        const Size processed{unsigned(width), unsigned(height)};
        if (window) {
            if (window->size != processed || colors != 3 || view.left < window->left || view.top < window->top ||
                view.left + view.size.width > window->left + processed.width ||
                view.top + view.size.height > window->top + processed.height)
                throw Failure(Error::corrupt);
        } else if (!param.half_size)
            image.metadata.oriented = processed;
        detail = options.region && !param.half_size && colors == 3;
        if (!window && colors == 3) {
            white = raw.whitePoint();
            const auto& color = raw.imgdata.color;
            if (eligible && color.data_maximum > 0 && color.data_maximum <= 65535 && color.maximum > 0 &&
                color.maximum <= 65535) {
                RawCalibration values = image.raw ? *image.raw : RawCalibration{*revision, options.wantsHdr()};
                values.peak = static_cast<unsigned short>(color.data_maximum);
                values.saturation = int(color.maximum);
                (fine ? values.fineWhite : values.fastWhite) = white;
                image.raw = std::make_shared<RawCalibration>(values);
            }
        }
        if (detail)
            image.area = viewOf(image.metadata.oriented, options);
        const Size bitmap = detail ? image.area.size : processed;
        const bool linear = colors == 3 && options.wantsHdr();
        bufferBytes(bitmap, linear ? 8u : unsigned(colors));
        const auto formatId = linear        ? GUID_WICPixelFormat64bppRGBAHalf
                              : colors == 3 ? GUID_WICPixelFormat24bppBGR
                                            : GUID_WICPixelFormat8bppGray;
        check(factory->CreateBitmap(bitmap.width, bitmap.height, formatId, WICBitmapCacheOnLoad, source.put()));
        ComPtr<IWICBitmapLock> lock;
        UINT stride{}, bytes{};
        BYTE* pixels{};
        check(source->Lock(nullptr, WICBitmapLockWrite, lock.put()));
        check(lock->GetStride(&stride));
        check(lock->GetDataPointer(&bytes, &pixels));
        if (colors == 3) {
            Region area = detail ? image.area : Region{0, 0, processed};
            if (window) {
                area.left -= window->left;
                area.top -= window->top;
            }
            raw.copyPixels(pixels, stride, area, white, options);
        } else
            checkRaw(raw.copy_mem_image(pixels, int(stride), 1));
    }
    if (detail)
        scaleBitmap(factory.get(), source.get(), previewSize(image.area.size, 1, options), nullptr, image, options);
    else
        scaleView(factory.get(), source.get(), nullptr, image, options);
    if (image.hdr)
        toneMap(image, Light::relative, options);
    return image;
}

}
