#include "windows_codec.h"

#include <algorithm>
#include <cmath>
#include <dwmapi.h>
#include <iomanip>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <shellapi.h>
#include <shlobj.h>
#include <sstream>
#include <thread>
#include <uxtheme.h>
#include <windowsx.h>

using namespace qview;

namespace {

constexpr wchar_t appName[] = L"amora";
constexpr int iconId = 101;
constexpr unsigned matte = 26;
constexpr UINT decoded = WM_APP + 1;
constexpr UINT_PTR loadingTimer = 1;
constexpr DWORD windowStyle = WS_OVERLAPPEDWINDOW;
constexpr std::uint64_t maxPaintBufferBytes = 32ull * 1024 * 1024;
enum Command : UINT { openWith = 1, reveal, fileInfo };

struct Viewport {
    double zoom{1};
    double offsetX{}, offsetY{};
    POINT dragFrom{};
    bool dragging{};

    RECT imageRect(RECT client, Size image) const
    {
        const auto size = fit(image, {unsigned(client.right), unsigned(client.bottom)});
        const auto width = std::max(1L, std::lround(size.width * zoom));
        const auto height = std::max(1L, std::lround(size.height * zoom));
        const double maxX = std::max(0L, width - client.right) / 2.0;
        const double maxY = std::max(0L, height - client.bottom) / 2.0;
        const LONG x = LONG(std::floor((client.right - width) / 2.0 + std::clamp(offsetX, -maxX, maxX)));
        const LONG y = LONG(std::floor((client.bottom - height) / 2.0 + std::clamp(offsetY, -maxY, maxY)));
        return {x, y, x + width, y + height};
    }

