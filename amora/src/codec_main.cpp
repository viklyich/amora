#include "image.h"

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <fcntl.h>
#include <io.h>
#include <string_view>

using namespace qview;

namespace {

void usage()
{
    std::fwprintf(stderr, L"amora-codec inspect INPUT\n"
                          L"amora-codec convert INPUT OUTPUT.png [--hdr]\n"
                          L"amora-codec convert INPUT OUTPUT.jpg [QUALITY 1-100]\n"
                          L"amora-codec convert INPUT OUTPUT.webp [LOSSY QUALITY 1-100]\n"
                          L"Use --hdr for 16-bit BT.2020 PQ PNG from HDR or color camera RAW.\n"
                          L"Add --max PIXELS to limit the width and height of the output.\n");
}

long number(const wchar_t* text, long maximum)
{
    wchar_t* end{};
    const long value = std::wcstol(text, &end, 10);
    return *end || value < 1 || value > maximum ? 0 : value;
}

const wchar_t* available(const std::wstring& value)
{
    return value.empty() ? L"Unavailable" : value.c_str();
}

}

// NOLINTNEXTLINE(misc-use-internal-linkage)
int wmain(int argc, wchar_t* argv[])
{
    _setmode(_fileno(stdout), _isatty(_fileno(stdout)) ? _O_U16TEXT : _O_U8TEXT);
    _setmode(_fileno(stderr), _isatty(_fileno(stderr)) ? _O_U16TEXT : _O_U8TEXT);
    if (argc < 3) {
        usage();
        return 2;
    }
    DecodeOptions options;
    if (argc > 5 && std::wstring_view(argv[argc - 2]) == L"--max") {
        options.previewBounds.width = options.previewBounds.height = unsigned(number(argv[argc - 1], 100'000));
        argc -= 2;
        if (!options.previewBounds.width) {
            usage();
            return 2;
        }
    }
    try {
        const std::wstring_view command(argv[1]);
        if (command == L"inspect" && argc == 3) {
            options.metadataOnly = true;
            const auto image = decode(absolutePath(argv[2]), options);
            const auto& meta = image.metadata;
            std::wprintf(L"Format\t%ls\nFile bytes\t%llu\nStored pixels\t%u x %u\n"
                         L"Decoded pixels\t%u x %u\nCamera make\t%ls\nCamera model\t%ls\n"
                         L"Capture date\t%ls\nExposure\t%ls\nISO\t%ls\nOrientation\t%ls\n"
                         L"Color space\t%ls\nDynamic range\t%ls\n",
                         meta.format.c_str(), static_cast<unsigned long long>(meta.fileBytes), meta.stored.width,
                         meta.stored.height, image.size.width, image.size.height, available(meta.make),
                         available(meta.model), available(meta.captured), available(meta.exposure), available(meta.iso),
                         available(meta.orientation), available(meta.colorSpace), available(meta.dynamicRange));
            if (meta.bitDepth)
                std::wprintf(L"Bit depth\t%u\n", meta.bitDepth);
            return 0;
        }
        if (command == L"convert" && (argc == 4 || argc == 5)) {
            const auto output = absolutePath(argv[3]);
            const auto suffix = extension(output);
            long quality = 0;
            if (argc == 5 && suffix == L".png" && std::wstring_view(argv[4]) == L"--hdr")
                options.preserveHdr = true;
            else if (argc == 5) {
                quality = number(argv[4], 100);
                if (!quality || (suffix != L".jpg" && suffix != L".jpeg" && suffix != L".webp")) {
                    usage();
                    return 2;
                }
            }
            const auto image = decode(absolutePath(argv[2]), options);
            if (options.preserveHdr && !image.hdr)
                throw Failure(Error::needsHdr);
            encode(image, output, float(quality) / 100.0f);
            return 0;
        }
        usage();
        return 2;
    } catch (const Failure& failure) {
        std::fwprintf(stderr, L"%ls\n", describeError(failure.code).c_str());
    } catch (const std::bad_alloc&) {
        std::fwprintf(stderr, L"%ls\n", describeError(Error::tooLarge).c_str());
    }
    return 1;
}
