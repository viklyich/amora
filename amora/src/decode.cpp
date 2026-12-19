#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>
#include <iomanip>
#include <mferror.h>
#include <sstream>

namespace qview {

void check(HRESULT result, Error code)
{
    if (result == E_OUTOFMEMORY)
        throw Failure(Error::tooLarge);
    if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        throw Failure(Error::cancelled);
    if (result == MF_E_INVALID_FORMAT)
        throw Failure(Error::unsupported);
    if (FAILED(result))
        throw Failure(code);
}

void checkCancel(const DecodeOptions& options)
{
    if (options.cancelled && options.cancelled->load(std::memory_order_relaxed))
        throw Failure(Error::cancelled);
}

void checkDimensions(Size size, std::uint64_t pixelLimit)
{
    if (!size.width || !size.height)
        throw Failure(Error::corrupt);
    if (size.width > 100'000 || size.height > 100'000 || std::uint64_t(size.width) * size.height > pixelLimit)
        throw Failure(Error::tooLarge);
}

std::size_t bufferBytes(Size size, unsigned bytesPerPixel)
{
    checkDimensions(size, maxBufferBytes / bytesPerPixel);
    return std::size_t(size.width) * size.height * bytesPerPixel;
}

Size fit(Size source, Size bounds)
{
    if (!bounds.width || !bounds.height || (source.width <= bounds.width && source.height <= bounds.height))
        return source;
    if (std::uint64_t(source.width) * bounds.height > std::uint64_t(source.height) * bounds.width)
        return {bounds.width, std::max(1u, unsigned(std::uint64_t(source.height) * bounds.width / source.width))};
    return {std::max(1u, unsigned(std::uint64_t(source.width) * bounds.height / source.height)), bounds.height};
}

std::wstring absolutePath(const wchar_t* path)
{
    if (!*path || std::wcsncmp(path, L"\\\\.\\", 4) == 0)
        throw Failure(Error::unreadable);
    const DWORD required = GetFullPathNameW(path, 0, nullptr, nullptr);
    if (!required || required > 32767)
        throw Failure(Error::unreadable);
    std::wstring full(required, L'\0');
    const DWORD length = GetFullPathNameW(path, required, full.data(), nullptr);
    if (!length || length >= required)
        throw Failure(Error::unreadable);
    full.resize(length);
    return full;
}

std::wstring ioPath(const std::wstring& absolute)
{
    if (absolute.starts_with(L"\\\\?\\"))
        return absolute;
    if (absolute.starts_with(L"\\\\"))
        return L"\\\\?\\UNC\\" + absolute.substr(2);
    return L"\\\\?\\" + absolute;
}

namespace {

std::wstring lowercase(std::wstring text)
{
    std::ranges::transform(text, text.begin(), [](wchar_t c) { return std::towlower(c); });
    return text;
}

}

std::wstring extension(const std::wstring& path)
{
    const auto dot = path.find_last_of(L'.');
    const auto slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash))
        return {};
    return lowercase(path.substr(dot));
}

std::wstring describeError(Error code)
{
    switch (code) {
    case Error::missing:
        return L"The file could not be found.";
    case Error::unreadable:
        return L"The file could not be read.";
    case Error::unsupported:
        return L"This image format is unsupported.";
    case Error::corrupt:
        return L"The image is incomplete or damaged.";
    case Error::tooLarge:
        return L"The image exceeds the size or memory limit.";
    case Error::cancelled:
        return L"The image operation was cancelled.";
    case Error::outputExists:
        return L"The output already exists.";
    case Error::outputFormat:
        return L"Choose a .png, .jpg, .jpeg, or .webp output file.";
    case Error::needsHdr:
        return L"No supported HDR pixels were decoded. Remove --hdr to export SDR.";
    case Error::writeFailed:
        return L"The output could not be written.";
    case Error::system:
        return L"Windows could not complete the image operation.";
    case Error::needsHeif:
        return L"Opening HEIC and AVIF images needs Microsoft's free HEIF Image Extension.";
    case Error::needsHevc:
        return L"Opening HEIC photos needs Microsoft's HEVC Video Extensions.";
    case Error::needsAv1:
        return L"Opening AVIF images needs Microsoft's free AV1 Video Extension.";
    case Error::needsJpegXl:
        return L"Opening JPEG XL images needs Microsoft's free JPEG XL Image Extension and Windows 11 24H2 or later.";
    }
    return {};
}

