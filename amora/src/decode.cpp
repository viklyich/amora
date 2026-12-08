#include "windows_codec.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>
#include <iomanip>
#include <sstream>

namespace qview {

void check(HRESULT result, Error code)
{
    if (result == E_OUTOFMEMORY)
        throw Failure(Error::tooLarge);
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
    if (size.width > 100'000 || size.height > 100'000 ||
        std::uint64_t(size.width) * size.height > pixelLimit)
        throw Failure(Error::tooLarge);
}

std::size_t bufferBytes(Size size, unsigned bytesPerPixel)
{
    checkDimensions(size, maxBufferBytes / bytesPerPixel);
    return std::size_t(size.width) * size.height * bytesPerPixel;
}

Size fit(Size source, Size bounds)
{
    if (!bounds.width || !bounds.height ||
        (source.width <= bounds.width && source.height <= bounds.height))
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

std::wstring extension(const std::wstring& path)
{
    const auto dot = path.find_last_of(L'.');
    const auto slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash))
        return {};
    std::wstring suffix = path.substr(dot);
    std::transform(suffix.begin(), suffix.end(), suffix.begin(), [](wchar_t c) { return std::towlower(c); });
    return suffix;
}

std::wstring describeError(Error code)
{
    switch (code) {
    case Error::missing: return L"The file could not be found.";
    case Error::unreadable: return L"The file could not be read.";
    case Error::unsupported: return L"This image format is unsupported.";
    case Error::corrupt: return L"The image is incomplete or damaged.";
    case Error::tooLarge: return L"The image exceeds the size or memory limit.";
    case Error::cancelled: return L"The image operation was cancelled.";
    case Error::outputExists: return L"The output already exists.";
    case Error::outputFormat: return L"Choose a .png, .jpg, .jpeg, or .webp output file.";
    case Error::writeFailed: return L"The output could not be written.";
    case Error::system: return L"Windows could not complete the image operation.";
    }
    return {};
}

std::wstring orientationLabel(unsigned orientation)
{
    constexpr const wchar_t* labels[] = {L"", L"Normal", L"Mirrored horizontally", L"Rotated 180°",
        L"Mirrored vertically", L"Transposed", L"Rotated 90° clockwise",
        L"Transverse", L"Rotated 90° counterclockwise"};
    return orientation < std::size(labels) ? labels[orientation] : labels[0];
}

Size orientedSize(Size size, unsigned orientation)
{
    return orientation >= 5 && orientation <= 8 ? Size{size.height, size.width} : size;
}

Size previewSize(Size size, unsigned orientation, const DecodeOptions& options)
{
    return fit(size, orientedSize(options.previewBounds, orientation));
}

void applyOrientation(Image& image, unsigned orientation, const DecodeOptions& options)
{
    if (orientation < 2 || orientation > 8)
        return;
    const auto [width, height] = image.size;
    const Size rotated = orientedSize(image.size, orientation);
    if (orientation < 5) {
        if (orientation == 2) {
            for (unsigned y = 0; y < height; ++y) {
                checkCancel(options);
                auto* row = image.pixels.data() + std::size_t(y) * width * 4;
                for (unsigned x = 0; x < width / 2; ++x)
                    std::swap_ranges(row + x * 4, row + x * 4 + 4, row + (width - 1 - x) * 4);
            }
        } else if (orientation == 3) {
            auto* first = image.pixels.data();
            for (auto* last = first + image.pixels.size() - 4; first < last; first += 4, last -= 4)
                std::swap_ranges(first, first + 4, last);
        } else {
            const auto stride = std::size_t(width) * 4;
            auto* first = image.pixels.data();
            for (auto* last = first + (height - 1) * stride; first < last; first += stride, last -= stride)
                std::swap_ranges(first, first + stride, last);
        }
        return;
    }

    std::vector<std::uint8_t> output(bufferBytes(rotated));
    constexpr unsigned tile = 32;
    for (unsigned top = 0; top < height; top += tile) {
        checkCancel(options);
        for (unsigned left = 0; left < width; left += tile) {
            for (unsigned y = top; y < std::min(top + tile, height); ++y) {
                for (unsigned x = left; x < std::min(left + tile, width); ++x) {
                    const unsigned dx = orientation == 6 || orientation == 7 ? height - 1 - y : y;
                    const unsigned dy = orientation == 7 || orientation == 8 ? width - 1 - x : x;
                    std::memcpy(output.data() + (std::size_t(dy) * rotated.width + dx) * 4,
                                image.pixels.data() + (std::size_t(y) * width + x) * 4, 4);
                }
            }
        }
    }
    image.size = rotated;
    image.pixels = std::move(output);
}

