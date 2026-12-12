#pragma once
#include <cstdint>

namespace pc {
constexpr uint8_t kPageGeneral = 23, kPagePlugins = 24;

void installNativeSettings();
void installSettingsPages();
}