std::wstring orientationLabel(unsigned orientation)
{
    constexpr const wchar_t* labels[] = {L"",
                                         L"Normal",
                                         L"Mirrored horizontally",
                                         L"Rotated 180°",
                                         L"Mirrored vertically",
                                         L"Transposed",
                                         L"Rotated 90° clockwise",
                                         L"Transverse",
                                         L"Rotated 90° counterclockwise"};
    return orientation < std::size(labels) ? labels[orientation] : labels[0];
}

Size orientedSize(Size size, unsigned orientation)
{
    return orientation >= 5 && orientation <= 8 ? Size{size.height, size.width} : size;
}

Size previewSize(Size size, unsigned orientation, const DecodeOptions& options)
{
    const Size bounds = orientedSize(options.previewBounds, orientation);
    if (!options.region)
        return fit(size, bounds);
    return {std::clamp(bounds.width, 1u, size.width), std::clamp(bounds.height, 1u, size.height)};
}

Region viewOf(Size oriented, const DecodeOptions& options)
{
    if (!options.region)
        return {0, 0, oriented};
    const auto& [left, top, size] = *options.region;
    if (left >= oriented.width || top >= oriented.height || !size.width || !size.height)
        throw Failure(Error::system);
    return {left, top, {std::min(size.width, oriented.width - left), std::min(size.height, oriented.height - top)}};
}

Region storedRegion(const Region& view, Size stored, unsigned orientation)
{
    Region region = view;
    if (orientation >= 5 && orientation <= 8)
        region = {view.top, view.left, {view.size.height, view.size.width}};
    if (orientation == 2 || orientation == 3 || orientation == 7 || orientation == 8)
        region.left = stored.width - region.left - region.size.width;
    if (orientation == 3 || orientation == 4 || orientation == 6 || orientation == 7)
        region.top = stored.height - region.top - region.size.height;
    return region;
}

void applyOrientation(Image& image, unsigned orientation, const DecodeOptions& options)
{
    if (orientation < 2 || orientation > 8)
        return;
    const auto [width, height] = image.size;
    const Size rotated = orientedSize(image.size, orientation);
    const unsigned bytes = image.hdr ? 8 : 4;
    if (orientation < 5) {
        if (orientation == 2) {
            for (unsigned y = 0; y < height; ++y) {
                checkCancel(options);
                auto* row = image.pixels.data() + std::size_t(y) * width * bytes;
                auto* left = row;
                auto* right = row + std::size_t(width - 1) * bytes;
                for (; left < right; left += bytes, right -= bytes)
                    std::swap_ranges(left, left + bytes, right);
            }
        } else if (orientation == 3) {
            auto* first = image.pixels.data();
            for (auto* last = first + image.pixels.size() - bytes; first < last; first += bytes, last -= bytes)
                std::swap_ranges(first, first + bytes, last);
        } else {
            const auto stride = std::size_t(width) * bytes;
            auto* first = image.pixels.data();
            for (auto* last = first + (height - 1) * stride; first < last; first += stride, last -= stride)
                std::swap_ranges(first, first + stride, last);
        }
        return;
    }

    std::vector<std::uint8_t> output(bufferBytes(rotated, bytes));
    constexpr unsigned tile = 32;
    for (unsigned top = 0; top < height; top += tile) {
        checkCancel(options);
        for (unsigned left = 0; left < width; left += tile) {
            for (unsigned y = top; y < std::min(top + tile, height); ++y) {
                for (unsigned x = left; x < std::min(left + tile, width); ++x) {
                    const unsigned dx = orientation == 6 || orientation == 7 ? height - 1 - y : y;
                    const unsigned dy = orientation == 7 || orientation == 8 ? width - 1 - x : x;
                    std::memcpy(output.data() + (std::size_t(dy) * rotated.width + dx) * bytes,
                                image.pixels.data() + (std::size_t(y) * width + x) * bytes, bytes);
                }
            }
        }
    }
    image.size = rotated;
    image.pixels = std::move(output);
}

