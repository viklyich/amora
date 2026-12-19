#include "hdr_view.h"
#include "update.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <dwmapi.h>
#include <iomanip>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <shellapi.h>
#include <shlobj.h>
#include <span>
#include <sstream>
#include <system_error>
#include <thread>
#include <type_traits>
#include <windowsx.h>

using namespace qview;

namespace {

constexpr wchar_t appName[] = L"amora";
constexpr int iconId = 101;
constexpr int infoDialog = 200;
constexpr int infoField = 201;
constexpr unsigned matte = 26;
constexpr UINT decoded = WM_APP + 1;
constexpr UINT advanced = WM_APP + 2;
constexpr UINT settled = WM_APP + 3;
constexpr UINT_PTR loadingTimer = 1;
constexpr UINT_PTR settleTimer = 2;
constexpr UINT settleDelay = 60;
constexpr DWORD windowStyle = WS_OVERLAPPEDWINDOW;
enum Command : UINT { openWith = 1, reveal, fileInfo, compareWith, linkViews, endComparison };

struct Viewport {
    double zoom{1};
    double offsetX{}, offsetY{};
    POINT dragFrom{};
    bool dragging{};

    RECT imageRect(RECT client, Size image) const
    {
        const LONG across = client.right - client.left, down = client.bottom - client.top;
        const auto size = fit(image, {unsigned(across), unsigned(down)});
        const auto width = std::max(1L, std::lround(size.width * zoom));
        const auto height = std::max(1L, std::lround(size.height * zoom));
        const double maxX = std::max(0L, width - across) / 2.0;
        const double maxY = std::max(0L, height - down) / 2.0;
        const LONG x = client.left + LONG(std::floor((across - width) / 2.0 + std::clamp(offsetX, -maxX, maxX)));
        const LONG y = client.top + LONG(std::floor((down - height) / 2.0 + std::clamp(offsetY, -maxY, maxY)));
        return {x, y, x + width, y + height};
    }

    void clampPan(RECT client, Size image)
    {
        const auto bounds = imageRect(client, image);
        const double maxX = std::max(0L, (bounds.right - bounds.left) - (client.right - client.left)) / 2.0;
        const double maxY = std::max(0L, (bounds.bottom - bounds.top) - (client.bottom - client.top)) / 2.0;
        offsetX = std::clamp(offsetX, -maxX, maxX);
        offsetY = std::clamp(offsetY, -maxY, maxY);
    }

    void zoomAt(RECT client, Size image, POINT anchor, double steps)
    {
        const double next = std::clamp(zoom * std::pow(1.25, steps), 0.125, 16.0);
        if (next == zoom)
            return;
        clampPan(client, image);
        const double ratio = next / zoom;
        const double x = (client.left + client.right) / 2.0 - anchor.x;
        const double y = (client.top + client.bottom) / 2.0 - anchor.y;
        offsetX = (offsetX + x) * ratio - x;
        offsetY = (offsetY + y) * ratio - y;
        zoom = next;
        clampPan(client, image);
    }
};

struct Request {
    Size bounds;
    std::optional<Region> region;
    HMONITOR monitor{};
    bool right{};
    unsigned displaySequence{};
};

struct Player {
    Handle visible{CreateEventW(nullptr, TRUE, TRUE, nullptr)};
    Handle stopped{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::mutex mutex;
    Image frame;
    bool fresh{};
    std::thread thread;
};

struct Pane {
    std::wstring path;
    std::wstring name;
    Image image;
    Image detail;
    Viewport view;
    Size display;
    DisplayRange range;
    bool refinable{true}, outdated{};
};

struct Viewer {
    Pane left;
    std::unique_ptr<Pane> right;
    HMONITOR monitor{};
    Request request;
    DisplayRange readyRange;
    unsigned displaySequence{};
    std::unique_ptr<HdrView> hdr;
    int show{SW_SHOWNORMAL};
    bool shown{}, sizedByUser{}, sizing{}, settling{}, fastScaling{}, decoding{}, gpuFailed{}, activeRight{},
        linked{true};
    std::optional<Image> ready;
    std::optional<Error> failure;
    std::atomic_bool cancelled{false};
    std::thread worker;
    std::unique_ptr<Player> player;
    std::unique_ptr<UpdateCheck> update;

    bool comparing() const { return right && !right->image.pixels.empty(); }
    bool showsHdr() const { return !gpuFailed && (left.image.hdr || (comparing() && right->image.hdr)); }
    Pane& pane(bool second) { return second ? *right : left; }
    const Pane& pane(bool second) const { return second ? *right : left; }
};

RECT paneRect(RECT client, bool right, bool comparing)
{
    if (comparing && client.right - client.left >= 3) {
        if (right)
            client.left = (client.left + client.right) / 2 + 1;
        else
            client.right = (client.left + client.right) / 2;
    }
    return client;
}

LONG scaled(unsigned value, LONG length, unsigned whole)
{
    return LONG((std::int64_t(value) * length * 2 + whole) / (std::int64_t(whole) * 2));
}

RECT areaRect(const RECT& bounds, Size whole, const Region& area)
{
    const LONG width = bounds.right - bounds.left;
    const LONG height = bounds.bottom - bounds.top;
    return {bounds.left + scaled(area.left, width, whole.width), bounds.top + scaled(area.top, height, whole.height),
            bounds.left + scaled(area.left + area.size.width, width, whole.width),
            bounds.top + scaled(area.top + area.size.height, height, whole.height)};
}

void applyCaptionTheme(HWND window)
{
    HIGHCONTRASTW contrast{};
    contrast.cbSize = sizeof(contrast);
    const bool highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
                              (contrast.dwFlags & HCF_HIGHCONTRASTON);
    DWORD light = 1;
    DWORD bytes = sizeof(light);
    const auto status =
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &bytes);
    const BOOL dark = !highContrast && status == ERROR_SUCCESS && light == 0;
    if (FAILED(DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(window, 19, &dark, sizeof(dark));
    }
}

void showViewer(HWND window, Viewer& viewer)
{
    if (!viewer.shown) {
        viewer.shown = true;
        ShowWindow(window, viewer.show);
    }
}

void sizeForImage(HWND window, Size image)
{
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
        return;

    const int dpi = int(GetDpiForWindow(window));
    RECT frame{};
    if (!AdjustWindowRectExForDpi(&frame, windowStyle, FALSE, 0, UINT(dpi)))
        return;
    const auto& work = monitor.rcWork;
    const LONG workWidth = work.right - work.left;
    const LONG workHeight = work.bottom - work.top;
    const LONG margin = MulDiv(32, dpi, 96);
    const LONG frameWidth = frame.right - frame.left;
    const LONG frameHeight = frame.bottom - frame.top;
    const LONG maxWidth = std::max(1L, workWidth - margin - frameWidth);
    const LONG maxHeight = std::max(1L, workHeight - margin - frameHeight);
    const auto client = fit(image, {unsigned(maxWidth), unsigned(maxHeight)});
    const LONG width =
        std::clamp<LONG>(LONG(client.width), std::min<LONG>(maxWidth, MulDiv(240, dpi, 96)), maxWidth) + frameWidth;
    const LONG height =
        std::clamp<LONG>(LONG(client.height), std::min<LONG>(maxHeight, MulDiv(112, dpi, 96)), maxHeight) + frameHeight;
    SetWindowPos(window, nullptr, work.left + (workWidth - width) / 2, work.top + (workHeight - height) / 2, width,
                 height, SWP_NOZORDER | SWP_NOACTIVATE);
}

class DecodeSlot {
    Handle first_{CreateMutexW(nullptr, FALSE, L"Local\\amora.Decode.1")};
    Handle second_{CreateMutexW(nullptr, FALSE, L"Local\\amora.Decode.2")};
    HANDLE acquired_{};

public:
    explicit DecodeSlot(const DecodeOptions& options)
    {
        if (!first_.valid() || !second_.valid())
            throw Failure(Error::system);
        const HANDLE slots[]{first_.get(), second_.get()};
        for (;;) {
            checkCancel(options);
            const DWORD result = WaitForMultipleObjects(DWORD(std::size(slots)), slots, FALSE, 50);
            if (result < std::size(slots)) {
                acquired_ = slots[result];
                return;
            }
            if (result >= WAIT_ABANDONED_0 && result < WAIT_ABANDONED_0 + std::size(slots)) {
                acquired_ = slots[result - WAIT_ABANDONED_0];
                return;
            }
            if (result != WAIT_TIMEOUT)
                throw Failure(Error::system);
        }
    }

