#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_VIDEO_ENGINE_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_VIDEO_ENGINE_H_

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "ArtemisVfs.h"
#include "ImageDecoder.h"
#include "LuaRuntime.h"

namespace aetherinternal::artemis::runtime {

struct ArtemisVideoFrameUpdate {
  std::string id;
  std::shared_ptr<RgbaImage> image;
  bool fullscreen = false;
};

struct ArtemisVideoFinish {
  std::string id;
  bool fullscreen = false;
};

class ArtemisVideoEngine final {
 public:
  explicit ArtemisVideoEngine(storage::ArtemisVfs* vfs);
  ~ArtemisVideoEngine();

  ArtemisVideoEngine(const ArtemisVideoEngine&) = delete;
  ArtemisVideoEngine& operator=(const ArtemisVideoEngine&) = delete;

  bool Play(const script::RuntimeTag& tag, std::string* error = nullptr);
  void Update(uint32_t delta_ms);
  void Pause();
  void Resume();
  void SetVolume(double volume);
  void Clear();
  void StopTree(const std::string& id);
  void RenameTree(const std::string& id, const std::string& to);
  bool IsPlaying(const std::string& id) const;
  bool HasFullscreenVideo() const;
  bool FullscreenVideoSkippable() const;
  void SkipFullscreenVideo();
  std::vector<ArtemisVideoFrameUpdate> DrainFrameUpdates();
  std::vector<ArtemisVideoFinish> DrainFinishedVideos();

 private:
  class Backend;
  std::unique_ptr<Backend> backend_;
};

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_VIDEO_ENGINE_H_
