#pragma once
#include <string>

namespace leapaper {

bool IsChineseUi(const std::wstring& langPref);
const wchar_t* Tr(const char* key, const std::wstring& langPref);

} // namespace leapaper