    DecodeSlot(const DecodeSlot&) = delete;
    DecodeSlot& operator=(const DecodeSlot&) = delete;
    ~DecodeSlot()
    {
        if (acquired_)
            ReleaseMutex(acquired_);
    }
};

void report(HWND window, const std::wstring& message)
{
    MessageBoxW(window, message.c_str(), appName, MB_OK | MB_ICONINFORMATION);
}

std::wstring fileSizeLabel(std::uint64_t bytes)
{
    constexpr const wchar_t* units[]{L"B", L"KiB", L"MiB", L"GiB"};
    auto size = double(bytes);
    std::size_t unit{};
    while (size >= 1024 && unit + 1 < std::size(units)) {
        size /= 1024;
        ++unit;
    }
    std::wostringstream label;
    label << std::fixed << std::setprecision(unit ? 2 : 0) << size << L" " << units[unit] << L" (" << bytes
          << L" bytes)";
    return label.str();
}

struct InfoLine {
    std::wstring label;
    std::wstring value;
};

INT_PTR CALLBACK infoProcedure(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_INITDIALOG) {
        HWND field = GetDlgItem(dialog, infoField);
        HWND button = GetDlgItem(dialog, IDOK);
        constexpr DWORD column = 64;
        SendMessageW(field, EM_SETTABSTOPS, 1, reinterpret_cast<LPARAM>(&column));
        SetWindowTextW(field, reinterpret_cast<const wchar_t*>(lParam));

        RECT line{0, 0, 0, 8};
        RECT area{}, place{}, frame{}, owner{};
        MapDialogRect(dialog, &line);
        GetClientRect(field, &area);
        GetWindowRect(button, &place);
        MapWindowPoints(nullptr, dialog, reinterpret_cast<POINT*>(&place), 2);
        GetWindowRect(dialog, &frame);
        GetWindowRect(GetWindow(dialog, GW_OWNER), &owner);
        const LONG frameHeight = frame.bottom - frame.top;
        const LONG wanted = LONG(SendMessageW(field, EM_GETLINECOUNT, 0, 0)) * line.bottom + line.bottom;
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        LONG height = wanted;
        if (GetMonitorInfoW(MonitorFromWindow(dialog, MONITOR_DEFAULTTONEAREST), &monitor)) {
            const auto workHeight = monitor.rcWork.bottom - monitor.rcWork.top;
            height = std::min(wanted, std::max(line.bottom, workHeight - frameHeight + area.bottom - line.bottom));
        }
        const LONG growth = height - area.bottom;
        const LONG width = frame.right - frame.left;
        const LONG total = frame.bottom - frame.top + growth;
        SetWindowPos(field, nullptr, 0, 0, area.right, height, SWP_NOMOVE | SWP_NOZORDER);
        SetWindowPos(button, nullptr, place.left, place.top + growth, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        SetWindowPos(dialog, nullptr, (owner.left + owner.right - width) / 2, (owner.top + owner.bottom - total) / 2,
                     width, total, SWP_NOZORDER);
        SendMessageW(dialog, DM_REPOSITION, 0, 0);
        SetFocus(field);
        SendMessageW(field, EM_SETSEL, 0, 0);
        return FALSE;
    }
    if (message == WM_COMMAND && (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL)) {
        EndDialog(dialog, 0);
        return TRUE;
    }
    return FALSE;
}

std::wstring dimensions(Size size)
{
    return std::to_wstring(size.width) + L" × " + std::to_wstring(size.height);
}

std::wstring cameraNumber(double value, std::wstring_view prefix, std::wstring_view suffix)
{
    if (!(value > 0) || value >= 100'000)
        return {};
    std::wostringstream label;
    label << prefix << std::setprecision(4) << value << suffix;
    return label.str();
}

void fileInformation(HWND window, const Pane& pane, bool gpuFailed)
{
    if (pane.image.pixels.empty()) {
        report(window, L"File information will be available after the image opens.");
        return;
    }
    const auto& meta = pane.image.metadata;
    const double megapixels = double(meta.stored.width) * meta.stored.height / 1'000'000;
    std::wostringstream stored;
    stored << dimensions(meta.stored) << L" (";
    if (megapixels < 0.01)
        stored << L"<0.01";
    else
        stored << std::fixed << std::setprecision(2) << megapixels;
    stored << L" MP)";
    const auto divisor = std::gcd(meta.oriented.width, meta.oriented.height);
    std::vector<InfoLine> lines{
        {L"Modified", meta.modified},
        {L"Size on disk", fileSizeLabel(meta.fileBytes)},
        {L"Format", meta.format},
        {L"Color space", meta.colorSpace},
        {L"Bit depth", meta.bitDepth ? std::to_wstring(meta.bitDepth) + L" bits" : std::wstring()},
        {L"HDR encoding", meta.dynamicRange},
        {L"Display mode", pane.image.hdr && !gpuFailed ? L"HDR" : L"SDR"},
        {L"Frames", meta.frames > 1 ? std::to_wstring(meta.frames) : std::wstring()},
        {L"Stored pixels", stored.str()},
        {L"Oriented image", meta.oriented == meta.stored ? std::wstring() : dimensions(meta.oriented)},
        {L"Aspect ratio",
         std::to_wstring(meta.oriented.width / divisor) + L":" + std::to_wstring(meta.oriented.height / divisor)},
        {L"Screen preview", pane.image.size == meta.oriented ? std::wstring() : dimensions(pane.image.size)},
        {},
        {L"Camera make", meta.make},
        {L"Camera model", meta.model},
        {L"Lens", meta.lens},
        {L"Focal length", cameraNumber(meta.focalLength, L"", L" mm")},
        {L"Aperture", cameraNumber(meta.aperture, L"f/", L"")},
        {L"Capture date", meta.captured},
        {L"Exposure", meta.exposure},
        {L"ISO", meta.iso},
        {L"Orientation", meta.orientation}};
    std::erase_if(lines, [](const auto& line) {
        return !line.label.empty() && line.value.find_first_not_of(L" \t\r\n") == std::wstring::npos;
    });
    if (lines.back().label.empty())
        lines.pop_back();
    const std::wstring end = L"\r\n";
    std::wstring text = pane.name + end + pane.path + end;
    for (const auto& [label, value] : lines) {
        text += end;
        text += label;
        if (!label.empty())
            text += L'\t';
        text += value;
    }
    DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(infoDialog), window, infoProcedure,
                    reinterpret_cast<LPARAM>(text.c_str()));
}

void fileCommand(HWND window, const Pane& pane, UINT command, bool gpuFailed)
{
    if (command == fileInfo) {
        fileInformation(window, pane, gpuFailed);
        return;
    }
    if (GetFileAttributesW(ioPath(pane.path).c_str()) == INVALID_FILE_ATTRIBUTES) {
        report(window, L"The file could not be found. It may have moved or been deleted.");
        return;
    }
    const Apartment apartment(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (command == openWith) {
        const OPENASINFO info{pane.path.c_str(), nullptr, OAIF_EXEC};
        const HRESULT result = SHOpenWithDialog(window, &info);
        if (FAILED(result) && result != HRESULT_FROM_WIN32(ERROR_CANCELLED) && result != E_ABORT)
            report(window, L"Windows could not open the app picker.");
    } else if (command == reveal) {
        PIDLIST_ABSOLUTE item{};
        HRESULT result = SHParseDisplayName(pane.path.c_str(), nullptr, &item, 0, nullptr);
        const std::unique_ptr<ITEMIDLIST, decltype(&CoTaskMemFree)> owner(item, CoTaskMemFree);
        if (SUCCEEDED(result))
            result = SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
        if (FAILED(result))
            report(window, L"Windows could not select the file in File Explorer.");
    }
}

void comparisonCommand(HWND window, Viewer& viewer, UINT command);

void selectPane(HWND window, Viewer& viewer, bool right)
{
    viewer.activeRight = viewer.comparing() && right;
    if (viewer.comparing()) {
        const auto label =
            viewer.pane(viewer.activeRight).name + L" compared with " + viewer.pane(!viewer.activeRight).name;
        SetWindowTextW(window, label.c_str());
    } else {
        SetWindowTextW(window, viewer.left.name.c_str());
    }
}

bool contextMenu(HWND window, Viewer& viewer, LPARAM parameter)
{
    POINT point{GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)};
    if (point.x == -1 && point.y == -1) {
        RECT area{};
        GetClientRect(window, &area);
        area = paneRect(area, viewer.activeRight, viewer.comparing());
        point = {(area.right + area.left) / 2, (area.bottom + area.top) / 2};
        ClientToScreen(window, &point);
    } else {
        POINT client = point;
        RECT area{};
        ScreenToClient(window, &client);
        GetClientRect(window, &area);
        if (!PtInRect(&area, client))
            return false;
        if (viewer.comparing() && viewer.activeRight != (client.x > area.right / 2))
            selectPane(window, viewer, client.x > area.right / 2);
    }
    HMENU menu = CreatePopupMenu();
    if (!menu)
        return true;
    AppendMenuW(menu, MF_STRING, openWith, L"&Open with");
    AppendMenuW(menu, MF_STRING, reveal, L"Show in File &Explorer");
    AppendMenuW(menu, MF_STRING, fileInfo, L"Show File &Info");
    if (!viewer.left.image.pixels.empty() && viewer.left.image.metadata.frames == 1) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        if (!viewer.right)
            AppendMenuW(menu, MF_STRING, compareWith, L"&Compare with…");
        else {
            if (viewer.comparing())
                AppendMenuW(menu, viewer.linked ? MF_CHECKED : MF_UNCHECKED, linkViews, L"&Link views");
            AppendMenuW(menu, MF_STRING, endComparison, L"&End comparison");
        }
    }
    const UINT selected =
        UINT(TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, point.x, point.y, window, nullptr));
    DestroyMenu(menu);
    if (selected >= compareWith)
        comparisonCommand(window, viewer, selected);
    else if (selected)
        fileCommand(window, viewer.pane(viewer.activeRight), selected, viewer.gpuFailed);
    return true;
}

