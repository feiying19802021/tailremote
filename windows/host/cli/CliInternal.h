#pragma once
#include "Json.h"
#include <optional>
#include <string>

namespace tv::cli {
int fail(const std::string& msg);
std::optional<JsonDoc> fetchStatus();
int emitStatus(const JsonDoc& statusDoc, bool includePeers);
int runStatus();
int runStart();
int runStop();
// Prints the EasyTier section of a status document (shared by `status`, `url` and
// `easytier status`).
void printEasyTierSection(JsonVal status);
} // namespace tv::cli
