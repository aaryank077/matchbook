// Command-line helpers shared by itch_features and itch_replay --predict.
#pragma once

#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>
#include <unordered_set>

#include "features/features.hpp"

namespace features {

inline std::unordered_set<std::string> split_symbols(const char* list) {
    std::unordered_set<std::string> out;
    std::stringstream ss(list);
    for (std::string s; std::getline(ss, s, ',');)
        if (!s.empty()) out.insert(s);
    return out;
}

// "HH:MM" to nanoseconds since midnight.
inline bool parse_time(const char* s, uint64_t& ns) {
    unsigned h, m;
    char extra;
    if (std::sscanf(s, "%2u:%2u%c", &h, &m, &extra) != 2 || h > 24 || m > 59) return false;
    ns = (h * 3600ull + m * 60ull) * kSecond;
    return true;
}

}  // namespace features