void paintMatte(HDC dc, const RECT& area)
{
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, RGB(matte, matte, matte));
    FillRect(dc, &area, brush);
}

void paintImage(HDC dc, const RECT& visible, const Image& image, bool fast)
{
    BITMAPV5HEADER bitmap{};
    bitmap.bV5Size = sizeof(bitmap);
    bitmap.bV5Width = LONG(image.size.width);
    bitmap.bV5Height = -LONG(image.size.height);
    bitmap.bV5Planes = 1;
    bitmap.bV5BitCount = 32;
    bitmap.bV5Compression = BI_BITFIELDS;
    bitmap.bV5RedMask = 0x00ff0000;
    bitmap.bV5GreenMask = 0x0000ff00;
    bitmap.bV5BlueMask = 0x000000ff;
    bitmap.bV5CSType = LCS_sRGB;
    bitmap.bV5Intent = LCS_GM_IMAGES;
    const Size shown{unsigned(visible.right - visible.left), unsigned(visible.bottom - visible.top)};
    SetStretchBltMode(dc, fast || shown == image.size ? COLORONCOLOR : HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, visible.left, visible.top, visible.right - visible.left, visible.bottom - visible.top, 0, 0,
                  int(image.size.width), int(image.size.height), image.pixels.data(),
                  reinterpret_cast<const BITMAPINFO*>(&bitmap), DIB_RGB_COLORS, SRCCOPY);
}

