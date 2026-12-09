#include "ArtemisConfig.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <string_view>

namespace aetherinternal::artemis::runtime {
namespace {

std::string Trim(std::string_view value) {
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
    value.remove_prefix(1);
  }
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
    value.remove_suffix(1);
  }
  return std::string(value);
}

std::string Upper(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::toupper(c));
  });
  return value;
}

uint32_t ParseDimension(const std::unordered_map<std::string, std::string>& values,
                        const char* name, uint32_t fallback) {
  const auto found = values.find(name);
  if (found == values.end()) return fallback;
  char* end = nullptr;
  const unsigned long value = std::strtoul(found->second.c_str(), &end, 10);
  if (end == found->second.c_str() || *end != '\0' || value == 0 ||
      value > std::numeric_limits<uint32_t>::max()) {
    return fallback;
  }
  return static_cast<uint32_t>(value);
}

bool ParseFlag(const std::unordered_map<std::string, std::string>& values,
               const char* name, bool fallback) {
  const auto found = values.find(name);
  if (found == values.end()) return fallback;
  return found->second != "0" && Upper(found->second) != "FALSE";
}

std::unordered_map<std::string, std::string> ParseSectionValues(
    const std::string& source, const std::string& requested) {
  std::unordered_map<std::string, std::string> values;
  std::string section;
  std::istringstream input(source);
  std::string line;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::string trimmed = Trim(line);
    if (trimmed.empty() || trimmed.front() == ';' ||
        trimmed.front() == '#') {
      continue;
    }
    if (trimmed.front() == '[' && trimmed.back() == ']') {
      section =
          Upper(Trim(std::string_view(trimmed).substr(1, trimmed.size() - 2u)));
      continue;
    }
    if (section != requested) continue;
    const size_t equals = trimmed.find('=');
    if (equals == std::string::npos) continue;
    const std::string key =
        Upper(Trim(std::string_view(trimmed).substr(0, equals)));
    std::string value =
        Trim(std::string_view(trimmed).substr(equals + 1u));
    const size_t comment = value.find(';');
    if (comment != std::string::npos) {
      value = Trim(std::string_view(value).substr(0, comment));
    }
    values[key] = value;
  }
  return values;
}

}  // namespace

bool ArtemisConfig::Parse(const std::string& source, const std::string& platform,
                          ArtemisConfig* output, std::string* error) {
  if (error != nullptr) error->clear();
  if (output == nullptr) {
    if (error != nullptr) *error = "Artemis config output is null";
    return false;
  }
  *output = {};
  const std::string requested = Upper(platform.empty() ? "WINDOWS" : platform);
  output->values = ParseSectionValues(source, requested);
  if (output->values.empty()) {
    // AetherKiri can open Artemis packages built for a different host OS.
    // Mobile distributions commonly retain only [ANDROID] even when opened
    // on desktop. Prefer the requested platform, then choose the first real
    // package section instead of silently rendering with the 1280x720
    // defaults.
    static constexpr std::array<const char*, 6> kFallbackPlatforms = {
        "WINDOWS", "ANDROID", "IOS", "SWITCH", "PS4", "VITA"};
    for (const char* fallback : kFallbackPlatforms) {
      if (requested == fallback) continue;
      output->values = ParseSectionValues(source, fallback);
      if (!output->values.empty()) break;
    }
  }
  output->width = ParseDimension(output->values, "WIDTH", output->width);
  output->height = ParseDimension(output->values, "HEIGHT", output->height);
  output->resizable = ParseFlag(output->values, "RESIZABLE", output->resizable);
  output->fixed_aspect_ratio =
      ParseFlag(output->values, "FIXED_ASPECT_RATIO", output->fixed_aspect_ratio);
  output->sidecut = ParseFlag(output->values, "SIDECUT", output->sidecut);
  if (const auto found = output->values.find("CHARSET"); found != output->values.end()) {
    output->charset = found->second;
  }
  if (const auto found = output->values.find("BOOT"); found != output->values.end()) {
    output->boot = found->second;
  }
  if (const auto found = output->values.find("SAVEPATH"); found != output->values.end()) {
    output->save_path = found->second;
  }
  if (output->boot.empty()) {
    if (error != nullptr) *error = "Artemis config has an empty BOOT entry";
    return false;
  }
  return true;
}

}  // namespace aetherinternal::artemis::runtime
