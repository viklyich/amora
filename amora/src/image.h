#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <string>
#include <vector>

namespace qview {

struct Size {
    unsigned width{};
    unsigned height{};
    bool operator==(const Size&) const = default;
};

struct Metadata {
    std::wstring format;
    std::wstring modified;
    std::wstring make;
    std::wstring model;
    std::wstring captured;
    std::wstring exposure;
    std::wstring iso;
    std::wstring orientation;
    std::uint64_t fileBytes{};
    Size stored;
    Size oriented;
};

struct Image {
    Metadata metadata;
    Size size;
    std::vector<std::uint8_t> pixels;
};

enum class Error {
    missing, unreadable, unsupported, corrupt, tooLarge, cancelled,
    outputExists, outputFormat, writeFailed, system
};

struct Failure : std::exception {
    Error code;
    explicit Failure(Error value) : code(value) {}
};

struct DecodeOptions {
    Size previewBounds;
    const std::atomic_bool* cancelled{};
};

Image decode(const std::wstring& path, DecodeOptions options = {});
void encode(const Image& image, const std::wstring& output, float quality);
Size fit(Size source, Size bounds);
std::wstring absolutePath(const wchar_t* path);
std::wstring ioPath(const std::wstring& absolute);
std::wstring extension(const std::wstring& path);
std::wstring describeError(Error code);
void composite(std::vector<std::uint8_t>& pixels, std::uint8_t matte);

}
