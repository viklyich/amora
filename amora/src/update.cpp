#include "update.h"

#include "windows_codec.h"
#include <algorithm>
#include <type_traits>
#include <winhttp.h>

namespace qview {
namespace {

constexpr wchar_t settings[] = L"Software\\amora\\Viewer\\Updates";
constexpr std::uint64_t week = 7ull * 24 * 60 * 60 * 10'000'000;

std::wstring readText(const wchar_t* name)
{
    std::array<wchar_t, 32> text{};
    DWORD bytes = sizeof(text);
    return RegGetValueW(HKEY_CURRENT_USER, settings, name, RRF_RT_REG_SZ, nullptr, text.data(), &bytes) == ERROR_SUCCESS
               ? text.data()
               : std::wstring();
}

template<class Number>
Number readNumber(const wchar_t* name)
{
    Number value{};
    DWORD bytes = sizeof(value);
    RegGetValueW(HKEY_CURRENT_USER, settings, name, sizeof(value) == 8 ? RRF_RT_REG_QWORD : RRF_RT_REG_DWORD, nullptr,
                 &value, &bytes);
    return value;
}

void writeText(const wchar_t* name, const std::wstring& text)
{
    RegSetKeyValueW(HKEY_CURRENT_USER, settings, name, REG_SZ, text.c_str(),
                    DWORD((text.size() + 1) * sizeof(wchar_t)));
}

bool enabled()
{
    return readNumber<DWORD>(L"Enabled") == 1;
}

struct InternetDeleter {
    using pointer = HINTERNET;
    void operator()(HINTERNET handle) const { WinHttpCloseHandle(handle); }
};
using Internet = std::unique_ptr<std::remove_pointer_t<HINTERNET>, InternetDeleter>;

class ReleaseRequest : public UpdateCheck {
    Handle closed_{CreateEventW(nullptr, TRUE, TRUE, nullptr)};
    Internet session_;
    Internet connection_;
    Internet request_;

    void readLocation(HINTERNET request)
    {
        std::array<wchar_t, 256> location{};
        DWORD bytes = sizeof(location);
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, location.data(), &bytes,
                                 WINHTTP_NO_HEADER_INDEX))
            return;
        const std::wstring_view address(location.data());
        const auto tag = address.substr(address.find_last_of(L'/') + 1);
        if (const auto version = parseVersion(tag))
            writeText(L"Latest", std::to_wstring((*version)[0]) + L"." + std::to_wstring((*version)[1]) + L"." +
                                     std::to_wstring((*version)[2]));
    }

    static void CALLBACK onStatus(HINTERNET request, DWORD_PTR context, DWORD status, void*, DWORD)
    {
        auto* self = reinterpret_cast<ReleaseRequest*>(context);
        if (!self)
            return;
        if (status == WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE)
            WinHttpReceiveResponse(request, nullptr);
        else if (status == WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE)
            self->readLocation(request);
        else if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING)
            SetEvent(self->closed_.get());
    }

public:
    ReleaseRequest()
        : session_(WinHttpOpen(L"amora", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC))
    {
        const std::wstring_view page(releasePage);
        constexpr std::wstring_view scheme(L"https://");
        const auto path = page.find(L'/', scheme.size());
        const std::wstring host(page.substr(scheme.size(), path - scheme.size()));
        if (session_)
            connection_.reset(WinHttpConnect(session_.get(), host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0));
        if (connection_)
            request_.reset(WinHttpOpenRequest(connection_.get(), L"HEAD", std::wstring(page.substr(path)).c_str(),
                                              nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                              WINHTTP_FLAG_SECURE));
        DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!request_ ||
            !WinHttpSetOption(request_.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects)) ||
            WinHttpSetStatusCallback(request_.get(), onStatus,
                                     WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
                                     0) == WINHTTP_INVALID_STATUS_CALLBACK)
            return;
        auto context = reinterpret_cast<DWORD_PTR>(this);
        if (!WinHttpSetOption(request_.get(), WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)))
            return;
        ResetEvent(closed_.get());
        WinHttpSendRequest(request_.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, context);
    }

    ReleaseRequest(const ReleaseRequest&) = delete;
    ReleaseRequest& operator=(const ReleaseRequest&) = delete;
    ~ReleaseRequest() override
    {
        request_.reset();
        WaitForSingleObject(closed_.get(), INFINITE);
    }
};

}

std::optional<Version> parseVersion(std::wstring_view text)
{
    if (text.starts_with(L'v'))
        text.remove_prefix(1);
    Version version{};
    for (std::size_t part = 0; part < version.size(); ++part) {
        const auto end = part + 1 < version.size() ? text.find(L'.') : text.size();
        const auto digits = text.substr(0, end);
        if (end == std::wstring_view::npos || digits.empty() || digits.size() > 4)
            return {};
        for (const wchar_t digit : digits) {
            if (digit < L'0' || digit > L'9')
                return {};
            version[part] = version[part] * 10 + unsigned(digit - L'0');
        }
        text.remove_prefix(std::min(end + 1, text.size()));
    }
    return version;
}

std::optional<std::wstring> takeUpdateOffer()
{
    auto latest = readText(L"Latest");
    const auto version = parseVersion(latest);
    if (!enabled() || !version || version <= parseVersion(AMORA_VERSION) || latest == readText(L"Offered"))
        return {};
    writeText(L"Offered", latest);
    return latest;
}

std::unique_ptr<UpdateCheck> checkForUpdate()
{
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const std::uint64_t time = std::uint64_t(now.dwHighDateTime) << 32 | now.dwLowDateTime;
    const auto checked = readNumber<std::uint64_t>(L"Checked");
    if (!enabled() || (checked <= time && time - checked < week))
        return {};
    RegSetKeyValueW(HKEY_CURRENT_USER, settings, L"Checked", REG_QWORD, &time, sizeof(time));
    return std::make_unique<ReleaseRequest>();
}

}
