#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_CONFIG_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_CONFIG_H_

#include <cstdint>
#include <string>
#include <unordered_map>

namespace aetherinternal::artemis::runtime {

struct ArtemisConfig {
  uint32_t width = 1280;
  uint32_t height = 720;
  bool resizable = true;
  bool fixed_aspect_ratio = true;
  bool sidecut = false;
  std::string charset = "UTF-8";
  std::string boot = "system/first.iet";
  // Android Artemis does not invent a "savedata" child directory when
  // SAVEPATH is absent. SaveDataPath itself is the save directory.
  std::string save_path;
  std::unordered_map<std::string, std::string> values;

  static bool Parse(const std::string& source, const std::string& platform,
                    ArtemisConfig* output, std::string* error = nullptr);
};

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_CONFIG_H_