void paintPane(HDC dc, const RECT& dirty, const RECT& area, const Pane& pane, bool fast)
{
    const auto& image = pane.image;
    RECT covered{};
    const RECT visible = pane.view.imageRect(area, image.metadata.oriented);
    if (image.pixels.empty() || image.hdr || !IntersectRect(&covered, &dirty, &visible)) {
        paintMatte(dc, dirty);
        return;
    }

    const int saved = SaveDC(dc);
    IntersectClipRect(dc, area.left, area.top, area.right, area.bottom);
    SetICMMode(dc, ICM_ON);
    RECT sharp{};
    if (!pane.detail.pixels.empty()) {
        const RECT part = areaRect(visible, image.metadata.oriented, pane.detail.area);
        if (IntersectRect(&sharp, &part, &covered)) {
            paintImage(dc, part, pane.detail, fast);
            ExcludeClipRect(dc, part.left, part.top, part.right, part.bottom);
        }
    }
    if (!EqualRect(&sharp, &covered))
        paintImage(dc, visible, image, fast);
    RestoreDC(dc, saved);
    if (!EqualRect(&covered, &dirty)) {
        const RECT bands[]{{dirty.left, dirty.top, dirty.right, covered.top},
                           {dirty.left, covered.bottom, dirty.right, dirty.bottom},
                           {dirty.left, covered.top, covered.left, covered.bottom},
                           {covered.right, covered.top, dirty.right, covered.bottom}};
        for (const auto& band : bands)
            if (!IsRectEmpty(&band))
                paintMatte(dc, band);
    }
}

void paintClient(HWND window, HDC dc, const RECT& dirty, const Viewer& viewer)
{
    if (IsRectEmpty(&dirty))
        return;
    RECT client{};
    GetClientRect(window, &client);
    if (!viewer.comparing()) {
        paintPane(dc, dirty, client, viewer.left, viewer.fastScaling);
        return;
    }
    const RECT left = paneRect(client, false, true);
    const RECT right = paneRect(client, true, true);
    const RECT divider{left.right, client.top, right.left, client.bottom};
    RECT section{};
    if (IntersectRect(&section, &left, &dirty))
        paintPane(dc, section, left, viewer.left, viewer.fastScaling);
    if (IntersectRect(&section, &right, &dirty))
        paintPane(dc, section, right, *viewer.right, viewer.fastScaling);
    if (IntersectRect(&section, &divider, &dirty))
        FillRect(dc, &section, GetSysColorBrush(COLOR_3DSHADOW));
}

void paintUpdate(HWND window, const Viewer& viewer)
{
    struct {
        RGNDATAHEADER header;
        RECT strips[4];
    } update{};
    const std::unique_ptr<std::remove_pointer_t<HRGN>, decltype(&DeleteObject)> region(CreateRectRgn(0, 0, 0, 0),
                                                                                       DeleteObject);
    if (region && GetUpdateRgn(window, region.get(), FALSE) == COMPLEXREGION)
        GetRegionData(region.get(), sizeof(update), reinterpret_cast<RGNDATA*>(&update));
    PAINTSTRUCT state{};
    HDC dc = BeginPaint(window, &state);
    if (!update.header.nCount || update.header.nCount > std::size(update.strips))
        paintClient(window, dc, state.rcPaint, viewer);
    else
        for (const RECT& strip : std::span(update.strips, update.header.nCount)) {
            const int saved = SaveDC(dc);
            IntersectClipRect(dc, strip.left, strip.top, strip.right, strip.bottom);
            paintClient(window, dc, strip, viewer);
            RestoreDC(dc, saved);
        }
    EndPaint(window, &state);
}

void refine(HWND window, Viewer& viewer);

void paintHdr(HWND window, Viewer& viewer)
{
    ValidateRect(window, nullptr);
    RECT client{};
    GetClientRect(window, &client);
    std::array<HdrLayer, 4> layers{};
    const auto layer = [&](const Pane& pane, bool right) {
        const auto whole = pane.image.metadata.oriented;
        const RECT clip = paneRect(client, right, viewer.comparing());
        const RECT bounds = pane.view.imageRect(clip, whole);
        const std::size_t index = right ? 2 : 0;
        layers[index] = {&pane.image, bounds, clip};
        if (!pane.detail.pixels.empty())
            layers[index + 1] = {&pane.detail, areaRect(bounds, whole, pane.detail.area), clip};
    };
    layer(viewer.left, false);
    if (viewer.comparing())
        layer(*viewer.right, true);
    try {
        if (!viewer.hdr)
            viewer.hdr = createHdrView(window);
        const auto white = (viewer.left.image.hdr ? viewer.left : *viewer.right).range.white;
        viewer.hdr->draw(layers, viewer.fastScaling, white / scRgbWhite);
    } catch (const std::exception&) {
        viewer.hdr.reset();
        viewer.gpuFailed = true;
        viewer.left.outdated = viewer.left.image.hdr;
        if (viewer.right)
            viewer.right->outdated = viewer.right->image.hdr;
        refine(window, viewer);
    }
}

void syncViews(RECT client, Viewer& viewer)
{
    if (!viewer.comparing() || !viewer.linked)
        return;
    const auto& source = viewer.pane(viewer.activeRight);
    auto& target = viewer.pane(!viewer.activeRight);
    const auto sourceArea = paneRect(client, viewer.activeRight, true);
    const auto targetArea = paneRect(client, !viewer.activeRight, true);
    const auto sourceRect = source.view.imageRect(sourceArea, source.image.metadata.oriented);
    target.view.zoom = source.view.zoom;
    const auto targetRect = target.view.imageRect(targetArea, target.image.metadata.oriented);
    target.view.offsetX =
        source.view.offsetX * (targetRect.right - targetRect.left) / (sourceRect.right - sourceRect.left);
    target.view.offsetY =
        source.view.offsetY * (targetRect.bottom - targetRect.top) / (sourceRect.bottom - sourceRect.top);
    target.view.clampPan(targetArea, target.image.metadata.oriented);
}