void composite(Image& image, std::uint8_t matte)
{
    if (image.opaque)
        return;
    auto& pixels = image.pixels;
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        const unsigned alpha = pixels[i + 3];
        if (alpha != 255) {
            for (unsigned c = 0; c < 3; ++c)
                pixels[i + c] = std::uint8_t((pixels[i + c] * alpha + matte * (255 - alpha) + 127) / 255);
            pixels[i + 3] = 255;
        }
    }
    image.opaque = true;
}

namespace {

std::wstring exposureLabel(double seconds)
{
    if (!(seconds > 0) || seconds >= 86400)
        return {};
    std::wostringstream out;
    if (seconds < 1)
        out << L"1/" << std::fixed << std::setprecision(0) << 1.0 / seconds;
    else
        out << std::setprecision(5) << seconds;
    return out.str() + L" s";
}

std::wstring modifiedLabel(HANDLE file)
{
    FILETIME modified{};
    SYSTEMTIME utc{}, local{};
    if (!GetFileTime(file, nullptr, nullptr, &modified) || (!modified.dwLowDateTime && !modified.dwHighDateTime) ||
        !FileTimeToSystemTime(&modified, &utc) || !SystemTimeToTzSpecificLocalTimeEx(nullptr, &utc, &local))
        return {};

    wchar_t date[80]{}, time[80]{};
    if (!GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &local, nullptr, date, std::size(date), nullptr) ||
        !GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local, nullptr, time, std::size(time)))
        return {};
    return std::wstring(date) + L" " + time;
}

std::optional<FileRevision> revisionOf(HANDLE file, std::uint64_t bytes)
{
    FILE_BASIC_INFO times{};
    if (!GetFileInformationByHandleEx(file, FileBasicInfo, &times, sizeof(times)))
        return {};
    FileRevision revision{
        .bytes = bytes, .written = times.LastWriteTime.QuadPart, .changed = times.ChangeTime.QuadPart};
    FILE_ID_INFO identity{};
    if (GetFileInformationByHandleEx(file, FileIdInfo, &identity, sizeof(identity))) {
        revision.volume = identity.VolumeSerialNumber;
        std::memcpy(&revision.idLow, identity.FileId.Identifier, sizeof(revision.idLow));
        std::memcpy(&revision.idHigh, identity.FileId.Identifier + sizeof(revision.idLow), sizeof(revision.idHigh));
        return revision;
    }
    BY_HANDLE_FILE_INFORMATION basic{};
    if (!GetFileInformationByHandle(file, &basic) || (!basic.nFileIndexHigh && !basic.nFileIndexLow))
        return {};
    revision.volume = basic.dwVolumeSerialNumber;
    revision.idLow = (std::uint64_t(basic.nFileIndexHigh) << 32) | basic.nFileIndexLow;
    return revision;
}

Handle openForReading(const std::wstring& native)
{
    return Handle(CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr));
}

class InputFile {
    Handle file_;
    std::uint64_t bytes_{};
    std::array<char, 64> header_{};
    DWORD read_{};

public:
    explicit InputFile(const std::wstring& native) : file_(openForReading(native))
    {
        if (!file_.valid()) {
            const DWORD error = GetLastError();
            throw Failure(error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? Error::missing
                                                                                         : Error::unreadable);
        }
        LARGE_INTEGER bytes{};
        if (GetFileType(file_.get()) != FILE_TYPE_DISK || !GetFileSizeEx(file_.get(), &bytes))
            throw Failure(Error::unreadable);
        if (std::cmp_less(bytes.QuadPart, 0) || std::cmp_greater(bytes.QuadPart, maxFileBytes))
            throw Failure(Error::tooLarge);
        bytes_ = std::uint64_t(bytes.QuadPart);
        if (!ReadFile(file_.get(), header_.data(), DWORD(header_.size()), &read_, nullptr))
            throw Failure(Error::unreadable);
        if (read_ < 4)
            throw Failure(Error::corrupt);
    }

