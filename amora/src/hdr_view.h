#pragma once

#include "windows_codec.h"

namespace qview {

constexpr float scRgbWhite = 80;

struct DisplayRange {
    bool hdr{};
    float white{scRgbWhite};
    bool operator==(const DisplayRange&) const = default;
};

struct HdrLayer {
    const Image* image{};
    RECT bounds{};
    RECT clip{};
};

class HdrView {
public:
    HdrView() = default;
    HdrView(const HdrView&) = delete;
    HdrView& operator=(const HdrView&) = delete;
    virtual ~HdrView() = default;
    virtual void draw(std::span<const HdrLayer, 4> layers, bool fast, float white) = 0;
};

DisplayRange displayRange(HMONITOR monitor);
float peakLuminance(HMONITOR monitor);
std::unique_ptr<HdrView> createHdrView(HWND parent);

}
