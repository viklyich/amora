#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace qview {

using Version = std::array<unsigned, 3>;

class UpdateCheck {
public:
    UpdateCheck() = default;
    UpdateCheck(const UpdateCheck&) = delete;
    UpdateCheck& operator=(const UpdateCheck&) = delete;
    virtual ~UpdateCheck() = default;
};

constexpr wchar_t releasePage[] = L"https://github.com/viklyich/amora/releases/latest";

std::optional<Version> parseVersion(std::wstring_view text);
std::optional<std::wstring> takeUpdateOffer();
std::unique_ptr<UpdateCheck> checkForUpdate();

}
