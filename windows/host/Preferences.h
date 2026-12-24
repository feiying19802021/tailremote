#pragma once
// Device identity and user preferences previously declared beside the removed
// Tailscale adapter (Tailnet.h).
#include "Json.h"
#include <string>

namespace tv {

std::string deviceName();
std::string deviceType();
bool launchAtLogin();
void ensureDefaultLaunchAtLogin();
std::string resolvedLanguage();
std::string skippedUpdateVersion();
bool saveSettings(JsonVal, std::string* err = nullptr);

} // namespace tv
