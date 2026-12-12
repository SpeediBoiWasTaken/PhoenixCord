#pragma once
#include <cstring>
#include <string_view>

namespace pc {
inline constexpr char kDeletedMarker[] = "\xE2\xA0\x80";
inline constexpr size_t kDeletedMarkerLen = sizeof(kDeletedMarker) - 1;

inline bool hasDeletedMarker(std::string_view text) {
    std::string_view m(kDeletedMarker, kDeletedMarkerLen);
    for (size_t p = text.find(m); p != std::string_view::npos; p = text.find(m, p + 1))
        if (p != 0 && text[p - 1] != '\n') return true;
    return false;
}

inline bool isEditedLine(std::string_view line) {
    return line.substr(0, kDeletedMarkerLen) == std::string_view(kDeletedMarker, kDeletedMarkerLen);
}

void installRedText();
bool toggleRedHighlight();
}