void rescale(HWND window, Viewer& viewer)
{
    const bool timed = SetTimer(window, settleTimer, settleDelay, nullptr) != 0;
    viewer.fastScaling = timed && viewer.settling;
    viewer.settling = timed;
    RECT client{};
    GetClientRect(window, &client);
    syncViews(client, viewer);
    const auto discard = [&](Pane& pane, bool right) {
        const RECT area = paneRect(client, right, viewer.comparing());
        const RECT bounds = pane.view.imageRect(area, pane.image.metadata.oriented);
        if (std::cmp_less_equal(bounds.right - bounds.left, pane.image.size.width) &&
            std::cmp_less_equal(bounds.bottom - bounds.top, pane.image.size.height))
            pane.detail = {};
    };
    discard(viewer.left, false);
    if (viewer.comparing())
        discard(*viewer.right, true);
    if (viewer.decoding && viewer.request.region && !viewer.cancelled)
        refine(window, viewer);
    InvalidateRect(window, nullptr, FALSE);
}

void pan(HWND window, Viewer& viewer, LONG x, LONG y)
{
    RECT client{};
    GetClientRect(window, &client);
    auto& pane = viewer.pane(viewer.activeRight);
    auto& view = pane.view;
    const Size size = pane.image.metadata.oriented;
    const RECT area = paneRect(client, viewer.activeRight, viewer.comparing());
    const RECT before = view.imageRect(area, size);
    view.offsetX += x;
    view.offsetY += y;
    view.clampPan(area, size);
    const RECT after = view.imageRect(area, size);
    if (EqualRect(&before, &after))
        return;
    SetTimer(window, settleTimer, settleDelay, nullptr);
    syncViews(client, viewer);
    if (viewer.comparing() || viewer.hdr || GetUpdateRect(window, nullptr, FALSE))
        InvalidateRect(window, nullptr, FALSE);
    else
        ScrollWindowEx(window, after.left - before.left, after.top - before.top, nullptr, nullptr, nullptr, nullptr,
                       SW_INVALIDATE);
    UpdateWindow(window);
}

Size displaySize(HWND window)
{
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
        return {1920, 1080};
    const RECT& area = monitor.rcMonitor;
    return fit({unsigned(area.right - area.left), unsigned(area.bottom - area.top)}, {7680, 4320});
}

void startDecode(HWND window, Viewer& viewer, Request request)
{
    const auto& pane = viewer.pane(request.right);
    request.monitor = viewer.monitor;
    request.displaySequence = viewer.displaySequence;
    viewer.request = request;
    viewer.cancelled = false;
    viewer.worker = std::thread([window, &viewer, request, path = pane.path, tone = pane.image.tone, range = pane.range,
                                 raw = pane.image.raw, gpu = !viewer.gpuFailed]() mutable {
        viewer.ready.reset();
        viewer.failure.reset();
        try {
            if (!request.region)
                range = gpu ? displayRange(request.monitor) : DisplayRange{};
            DecodeOptions options{request.bounds, &viewer.cancelled, request.region};
            options.raw = std::move(raw);
            options.white = range.white / scRgbWhite;
            if (range.hdr)
                options.headroom = [&range, monitor = request.monitor] {
                    return std::max(1.0f, peakLuminance(monitor) / range.white);
                };
            if (request.region)
                options.tone = tone;
            const DecodeSlot slot(options);
            viewer.ready = decode(path, options);
            if (!viewer.ready->hdr)
                composite(*viewer.ready, matte);
            viewer.readyRange = range;
        } catch (const Failure& error) {
            viewer.failure = error.code;
        } catch (const std::bad_alloc&) {
            viewer.failure = Error::tooLarge;
        } catch (...) {
            viewer.failure = Error::system;
        }
        PostMessageW(window, decoded, 0, 0);
    });
    viewer.decoding = true;
}

bool covers(const Region& area, Size pixels, const Region& needed, double scaleX, double scaleY)
{
    return area.left <= needed.left && area.top <= needed.top &&
           area.left + area.size.width >= needed.left + needed.size.width &&
           area.top + area.size.height >= needed.top + needed.size.height &&
           pixels.width + 1 >= area.size.width * scaleX && pixels.height + 1 >= area.size.height * scaleY;
}

Region regionOf(const RECT& part, const RECT& bounds, Size whole)
{
    const double across = double(whole.width) / (bounds.right - bounds.left);
    const double down = double(whole.height) / (bounds.bottom - bounds.top);
    const auto left = unsigned((part.left - bounds.left) * across);
    const auto top = unsigned((part.top - bounds.top) * down);
    const auto right = std::min(whole.width, unsigned(std::ceil((part.right - bounds.left) * across)));
    const auto bottom = std::min(whole.height, unsigned(std::ceil((part.bottom - bounds.top) * down)));
    return {left, top, {std::max(1u, right - left), std::max(1u, bottom - top)}};
}

std::optional<Request> requestFor(RECT client, Viewer& viewer, Size monitor, bool right)
{
    auto& pane = viewer.pane(right);
    const auto& image = pane.image;
    if (IsRectEmpty(&client) || image.metadata.frames > 1 || !pane.refinable)
        return {};
    const bool comparing = viewer.comparing();
    const Size limits{unsigned(client.right - client.left), unsigned(client.bottom - client.top)};
    const Size display = comparing || right ? fit(limits, monitor) : monitor;
    if (image.pixels.empty())
        return right ? std::optional<Request>{{display, {}, {}, right}} : std::nullopt;
    const Size whole = image.metadata.oriented;
    const Size wanted = fit(whole, display);
    const RECT bounds = pane.view.imageRect(client, whole);
    RECT visible{};
    if (pane.outdated ||
        (display != pane.display &&
         (comparing ? wanted != image.size : wanted.width > image.size.width || wanted.height > image.size.height)))
        return Request{display, {}, {}, right};
    if ((std::cmp_greater(bounds.right - bounds.left, image.size.width) ||
         std::cmp_greater(bounds.bottom - bounds.top, image.size.height)) &&
        image.size != whole && IntersectRect(&visible, &client, &bounds)) {
        const double scaleX = std::min(double(bounds.right - bounds.left) / whole.width, 1.0);
        const double scaleY = std::min(double(bounds.bottom - bounds.top) / whole.height, 1.0);
        const Region needed = regionOf(visible, bounds, whole);
        if (viewer.decoding && viewer.request.right == right && viewer.request.region &&
            covers(*viewer.request.region, viewer.request.bounds, needed, scaleX, scaleY))
            return viewer.request;
        if (!covers(pane.detail.area, pane.detail.size, needed, scaleX, scaleY)) {
            if (!comparing) {
                InflateRect(&visible, int(limits.width / 8), int(limits.height / 8));
                IntersectRect(&visible, &visible, &bounds);
            }
            const Region region = regionOf(visible, bounds, whole);
            const RECT target = areaRect(bounds, whole, region);
            return Request{
                {unsigned(target.right - target.left), unsigned(target.bottom - target.top)}, region, {}, right};
        }
    } else {
        pane.detail = {};
    }
    return {};
}

