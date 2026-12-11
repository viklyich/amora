#include "hdr_view.h"

#include <algorithm>
#include <cwchar>
#include <d2d1_3.h>
#include <d3d11.h>
#include <dxgi1_6.h>

namespace qview {
namespace {

class SurfaceView : public HdrView {
    HWND window_{};
    ComPtr<ID3D11Device> device_;
    ComPtr<ID2D1DeviceContext> context_;
    ComPtr<IDXGISwapChain3> chain_;
    ComPtr<ID2D1Bitmap1> target_;
    std::array<ComPtr<ID2D1Bitmap1>, 4> bitmaps_;
    std::array<const std::uint8_t*, 4> uploaded_{};
    ComPtr<ID2D1SolidColorBrush> matte_;
    float white_{};
    Size size_;

    void resize(Size size)
    {
        if (target_ && size == size_)
            return;
        context_->SetTarget(nullptr);
        target_ = {};
        if (chain_) {
            check(chain_->ResizeBuffers(0, size.width, size.height, DXGI_FORMAT_UNKNOWN, 0), Error::system);
        } else {
            ComPtr<IDXGIDevice1> dxgi;
            ComPtr<IDXGIAdapter> adapter;
            ComPtr<IDXGIFactory2> factory;
            ComPtr<IDXGISwapChain1> chain;
            DXGI_SWAP_CHAIN_DESC1 description{};
            description.Width = size.width;
            description.Height = size.height;
            description.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            description.SampleDesc.Count = 1;
            description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
            description.BufferCount = 2;
            description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            check(device_->QueryInterface(IID_PPV_ARGS(dxgi.put())), Error::system);
            check(dxgi->GetAdapter(adapter.put()), Error::system);
            check(adapter->GetParent(IID_PPV_ARGS(factory.put())), Error::system);
            check(factory->CreateSwapChainForHwnd(device_.get(), window_, &description, nullptr, nullptr, chain.put()),
                  Error::system);
            check(chain->QueryInterface(IID_PPV_ARGS(chain_.put())), Error::system);
            check(chain_->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709), Error::system);
        }
        ComPtr<IDXGISurface> surface;
        const auto properties = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_R16G16B16A16_FLOAT, D2D1_ALPHA_MODE_IGNORE));
        check(chain_->GetBuffer(0, IID_PPV_ARGS(surface.put())), Error::system);
        check(context_->CreateBitmapFromDxgiSurface(surface.get(), &properties, target_.put()), Error::system);
        context_->SetTarget(target_.get());
        size_ = size;
    }

    void upload(const Image* image, std::size_t layer, bool whiteChanged)
    {
        const auto* pixels = image ? image->pixels.data() : nullptr;
        if (pixels == uploaded_[layer] && (!image || image->hdr || !whiteChanged))
            return;
        auto& bitmap = bitmaps_[layer];
        bitmap = {};
        uploaded_[layer] = pixels;
        if (!pixels)
            return;
        const auto properties = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_R16G16B16A16_FLOAT, D2D1_ALPHA_MODE_PREMULTIPLIED));
        std::vector<std::uint16_t> linear;
        if (!image->hdr) {
            std::array<std::uint16_t, 256> srgb{};
            for (unsigned i = 0; i < srgb.size(); ++i)
                srgb[i] = halfFloat(linearSrgb(float(i) / 255) * white_);
            linear.resize(bufferBytes(image->size, 8) / sizeof(std::uint16_t));
            const auto alpha = halfFloat(1);
            for (std::size_t i = 0; i < linear.size(); i += 4) {
                linear[i] = srgb[pixels[i + 2]];
                linear[i + 1] = srgb[pixels[i + 1]];
                linear[i + 2] = srgb[pixels[i]];
                linear[i + 3] = alpha;
            }
            pixels = reinterpret_cast<const std::uint8_t*>(linear.data());
        }
        check(context_->CreateBitmap({image->size.width, image->size.height}, pixels, image->size.width * 8,
                                     &properties, bitmap.put()),
              Error::system);
    }

    void drawLayer(ID2D1Bitmap1* bitmap, const HdrLayer& layer, bool fast, bool detail)
    {
        if (!bitmap)
            return;
        const auto& [left, top, right, bottom] = layer.bounds;
        const auto& clip = layer.clip;
        const auto area = D2D1::RectF(float(left), float(top), float(right), float(bottom));
        context_->PushAxisAlignedClip(
            D2D1::RectF(float(clip.left), float(clip.top), float(clip.right), float(clip.bottom)),
            D2D1_ANTIALIAS_MODE_ALIASED);
        if (detail && !layer.image->opaque)
            context_->FillRectangle(&area, matte_.get());
        context_->DrawBitmap(bitmap, &area, 1,
                             fast ? D2D1_INTERPOLATION_MODE_LINEAR : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        context_->PopAxisAlignedClip();
    }

public:
    explicit SurfaceView(HWND parent)
    {
        constexpr wchar_t name[] = L"amora.Hdr";
        auto* const instance = GetModuleHandleW(nullptr);
        WNDCLASSW type{};
        type.lpfnWndProc = DefWindowProcW;
        type.hInstance = instance;
        type.lpszClassName = name;
        RegisterClassW(&type);
        check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr,
                                0, D3D11_SDK_VERSION, device_.put(), nullptr, nullptr),
              Error::system);
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<ID2D1Factory1> factory;
        ComPtr<ID2D1Device> device;
        check(device_->QueryInterface(IID_PPV_ARGS(dxgi.put())), Error::system);
        check(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.put()), Error::system);
        check(factory->CreateDevice(dxgi.get(), device.put()), Error::system);
        check(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, context_.put()), Error::system);
        context_->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
        check(context_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), matte_.put()), Error::system);
        window_ = CreateWindowExW(0, name, nullptr, WS_CHILD | WS_VISIBLE | WS_DISABLED, 0, 0, 1, 1, parent, nullptr,
                                  instance, nullptr);
        if (!window_)
            throw Failure(Error::system);
    }

    SurfaceView(const SurfaceView&) = delete;
    SurfaceView& operator=(const SurfaceView&) = delete;
    ~SurfaceView() override
    {
        if (window_)
            DestroyWindow(window_);
    }

    void draw(std::span<const HdrLayer, 4> layers, bool fast, float white) override
    {
        RECT client{};
        GetClientRect(GetParent(window_), &client);
        if (IsRectEmpty(&client))
            return;
        SetWindowPos(window_, nullptr, 0, 0, client.right, client.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
        resize({unsigned(client.right), unsigned(client.bottom)});
        const bool whiteChanged = white != white_;
        white_ = white;
        for (std::size_t i = 0; i < layers.size(); ++i)
            upload(layers[i].image, i, whiteChanged);
        context_->BeginDraw();
        const float matte = linearSrgb(26.0f / 255) * white_;
        const auto background = D2D1::ColorF(matte, matte, matte);
        matte_->SetColor(background);
        context_->Clear(background);
        for (std::size_t i = 0; i < layers.size(); ++i)
            drawLayer(bitmaps_[i].get(), layers[i], fast, i % 2 != 0);
        check(context_->EndDraw(), Error::system);
        check(chain_->Present(0, 0), Error::system);
    }
};

}