    void clampPan(RECT client, Size image)
    {
        const auto bounds = imageRect(client, image);
        const double maxX = std::max(0L, bounds.right - bounds.left - client.right) / 2.0;
        const double maxY = std::max(0L, bounds.bottom - bounds.top - client.bottom) / 2.0;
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
        offsetX = (offsetX + client.right / 2.0 - anchor.x) * ratio - (client.right / 2.0 - anchor.x);
        offsetY = (offsetY + client.bottom / 2.0 - anchor.y) * ratio - (client.bottom / 2.0 - anchor.y);
        zoom = next;
        clampPan(client, image);
    }
};

struct Viewer {
    std::wstring path;
    std::wstring name;
    HMONITOR monitor{};
    Image image;
    Viewport view;
    int show{SW_SHOWNORMAL};
    bool shown{}, sizedByUser{}, bufferedPainting{};
    std::mutex mutex;
    std::optional<Image> ready;
    std::optional<Error> failure;
    std::atomic_bool cancelled{};
    std::thread worker;
};

void applyCaptionTheme(HWND window)
{
    HIGHCONTRASTW contrast{};
    contrast.cbSize = sizeof(contrast);
    const bool highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
                              (contrast.dwFlags & HCF_HIGHCONTRASTON);
    DWORD light = 1;
    DWORD bytes = sizeof(light);
    const auto status = RegGetValueW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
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

    const UINT dpi = GetDpiForWindow(window);
    RECT frame{};
    if (!AdjustWindowRectExForDpi(&frame, windowStyle, FALSE, 0, dpi))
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
    const LONG width = std::clamp<LONG>(client.width, std::min<LONG>(maxWidth, MulDiv(240, dpi, 96)), maxWidth) + frameWidth;
    const LONG height = std::clamp<LONG>(client.height, std::min<LONG>(maxHeight, MulDiv(112, dpi, 96)), maxHeight) + frameHeight;
    SetWindowPos(window, nullptr, work.left + (workWidth - width) / 2, work.top + (workHeight - height) / 2,
                 width, height, SWP_NOZORDER | SWP_NOACTIVATE);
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

    ~DecodeSlot() { if (acquired_) ReleaseMutex(acquired_); }
};

void report(HWND window, const std::wstring& message)
{
    MessageBoxW(window, message.c_str(), appName, MB_OK | MB_ICONINFORMATION);
}

std::wstring fileSizeLabel(std::uint64_t bytes)
{
    constexpr const wchar_t* units[]{L"B", L"KiB", L"MiB", L"GiB"};
    double size = static_cast<double>(bytes);
    std::size_t unit{};
    while (size >= 1024 && unit + 1 < std::size(units)) {
        size /= 1024;
        ++unit;
    }
    std::wostringstream label;
    label << std::fixed << std::setprecision(unit ? 2 : 0) << size << L" " << units[unit]
          << L" (" << bytes << L" bytes)";
    return label.str();
}

void fileInformation(HWND window, const Viewer& viewer)
{
    if (viewer.image.pixels.empty()) {
        report(window, L"File information will be available after the image opens.");
        return;
    }
    const auto& meta = viewer.image.metadata;
    std::wostringstream info;
    info << viewer.name << L"\n" << viewer.path << L"\n\n";
    if (!meta.modified.empty())
        info << L"Modified\t" << meta.modified << L"\n";
    const double megapixels = double(meta.stored.width) * meta.stored.height / 1'000'000;
    info << L"Size on disk\t" << fileSizeLabel(meta.fileBytes) << L"\n"
         << L"Format\t" << meta.format << L"\n"
         << L"Stored pixels\t" << meta.stored.width << L" × " << meta.stored.height << L" (";
    if (megapixels < 0.01)
        info << L"<0.01";
    else
        info << std::fixed << std::setprecision(2) << megapixels;
    info << L" MP)\n";
    if (meta.oriented != meta.stored)
        info << L"Oriented image\t" << meta.oriented.width << L" × " << meta.oriented.height << L"\n";
    const auto divisor = std::gcd(meta.oriented.width, meta.oriented.height);
    info << L"Aspect ratio\t" << meta.oriented.width / divisor << L":" << meta.oriented.height / divisor << L"\n";
    if (viewer.image.size != meta.oriented)
        info << L"Screen preview\t" << viewer.image.size.width << L" × " << viewer.image.size.height << L"\n";
    const std::pair<const wchar_t*, const std::wstring&> cameraFields[]{
        {L"Camera make", meta.make}, {L"Camera model", meta.model}, {L"Capture date", meta.captured},
        {L"Exposure", meta.exposure}, {L"ISO", meta.iso}, {L"Orientation", meta.orientation}
    };
    bool firstCameraField = true;
    for (const auto& [label, value] : cameraFields) {
        if (value.find_first_not_of(L" \t\r\n") == std::wstring::npos)
            continue;
        if (firstCameraField) {
            info << L"\n";
            firstCameraField = false;
        }
        info << label << L"\t" << value << L"\n";
    }
    MessageBoxW(window, info.str().c_str(), L"File Info", MB_OK);
}

void fileCommand(HWND window, const Viewer& viewer, UINT command)
{
    if (command == fileInfo) {
        fileInformation(window, viewer);
        return;
    }
    if (GetFileAttributesW(ioPath(viewer.path).c_str()) == INVALID_FILE_ATTRIBUTES) {
        report(window, L"The file could not be found. It may have moved or been deleted.");
        return;
    }
    if (command == openWith) {
        const OPENASINFO info{viewer.path.c_str(), nullptr, OAIF_EXEC};
        const HRESULT result = SHOpenWithDialog(window, &info);
        if (FAILED(result) && result != HRESULT_FROM_WIN32(ERROR_CANCELLED) && result != E_ABORT)
            report(window, L"Windows could not open the app picker.");
    } else if (command == reveal) {
        PIDLIST_ABSOLUTE item{};
        HRESULT result = SHParseDisplayName(viewer.path.c_str(), nullptr, &item, 0, nullptr);
        const std::unique_ptr<ITEMIDLIST, decltype(&CoTaskMemFree)> owner(item, CoTaskMemFree);
        if (SUCCEEDED(result))
            result = SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
        if (FAILED(result))
            report(window, L"Windows could not select the file in File Explorer.");
    }
}

bool contextMenu(HWND window, const Viewer& viewer, LPARAM parameter)
{
    POINT point{GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)};
    if (point.x == -1 && point.y == -1) {
        RECT area{};
        GetClientRect(window, &area);
        point = {(area.right - area.left) / 2, (area.bottom - area.top) / 2};
        ClientToScreen(window, &point);
    } else {
        POINT client = point;
        RECT area{};
        ScreenToClient(window, &client);
        GetClientRect(window, &area);
        if (!PtInRect(&area, client))
            return false;
    }
    HMENU menu = CreatePopupMenu();
    if (!menu)
        return true;
    AppendMenuW(menu, MF_STRING, openWith, L"&Open with");
    AppendMenuW(menu, MF_STRING, reveal, L"Show in File &Explorer");
    AppendMenuW(menu, MF_STRING, fileInfo, L"Show File &Info");
    const UINT selected = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                          point.x, point.y, window, nullptr);
    DestroyMenu(menu);
    if (selected)
        fileCommand(window, viewer, selected);
    return true;
}