void refine(HWND window, Viewer& viewer)
{
    if (viewer.left.image.pixels.empty() || viewer.sizing || IsIconic(window))
        return;
    RECT client{};
    GetClientRect(window, &client);
    const auto monitor = displaySize(window);
    const auto wanted = [&](bool right) {
        return requestFor(paneRect(client, right, viewer.right != nullptr), viewer, monitor, right);
    };
    if (viewer.decoding) {
        if (viewer.request.region && (!viewer.request.right || viewer.right)) {
            const auto request = wanted(viewer.request.right);
            if (!request || request->region != viewer.request.region)
                viewer.cancelled = true;
        }
        return;
    }
    const bool startRight = viewer.right && (!viewer.comparing() || viewer.activeRight);
    auto request = wanted(startRight);
    if (!request && viewer.right)
        request = wanted(!startRight);
    if (!request)
        return;
    try {
        startDecode(window, viewer, *request);
    } catch (const std::system_error&) {
        if (request->right && !viewer.comparing()) {
            viewer.right.reset();
            report(window, describeError(Error::system));
        } else {
            viewer.pane(request->right).refinable = false;
        }
    }
}

void checkDisplay(HWND window, Viewer& viewer)
{
    ++viewer.displaySequence;
    if (viewer.left.image.pixels.empty())
        return;
    const auto range = viewer.gpuFailed ? DisplayRange{} : displayRange(viewer.monitor);
    viewer.left.outdated = range != viewer.left.range;
    if (viewer.comparing())
        viewer.right->outdated = range != viewer.right->range;
    InvalidateRect(window, nullptr, FALSE);
    refine(window, viewer);
}

std::optional<std::wstring> chooseComparison(HWND window)
{
    const Apartment apartment(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!apartment.available())
        throw Failure(Error::system);
    ComPtr<IFileOpenDialog> dialog;
    check(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                           reinterpret_cast<void**>(dialog.put())),
          Error::system);
    check(dialog->SetOptions(FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST), Error::system);
    check(dialog->SetTitle(L"Choose an image to compare"), Error::system);
    const HRESULT shown = dialog->Show(window);
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        return {};
    check(shown, Error::system);
    ComPtr<IShellItem> item;
    check(dialog->GetResult(item.put()), Error::system);
    wchar_t* path{};
    const auto result = item->GetDisplayName(SIGDN_FILESYSPATH, &path);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owner(path, CoTaskMemFree);
    check(result, Error::unreadable);
    return absolutePath(owner.get());
}

void comparisonCommand(HWND window, Viewer& viewer, UINT command)
{
    if (command == linkViews) {
        viewer.linked = !viewer.linked;
        rescale(window, viewer);
        return;
    }
    if (command == endComparison) {
        if (GetCapture() == window)
            ReleaseCapture();
        if (viewer.decoding && viewer.request.right)
            viewer.cancelled = true;
        viewer.right.reset();
        viewer.left.detail = {};
        if (!viewer.showsHdr())
            viewer.hdr.reset();
        selectPane(window, viewer, false);
        InvalidateRect(window, nullptr, FALSE);
        refine(window, viewer);
        return;
    }
    try {
        auto choice = chooseComparison(window);
        if (!choice)
            return;
        viewer.right = std::make_unique<Pane>();
        viewer.right->path = std::move(*choice);
        const auto& path = viewer.right->path;
        viewer.right->name = path.substr(path.find_last_of(L"\\/") + 1);
        viewer.linked = true;
        if (viewer.decoding && viewer.request.region)
            viewer.cancelled = true;
        refine(window, viewer);
    } catch (const Failure& failure) {
        viewer.right.reset();
        report(window, describeError(failure.code));
    } catch (const std::bad_alloc&) {
        viewer.right.reset();
        report(window, describeError(Error::tooLarge));
    }
}