float peakLuminance(HMONITOR monitor)
{
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))))
        return scRgbWhite;
    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(a, adapter.put())))
            return scRgbWhite;
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            ComPtr<IDXGIOutput6> details;
            DXGI_OUTPUT_DESC1 description{};
            if (FAILED(adapter->EnumOutputs(o, output.put())))
                break;
            if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(details.put()))) &&
                SUCCEEDED(details->GetDesc1(&description)) && description.Monitor == monitor)
                return description.MaxLuminance;
        }
    }
}

DisplayRange displayRange(HMONITOR monitor)
{
    MONITORINFOEXW name{};
    name.cbSize = sizeof(name);
    UINT32 pathCount{}, modeCount{};
    if (!GetMonitorInfoW(monitor, &name) ||
        GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
        return {};
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) !=
        ERROR_SUCCESS)
        return {};
    paths.resize(pathCount);
    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{
            {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), path.sourceInfo.adapterId, path.sourceInfo.id},
            {}};
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            std::wcscmp(source.viewGdiDeviceName, name.szDevice) != 0)
            continue;
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color{{DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(color),
                                                     path.targetInfo.adapterId, path.targetInfo.id},
                                                    {},
                                                    {},
                                                    {}};
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{{DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof(white),
                                             path.targetInfo.adapterId, path.targetInfo.id},
                                            {}};
        if (DisplayConfigGetDeviceInfo(&color.header) != ERROR_SUCCESS || !color.advancedColorEnabled ||
            color.wideColorEnforced || DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS)
            return {};
        return {true, float(white.SDRWhiteLevel) * scRgbWhite / 1000};
    }
    return {};
}

std::unique_ptr<HdrView> createHdrView(HWND parent)
{
    return std::make_unique<SurfaceView>(parent);
}

}
