#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace qview {

struct Size {
    unsigned width{};
    unsigned height{};
    bool operator==(const Size&) const = default;
};

struct Region {
    unsigned left{};
    unsigned top{};
    Size size;
    bool operator==(const Region&) const = default;
};

struct FileRevision {
    std::uint64_t volume{};
    std::uint64_t idLow{};
    std::uint64_t idHigh{};
    std::uint64_t bytes{};
    std::int64_t written{};
    std::int64_t changed{};
    bool operator==(const FileRevision&) const = default;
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
    std::wstring lens;
    std::wstring colorSpace;
    std::wstring dynamicRange;
    double exposureSeconds{};
    double focalLength{};
    double aperture{};
    std::uint64_t fileBytes{};
    unsigned bitDepth{};
    Size stored;
    Size oriented;
    unsigned frames{1};
};

struct Tone {
    float white{};
    float peak{};
};

struct RawCalibration;

struct Image {
    Metadata metadata;
    Size size;
    Region area;
    std::vector<std::uint8_t> pixels;
    bool opaque{};
    bool hdr{};
    Tone tone{};
    std::optional<FileRevision> revision;
    std::shared_ptr<const RawCalibration> raw;
};

enum class Error {
    missing,
    unreadable,
    unsupported,
    corrupt,
    tooLarge,
    cancelled,
    outputExists,
    outputFormat,
    needsHdr,
    writeFailed,
    system,
    needsHeif,
    needsHevc,
    needsAv1,
    needsJpegXl
};

struct Failure : std::exception {
    Error code;
    explicit Failure(Error value) : code(value) {}
};

struct DecodeOptions {
    Size previewBounds;
    const std::atomic_bool* cancelled{};
    std::optional<Region> region;
    Tone tone{};
    std::function<float()> headroom = nullptr;
    float white{1};
    bool metadataOnly{};
    std::shared_ptr<const RawCalibration> raw = nullptr;
    bool preserveHdr{};

    bool wantsHdr() const { return preserveHdr || bool(headroom); }
};

class Animation {
public:
    Animation() = default;
    Animation(const Animation&) = delete;
    Animation& operator=(const Animation&) = delete;
    virtual ~Animation() = default;
    virtual std::chrono::milliseconds next(Image& frame, const DecodeOptions& options) = 0;
};

Image decode(const std::wstring& path, const DecodeOptions& options = {});
std::unique_ptr<Animation> openAnimation(const std::wstring& path);
void encode(const Image& image, const std::wstring& output, float quality);
Size fit(Size source, Size bounds);
std::wstring absolutePath(const wchar_t* path);
std::wstring ioPath(const std::wstring& absolute);
std::wstring extension(const std::wstring& path);
std::wstring describeError(Error code);
void composite(Image& image, std::uint8_t matte);

}