    HANDLE handle() const { return file_.get(); }
    std::uint64_t bytes() const { return bytes_; }
    std::string_view signature() const { return {header_.data(), read_}; }

    std::vector<std::uint8_t> contents() const
    {
        std::vector<std::uint8_t> data(std::size_t{bytes_});
        readAt(file_.get(), 0, data);
        return data;
    }
};

std::wstring rawFormat(std::string_view signature, const std::wstring& suffix)
{
    constexpr std::array suffixes{L".3fr", L".arw", L".cr2", L".cr3", L".crw", L".dcr", L".dng", L".erf",
                                  L".fff", L".iiq", L".kdc", L".mos", L".mrw", L".nef", L".nrw", L".orf",
                                  L".pef", L".raf", L".rw2", L".rwl", L".sr2", L".srf", L".srw"};
    if (std::ranges::find(suffixes, suffix) == suffixes.end())
        return signature.starts_with(std::string_view("IIU\0", 4)) ? L"RW2" : L"";
    std::wstring name = suffix.substr(1);
    std::ranges::transform(name, name.begin(), [](wchar_t c) { return std::towupper(c); });
    return name;
}

bool isWebp(std::string_view signature)
{
    return signature.starts_with("RIFF") && signature.size() >= 12 && signature.substr(8, 4) == "WEBP";
}

Error unrecognizedFormat(const std::wstring& suffix)
{
    constexpr std::array suffixes{L".png",  L".jpg",  L".jpeg", L".jpe",  L".jfif", L".jfi",  L".bmp",
                                  L".dib",  L".gif",  L".tif",  L".tiff", L".ico",  L".webp", L".apng",
                                  L".heic", L".heif", L".hif",  L".avif", L".jxl",  L".jxr",  L".wdp",
                                  L".hdp",  L".dds",  L".psd",  L".psb",  L".qoi",  L".pbm",  L".pgm",
                                  L".ppm",  L".pnm",  L".pam",  L".pfm",  L".phm",  L".hdr",  L".exr"};
    return std::ranges::find(suffixes, suffix) == suffixes.end() ? Error::unsupported : Error::corrupt;
}

}

void setExposure(Metadata& metadata, double seconds)
{
    metadata.exposureSeconds = seconds;
    metadata.exposure = exposureLabel(seconds);
}

Image decode(const std::wstring& path, const DecodeOptions& options)
{
    checkCancel(options);
    const auto native = ioPath(path);
    const InputFile input(native);
    const Apartment com(COINIT_MULTITHREADED);
    if (!com.available())
        throw Failure(Error::system);
    const auto signature = input.signature();
    const auto suffix = extension(path);
    const auto raw = rawFormat(signature, suffix);
    const auto revision = revisionOf(input.handle(), input.bytes());
    Image image;
    if (isWebp(signature))
        image = decodeWebp(input.contents(), options);
    else if (auto raster = decodeRaster(native, input.handle(), input.bytes(), signature, !raw.empty(), options))
        image = std::move(*raster);
    else if (auto plain = decodePlain(input.handle(), input.bytes(), signature, suffix, options))
        image = std::move(*plain);
    else if (!raw.empty())
        image = decodeRaw(native, raw, options, revision);
    else
        throw Failure(unrecognizedFormat(suffix));
    checkCancel(options);
    image.metadata.fileBytes = input.bytes();
    image.metadata.modified = modifiedLabel(input.handle());
    image.revision = revision;
    return image;
}

void readAt(HANDLE file, std::uint64_t offset, std::span<BYTE> bytes)
{
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    DWORD read{};
    if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN) ||
        !ReadFile(file, bytes.data(), DWORD(bytes.size()), &read, nullptr) || read != bytes.size())
        throw Failure(Error::unreadable);
}

std::unique_ptr<Animation> openAnimation(const std::wstring& path)
{
    const InputFile input(ioPath(path));
    if (isWebp(input.signature()))
        return animateWebp(input.contents());
    return animateGif(input.contents());
}

}
