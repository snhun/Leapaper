#pragma once
#include <string>
#include <vector>

namespace leapaper {

struct CodecStatus {
    std::wstring name;
    bool installed = false;
    std::wstring storeProductId;
    bool freeViaWinget = true;
};

struct CodecCheckResult {
    std::vector<CodecStatus> codecs;
    bool allInstalled() const {
        for (const auto& c : codecs) if (!c.installed) return false;
        return true;
    }
};

CodecCheckResult CheckVideoCodecs();
void InstallMissingCodecs(const CodecCheckResult& result);

} // namespace leapaper