bool waitFor(const Player& player, HANDLE event)
{
    const HANDLE events[]{player.stopped.get(), event};
    return WaitForMultipleObjects(DWORD(std::size(events)), events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1;
}

void play(HWND window, const Viewer& viewer, Player& player)
{
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Ticks = std::chrono::duration<std::int64_t, std::ratio<1, 10'000'000>>;
    const Apartment apartment(COINIT_MULTITHREADED);
    const DecodeOptions options{viewer.request.bounds, &viewer.cancelled, {}};
    HANDLE precise = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const Handle timer(precise ? precise : CreateWaitableTimerW(nullptr, FALSE, nullptr));
    const auto animation = openAnimation(viewer.left.path);
    Image frame;
    auto due = Clock::now();
    for (bool first = true;; first = false) {
        std::chrono::milliseconds delay{};
        {
            const DecodeSlot slot(options);
            delay = animation->next(frame, options);
            composite(frame, matte);
        }
        LARGE_INTEGER wait{};
        wait.QuadPart = -std::max<std::int64_t>(0, std::chrono::duration_cast<Ticks>(due - Clock::now()).count());
        if (!SetWaitableTimer(timer.get(), &wait, 0, nullptr, nullptr, FALSE) || !waitFor(player, timer.get()))
            return;
        if (!waitFor(player, player.visible.get()))
            return;
        if (!first) {
            bool waiting{};
            {
                const std::scoped_lock lock(player.mutex);
                std::swap(player.frame, frame);
                waiting = std::exchange(player.fresh, true);
            }
            if (!waiting)
                PostMessageW(window, advanced, 0, 0);
        }
        due = std::max(due, Clock::now() - 100ms) + (delay < 20ms ? 100ms : delay);
    }
}

void startPlayer(HWND window, Viewer& viewer)
{
    viewer.player = std::make_unique<Player>();
    auto& player = *viewer.player;
    if (IsIconic(window))
        ResetEvent(player.visible.get());
    try {
        player.thread = std::thread([window, &viewer, &player] {
            try {
                play(window, viewer, player);
            } catch (const std::exception&) {
                return;
            }
        });
    } catch (const std::system_error&) {
        viewer.player.reset();
    }
}

void stop(Viewer& viewer)
{
    viewer.cancelled = true;
    viewer.update.reset();
    if (viewer.player && viewer.player->thread.joinable()) {
        SetEvent(viewer.player->stopped.get());
        viewer.player->thread.join();
    }
    if (viewer.worker.joinable())
        viewer.worker.join();
}

void openPage(HWND window, const std::wstring& address, const wchar_t* failure)
{
    const Apartment apartment(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"open", address.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <=
        32)
        report(window, failure);
}

bool ask(HWND window, const std::wstring& question)
{
    return MessageBoxW(window, question.c_str(), appName, MB_YESNO | MB_ICONINFORMATION) == IDYES;
}

void offerUpdate(HWND window, Viewer& viewer)
{
    const auto version = takeUpdateOffer();
    if (!version)
        viewer.update = checkForUpdate();
    else if (ask(window, appName + (L" " + *version) + L" is available. Open the download page?"))
        openPage(window, releasePage, L"Windows could not open the download page.");
}

void reportFailure(HWND window, const std::wstring& name, Error error)
{
    const auto message = name + L"\n\n" + describeError(error);
    const wchar_t* product = error == Error::needsHeif     ? L"9PMMSR1CGPWG"
                             : error == Error::needsHevc   ? L"9NMZLZ57R3T7"
                             : error == Error::needsAv1    ? L"9MVZQVXJBQ9V"
                             : error == Error::needsJpegXl ? L"9MZPRTH5C0TB"
                                                           : nullptr;
    if (!product) {
        report(window, message);
        return;
    }
    if (ask(window, message + L"\n\nOpen its Microsoft Store page?"))
        openPage(window, std::wstring(L"ms-windows-store://pdp/?ProductId=") + product,
                 L"Windows could not open the Microsoft Store.");
}

LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_NCCREATE) {
        const auto* creation = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
    }
    auto* viewer = reinterpret_cast<Viewer*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!viewer)
        return DefWindowProcW(window, message, wParam, lParam);

    switch (message) {
    case WM_PAINT:
        if (viewer->showsHdr())
            paintHdr(window, *viewer);
        else
            paintUpdate(window, *viewer);
        return 0;
    case WM_PRINTCLIENT: {
        RECT area{};
        GetClientRect(window, &area);
        paintClient(window, reinterpret_cast<HDC>(wParam), area, *viewer);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_CONTEXTMENU:
        if (contextMenu(window, *viewer, lParam))
            return 0;
        break;
    case WM_MOUSEWHEEL: {
        if (!viewer->left.image.pixels.empty()) {
            RECT client{};
            GetClientRect(window, &client);
            POINT anchor{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(window, &anchor);
            if (PtInRect(&client, anchor)) {
                if (viewer->comparing() && GetCapture() != window &&
                    viewer->activeRight != (anchor.x > client.right / 2))
                    selectPane(window, *viewer, anchor.x > client.right / 2);
                auto& pane = viewer->pane(viewer->activeRight);
                pane.view.zoomAt(paneRect(client, viewer->activeRight, viewer->comparing()),
                                 pane.image.metadata.oriented, anchor,
                                 GET_WHEEL_DELTA_WPARAM(wParam) / double(WHEEL_DELTA));
                rescale(window, *viewer);
            }
        }
        return 0;
    }
    case WM_KEYDOWN: {
        if (viewer->left.image.pixels.empty())
            break;
        RECT client{};
        GetClientRect(window, &client);
        auto& pane = viewer->pane(viewer->activeRight);
        const RECT area = paneRect(client, viewer->activeRight, viewer->comparing());
        const POINT center{(area.left + area.right) / 2, (area.top + area.bottom) / 2};
        switch (wParam) {
        case VK_LEFT:
        case VK_RIGHT:
        case VK_UP:
        case VK_DOWN: {
            const LONG step = MulDiv(32, int(GetDpiForWindow(window)), 96) * LOWORD(lParam);
            const LONG x = LONG(wParam == VK_LEFT) - LONG(wParam == VK_RIGHT);
            const LONG y = LONG(wParam == VK_UP) - LONG(wParam == VK_DOWN);
            pan(window, *viewer, x * step, y * step);
            return 0;
        }
        case VK_TAB:
            if (viewer->comparing() && GetCapture() != window) {
                selectPane(window, *viewer, !viewer->activeRight);
                return 0;
            }
            return DefWindowProcW(window, message, wParam, lParam);
        case VK_ADD:
        case VK_OEM_PLUS:
            pane.view.zoomAt(area, pane.image.metadata.oriented, center, 1);
            break;
        case VK_SUBTRACT:
        case VK_OEM_MINUS:
            pane.view.zoomAt(area, pane.image.metadata.oriented, center, -1);
            break;
        case '0':
        case VK_NUMPAD0:
            pane.view.zoom = 1;
            pane.view.offsetX = pane.view.offsetY = 0;
            break;
        default:
            return DefWindowProcW(window, message, wParam, lParam);
        }
        rescale(window, *viewer);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (viewer->left.image.pixels.empty())
            break;
        RECT client{};
        GetClientRect(window, &client);
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (viewer->comparing() && viewer->activeRight != (point.x > client.right / 2))
            selectPane(window, *viewer, point.x > client.right / 2);
        auto& pane = viewer->pane(viewer->activeRight);
        const RECT area = paneRect(client, viewer->activeRight, viewer->comparing());
        const RECT bounds = pane.view.imageRect(area, pane.image.metadata.oriented);
        if ((bounds.right - bounds.left > area.right - area.left ||
             bounds.bottom - bounds.top > area.bottom - area.top) &&
            PtInRect(&bounds, point) && PtInRect(&area, point)) {
            SetCapture(window);
            pane.view.dragFrom = point;
            pane.view.dragging = true;
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        auto& view = viewer->pane(viewer->activeRight).view;
        if (view.dragging) {
            const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const POINT previous = std::exchange(view.dragFrom, point);
            pan(window, *viewer, point.x - previous.x, point.y - previous.y);
            return 0;
        }
        break;
    }
    case WM_SETCURSOR:
        if (viewer->pane(viewer->activeRight).view.dragging) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            return TRUE;
        }
        break;
    case WM_LBUTTONUP:
    case WM_CANCELMODE:
        if (GetCapture() == window) {
            ReleaseCapture();
            break;
        }
        [[fallthrough]];
    case WM_CAPTURECHANGED:
        if (viewer->pane(viewer->activeRight).view.dragging) {
            viewer->pane(viewer->activeRight).view.dragging = false;
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        }
        break;
    case WM_SIZE:
        if (!viewer->left.image.pixels.empty()) {
            RECT client{};
            GetClientRect(window, &client);
            viewer->left.view.clampPan(paneRect(client, false, viewer->comparing()),
                                       viewer->left.image.metadata.oriented);
            if (viewer->comparing()) {
                viewer->right->view.clampPan(paneRect(client, true, true), viewer->right->image.metadata.oriented);
                syncViews(client, *viewer);
            }
            if (viewer->sizing)
                rescale(window, *viewer);
            else
                refine(window, *viewer);
        }
        if (viewer->player)
            (wParam == SIZE_MINIMIZED ? ResetEvent : SetEvent)(viewer->player->visible.get());
        break;
    case WM_ENTERSIZEMOVE:
        viewer->sizedByUser = viewer->sizing = true;
        break;
    case WM_EXITSIZEMOVE:
        viewer->sizing = false;
        refine(window, *viewer);
        break;
    case WM_DPICHANGED: {
        const auto& bounds = *reinterpret_cast<RECT*>(lParam);
        SetWindowPos(window, nullptr, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_THEMECHANGED:
    case WM_SETTINGCHANGE:
        applyCaptionTheme(window);
        [[fallthrough]];
    case WM_DISPLAYCHANGE:
        checkDisplay(window, *viewer);
        break;
    case WM_MOVE:
        if (const auto monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST); monitor != viewer->monitor) {
            viewer->monitor = monitor;
            checkDisplay(window, *viewer);
        }
        break;
    case WM_TIMER:
        if (wParam == loadingTimer) {
            KillTimer(window, loadingTimer);
            showViewer(window, *viewer);
            return 0;
        }
        if (wParam == settleTimer) {
            KillTimer(window, settleTimer);
            viewer->settling = false;
            if (viewer->fastScaling) {
                viewer->fastScaling = false;
                InvalidateRect(window, nullptr, FALSE);
            }
            refine(window, *viewer);
            return 0;
        }
        break;
    case decoded: {
        const auto request = viewer->request;
        viewer->worker.join();
        viewer->decoding = false;
        if (viewer->cancelled || (request.right && !viewer->right)) {
            viewer->ready.reset();
            if (!viewer->settling)
                refine(window, *viewer);
            return 0;
        }
        auto& pane = viewer->pane(request.right);
        const bool first = pane.image.pixels.empty();
        if (first && !request.right)
            KillTimer(window, loadingTimer);
        if (!viewer->ready) {
            const Error error = viewer->failure.value_or(Error::system);
            if (first) {
                if (request.right) {
                    const auto name = std::move(pane.name);
                    viewer->right.reset();
                    if (error != Error::cancelled)
                        reportFailure(window, name, error);
                    refine(window, *viewer);
                } else {
                    reportFailure(window, pane.name, error);
                    DestroyWindow(window);
                }
                return 0;
            }
            pane.refinable = error == Error::cancelled;
            refine(window, *viewer);
            return 0;
        }
        if (first && request.right && viewer->ready->metadata.frames > 1) {
            viewer->ready.reset();
            viewer->right.reset();
            report(window, L"Choose a still image to compare.");
            refine(window, *viewer);
            return 0;
        }
        if (!first && (!pane.image.revision || viewer->ready->revision != pane.image.revision)) {
            pane.refinable = false;
            pane.outdated = false;
        } else if (request.region) {
            if (viewer->ready->hdr == pane.image.hdr) {
                pane.image.raw = std::move(viewer->ready->raw);
                pane.detail = std::move(*viewer->ready);
            } else
                pane.refinable = false;
        } else {
            pane.image = std::move(*viewer->ready);
            pane.detail = {};
            pane.range = viewer->readyRange;
            pane.display = request.bounds;
            pane.outdated = false;
        }
        viewer->ready.reset();
        if (!viewer->showsHdr())
            viewer->hdr.reset();
        if (first) {
            if (request.right) {
                if (GetCapture() == window)
                    ReleaseCapture();
                viewer->left.detail = {};
                RECT client{};
                GetClientRect(window, &client);
                const auto area = paneRect(client, false, true);
                viewer->left.view.clampPan(area, viewer->left.image.metadata.oriented);
                selectPane(window, *viewer, false);
                syncViews(client, *viewer);
            } else {
                if (!viewer->sizedByUser && !IsZoomed(window) && !IsIconic(window))
                    sizeForImage(window, viewer->left.image.metadata.oriented);
                if (viewer->left.image.metadata.frames > 1)
                    startPlayer(window, *viewer);
                showViewer(window, *viewer);
            }
        }
        InvalidateRect(window, nullptr, FALSE);
        if (viewer->displaySequence != request.displaySequence || (viewer->gpuFailed && pane.image.hdr))
            checkDisplay(window, *viewer);
        else
            refine(window, *viewer);
        if (first && !request.right)
            PostMessageW(window, settled, 0, 0);
        return 0;
    }
    case settled:
        UpdateWindow(window);
        offerUpdate(window, *viewer);
        return 0;
    case advanced: {
        auto& player = *viewer->player;
        const std::scoped_lock lock(player.mutex);
        std::swap(viewer->left.image.pixels, player.frame.pixels);
        viewer->left.image.size = player.frame.size;
        player.fresh = false;
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    }
    case WM_DESTROY:
        KillTimer(window, loadingTimer);
        viewer->hdr.reset();
        viewer->cancelled.store(true, std::memory_order_relaxed);
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    if (__argc != 2) {
        report(nullptr, L"Open an image from File Explorer to view it in amora.");
        return 0;
    }
    Viewer viewer;
    try {
        viewer.left.path = absolutePath(__wargv[1]);
    } catch (const Failure& failure) {
        report(nullptr, describeError(failure.code));
        return 1;
    }
    viewer.left.name = viewer.left.path.substr(viewer.left.path.find_last_of(L"\\/") + 1);
    viewer.show = show == SW_HIDE ? SW_SHOWNORMAL : show;

    WNDCLASSEXW type{};
    type.cbSize = sizeof(type);
    type.style = CS_HREDRAW | CS_VREDRAW;
    type.lpfnWndProc = windowProcedure;
    type.hInstance = instance;
    type.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(iconId));
    type.hIconSm =
        static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(iconId), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                      GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.lpszClassName = L"amora.Viewer";
    if (!RegisterClassExW(&type))
        return 1;
    POINT cursor{};
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const bool place =
        GetCursorPos(&cursor) && GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &monitor);
    HWND window = CreateWindowExW(
        0, type.lpszClassName, viewer.left.name.c_str(), windowStyle, place ? monitor.rcWork.left + 8 : CW_USEDEFAULT,
        place ? monitor.rcWork.top + 8 : CW_USEDEFAULT, 640, 480, nullptr, nullptr, instance, &viewer);
    if (!window)
        return 1;
    applyCaptionTheme(window);
    sizeForImage(window, {640, 480});
    if (!SetTimer(window, loadingTimer, 200, nullptr))
        showViewer(window, viewer);
    try {
        viewer.left.display = displaySize(window);
        viewer.monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        startDecode(window, viewer, {viewer.left.display, {}});
    } catch (...) {
        report(window, describeError(Error::system));
        DestroyWindow(window);
        return 1;
    }
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    stop(viewer);
    return int(message.wParam);
}