void paintMatte(HDC dc, const RECT& area)
{
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, RGB(matte, matte, matte));
    FillRect(dc, &area, brush);
}

void paintImage(HDC dc, const RECT& visible, const Image& image)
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
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, visible.left, visible.top, visible.right - visible.left, visible.bottom - visible.top,
                  0, 0, int(image.size.width), int(image.size.height),
                  image.pixels.data(), reinterpret_cast<const BITMAPINFO*>(&bitmap), DIB_RGB_COLORS, SRCCOPY);
}

void paintClient(HWND window, HDC dc, const RECT& dirty, const Viewer& viewer)
{
    if (IsRectEmpty(&dirty))
        return;
    const auto& image = viewer.image;
    RECT area{};
    GetClientRect(window, &area);
    RECT covered{};
    const RECT visible = viewer.view.imageRect(area, image.metadata.oriented);
    if (image.pixels.empty() || !IntersectRect(&covered, &dirty, &visible)) {
        paintMatte(dc, dirty);
        return;
    }

    const bool hasMatte = !EqualRect(&covered, &dirty);
    const auto paintBytes = 4ull * (dirty.right - dirty.left) * (dirty.bottom - dirty.top);
    SetICMMode(dc, ICM_ON);
    if (hasMatte && viewer.bufferedPainting && paintBytes <= maxPaintBufferBytes) {
        HDC bufferDc{};
        if (const auto buffer = BeginBufferedPaint(dc, &dirty, BPBF_COMPATIBLEBITMAP, nullptr, &bufferDc)) {
            SetICMMode(bufferDc, ICM_ON);
            paintMatte(bufferDc, dirty);
            paintImage(bufferDc, visible, image);
            if (SUCCEEDED(EndBufferedPaint(buffer, TRUE)))
                return;
        }
    }

    paintImage(dc, visible, image);
    if (hasMatte) {
        const RECT bands[]{{dirty.left, dirty.top, dirty.right, covered.top},
                           {dirty.left, covered.bottom, dirty.right, dirty.bottom},
                           {dirty.left, covered.top, covered.left, covered.bottom},
                           {covered.right, covered.top, dirty.right, covered.bottom}};
        for (const auto& band : bands)
            if (!IsRectEmpty(&band))
                paintMatte(dc, band);
    }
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
    case WM_CREATE:
        viewer->bufferedPainting = SUCCEEDED(BufferedPaintInit());
        break;
    case WM_NCDESTROY:
        if (viewer->bufferedPainting)
            BufferedPaintUnInit();
        break;
    case WM_PAINT: {
        PAINTSTRUCT state{};
        HDC dc = BeginPaint(window, &state);
        paintClient(window, dc, state.rcPaint, *viewer);
        EndPaint(window, &state);
        return 0;
    }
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
        if (!viewer->image.pixels.empty()) {
            RECT client{};
            GetClientRect(window, &client);
            POINT anchor{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(window, &anchor);
            if (PtInRect(&client, anchor)) {
                viewer->view.zoomAt(client, viewer->image.metadata.oriented, anchor,
                                    GET_WHEEL_DELTA_WPARAM(wParam) / double(WHEEL_DELTA));
                InvalidateRect(window, nullptr, FALSE);
            }
        }
        return 0;
    }
    case WM_KEYDOWN: {
        if (viewer->image.pixels.empty())
            break;
        RECT client{};
        GetClientRect(window, &client);
        const POINT center{client.right / 2, client.bottom / 2};
        switch (wParam) {
        case VK_ADD:
        case VK_OEM_PLUS:
            viewer->view.zoomAt(client, viewer->image.metadata.oriented, center, 1);
            break;
        case VK_SUBTRACT:
        case VK_OEM_MINUS:
            viewer->view.zoomAt(client, viewer->image.metadata.oriented, center, -1);
            break;
        case '0':
        case VK_NUMPAD0:
            viewer->view.zoom = 1;
            viewer->view.offsetX = viewer->view.offsetY = 0;
            break;
        default:
            return DefWindowProcW(window, message, wParam, lParam);
        }
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (viewer->image.pixels.empty())
            break;
        RECT client{};
        GetClientRect(window, &client);
        const RECT bounds = viewer->view.imageRect(client, viewer->image.metadata.oriented);
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if ((bounds.right - bounds.left > client.right || bounds.bottom - bounds.top > client.bottom) &&
            PtInRect(&bounds, point)) {
            SetCapture(window);
            viewer->view.dragFrom = point;
            viewer->view.dragging = true;
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (viewer->view.dragging) {
            RECT client{};
            GetClientRect(window, &client);
            const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            viewer->view.offsetX += point.x - viewer->view.dragFrom.x;
            viewer->view.offsetY += point.y - viewer->view.dragFrom.y;
            viewer->view.dragFrom = point;
            viewer->view.clampPan(client, viewer->image.metadata.oriented);
            const RECT moved = viewer->view.imageRect(client, viewer->image.metadata.oriented);
            InvalidateRect(window, &moved, FALSE);
            return 0;
        }
        break;
    case WM_SETCURSOR:
        if (viewer->view.dragging) {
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
        if (viewer->view.dragging) {
            viewer->view.dragging = false;
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        }
        break;
    case WM_SIZE:
        if (!viewer->image.pixels.empty()) {
            RECT client{};
            GetClientRect(window, &client);
            viewer->view.clampPan(client, viewer->image.metadata.oriented);
        }
        break;
    case WM_ENTERSIZEMOVE:
        viewer->sizedByUser = true;
        break;
    case WM_DPICHANGED: {
        const auto& bounds = *reinterpret_cast<RECT*>(lParam);
        SetWindowPos(window, nullptr, bounds.left, bounds.top, bounds.right - bounds.left,
                     bounds.bottom - bounds.top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_THEMECHANGED:
    case WM_SETTINGCHANGE:
        applyCaptionTheme(window);
        [[fallthrough]];
    case WM_DISPLAYCHANGE:
        InvalidateRect(window, nullptr, FALSE);
        break;
    case WM_MOVE:
        if (const auto monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
            monitor != viewer->monitor) {
            viewer->monitor = monitor;
            InvalidateRect(window, nullptr, FALSE);
        }
        break;
    case WM_TIMER:
        if (wParam == loadingTimer) {
            KillTimer(window, loadingTimer);
            showViewer(window, *viewer);
            return 0;
        }
        break;
    case decoded: {
        KillTimer(window, loadingTimer);
        std::optional<Error> error;
        {
            const std::scoped_lock lock(viewer->mutex);
            error = viewer->failure;
            if (viewer->ready) {
                viewer->image = std::move(*viewer->ready);
                viewer->ready.reset();
            }
        }
        if (error) {
            report(window, viewer->name + L"\n\n" + describeError(*error));
            DestroyWindow(window);
        } else {
            if (!viewer->sizedByUser && !IsZoomed(window) && !IsIconic(window))
                sizeForImage(window, viewer->image.metadata.oriented);
            showViewer(window, *viewer);
            InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    }
    case WM_DESTROY:
        KillTimer(window, loadingTimer);
        viewer->cancelled.store(true, std::memory_order_relaxed);
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

BOOL CALLBACK monitorBounds(HMONITOR, HDC, LPRECT rectangle, LPARAM context)
{
    auto& bounds = *reinterpret_cast<Size*>(context);
    bounds.width = std::max(bounds.width, unsigned(rectangle->right - rectangle->left));
    bounds.height = std::max(bounds.height, unsigned(rectangle->bottom - rectangle->top));
    return TRUE;
}

void startDecode(HWND window, Viewer& viewer)
{
    Size bounds{1024, 768};
    EnumDisplayMonitors(nullptr, nullptr, monitorBounds, reinterpret_cast<LPARAM>(&bounds));
    bounds = fit(bounds, {7680, 4320});
    viewer.worker = std::thread([window, &viewer, bounds] {
        std::optional<Image> image;
        std::optional<Error> failure;
        try {
            const DecodeOptions options{bounds, &viewer.cancelled};
            const DecodeSlot slot(options);
            image = decode(viewer.path, options);
            composite(image->pixels, matte);
        } catch (const Failure& error) {
            failure = error.code;
        } catch (const std::bad_alloc&) {
            failure = Error::tooLarge;
        } catch (...) {
            failure = Error::system;
        }
        if (viewer.cancelled.load(std::memory_order_relaxed))
            return;
        {
            const std::scoped_lock lock(viewer.mutex);
            viewer.ready = std::move(image);
            viewer.failure = failure;
        }
        PostMessageW(window, decoded, 0, 0);
    });
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    Apartment apartment(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!apartment.available())
        return 1;
    int count{};
    auto** arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    const std::unique_ptr<wchar_t*, decltype(&LocalFree)> command(arguments, LocalFree);
    if (!arguments || count != 2) {
        report(nullptr, L"Open an image from File Explorer to view it in amora.");
        return 0;
    }
    Viewer viewer;
    try {
        viewer.path = absolutePath(arguments[1]);
    } catch (const Failure& failure) {
        report(nullptr, describeError(failure.code));
        return 1;
    }
    viewer.name = viewer.path.substr(viewer.path.find_last_of(L"\\/") + 1);
    viewer.show = show == SW_HIDE ? SW_SHOWNORMAL : show;

    WNDCLASSEXW type{};
    type.cbSize = sizeof(type);
    type.style = CS_HREDRAW | CS_VREDRAW;
    type.lpfnWndProc = windowProcedure;
    type.hInstance = instance;
    type.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(iconId));
    type.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(iconId), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.lpszClassName = L"amora.Viewer";
    if (!RegisterClassExW(&type))
        return 1;
    POINT cursor{};
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const bool place = GetCursorPos(&cursor) &&
                       GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &monitor);
    HWND window = CreateWindowExW(0, type.lpszClassName, viewer.name.c_str(), windowStyle,
        place ? monitor.rcWork.left + 8 : CW_USEDEFAULT, place ? monitor.rcWork.top + 8 : CW_USEDEFAULT,
        640, 480,
        nullptr, nullptr, instance, &viewer);
    if (!window)
        return 1;
    applyCaptionTheme(window);
    sizeForImage(window, {640, 480});
    if (!SetTimer(window, loadingTimer, 200, nullptr))
        showViewer(window, viewer);
    try {
        startDecode(window, viewer);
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
    viewer.cancelled.store(true, std::memory_order_relaxed);
    viewer.worker.join();
    return int(message.wParam);
}
