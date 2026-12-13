#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// a string prepared for fuzzy matching, create with Fuzzy::createFuzzableStrings
struct SFuzzable {
    // offsets, so moving the string doesn't invalidate them
    struct SRange {
        uint32_t begin = 0, length = 0;
        uint64_t charMask = 0;
    };

    std::string_view view(const SRange& range) const {
        return std::string_view{str}.substr(range.begin, range.length);
    }

    std::string         str;
    SRange              trimmed;
    std::vector<SRange> tokens;
};