std::wstring exposureLabel(double seconds)
{
    if (!(seconds > 0 && seconds < 86400))
        return {};
    std::wostringstream out;
    if (seconds < 1)
        out << L"1/" << std::fixed << std::setprecision(0) << 1.0 / seconds;
    else
        out << std::setprecision(5) << seconds;
    return out.str() + L" s";
}

void composite(std::vector<std::uint8_t>& pixels, std::uint8_t matte)
{
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        const unsigned alpha = pixels[i + 3];
        if (alpha != 255) {
            for (unsigned c = 0; c < 3; ++c)
                pixels[i + c] = std::uint8_t((pixels[i + c] * alpha + matte * (255 - alpha) + 127) / 255);
            pixels[i + 3] = 255;
        }
    }
}

static std::wstring modifiedLabel(HANDLE file)
{
    FILETIME modified{};
    SYSTEMTIME utc{}, local{};
    if (!GetFileTime(file, nullptr, nullptr, &modified) ||
        (!modified.dwLowDateTime && !modified.dwHighDateTime) ||
        !FileTimeToSystemTime(&modified, &utc) || !SystemTimeToTzSpecificLocalTimeEx(nullptr, &utc, &local))
        return {};

    wchar_t date[80]{}, time[80]{};
    if (!GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &local, nullptr, date, std::size(date), nullptr) ||
        !GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local, nullptr, time, std::size(time)))
        return {};
    return std::wstring(date) + L" " + time;
}

Image decode(const std::wstring& path, DecodeOptions options)
{
    checkCancel(options);
    const auto native = ioPath(path);
    const Handle file(CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file.valid()) {
        const DWORD error = GetLastError();
        throw Failure(error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
                      ? Error::missing : Error::unreadable);
    }
    LARGE_INTEGER bytes{};
    if (GetFileType(file.get()) != FILE_TYPE_DISK || !GetFileSizeEx(file.get(), &bytes))
        throw Failure(Error::unreadable);
    if (bytes.QuadPart < 0 || std::uint64_t(bytes.QuadPart) > maxFileBytes)
        throw Failure(Error::tooLarge);
    Apartment com(COINIT_MULTITHREADED);
    if (!com.available())
        throw Failure(Error::system);

    std::array<char, 12> header{};
    DWORD read{};
    if (!ReadFile(file.get(), header.data(), DWORD(header.size()), &read, nullptr))
        throw Failure(Error::unreadable);
    if (read < 4)
        throw Failure(Error::corrupt);
    const auto suffix = extension(path);
    Image image;
    if (read == 12 && std::memcmp(header.data(), "RIFF", 4) == 0 &&
        std::memcmp(header.data() + 8, "WEBP", 4) == 0) {
        image = decodeWebp(file.get(), std::uint64_t(bytes.QuadPart), options);
    } else if (std::memcmp(header.data(), "IIU\0", 4) == 0) {
        image = decodeRaw(native, L"RW2", options);
    } else {
        constexpr std::pair<const wchar_t*, const wchar_t*> rawFormats[]{
            {L".rw2", L"RW2"}, {L".dng", L"DNG"}, {L".cr2", L"CR2"}, {L".cr3", L"CR3"},
            {L".nef", L"NEF"}, {L".arw", L"ARW"}, {L".orf", L"ORF"}, {L".raf", L"RAF"}
        };
        const auto format = std::find_if(std::begin(rawFormats), std::end(rawFormats),
            [&suffix](const auto& item) { return suffix == item.first; });
        image = format == std::end(rawFormats) ? decodeRaster(native, {header.data(), read}, options)
                                               : decodeRaw(native, format->second, options);
    }
    checkCancel(options);
    image.metadata.fileBytes = std::uint64_t(bytes.QuadPart);
    image.metadata.modified = modifiedLabel(file.get());
    return image;
}

}
