#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_AUDIO_ENGINE_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_AUDIO_ENGINE_H_

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "ArtemisScriptEngine.h"

namespace aetherinternal::artemis::runtime {

struct ArtemisSoundInfo {
  std::string id;
  std::string file;
  std::string current_file;
  std::string loop_file;
  double gain = 0;
  double target_gain = 0;
  // Native CSoundManager multiplies the source gain by the manager-wide
  // s.bgmvol/s.sevol value and, for effects, s.segain.<id>.
  double output_gain = 0;
  double pan = 0;
  double target_pan = 0;
  uint64_t start_time_ms = 0;
  bool playing = false;
  bool loop = false;
  bool stopping = false;
  bool fading = false;
  bool panning = false;
};

// Artemis' native splay/seplay family implemented as streaming OpenAL voices.
// Ogg/Vorbis data is decoded directly from VFS streams, including encrypted PF8
// entries, so long BGM and voice files do not need to be unpacked or buffered in
// full. Split `_a.ogg`/`_b.ogg` BGM is decoded as one gapless intro-plus-loop
// stream. PCM WAV is supported for compatibility with desktop packages.
class ArtemisAudioEngine {
 public:
  explicit ArtemisAudioEngine(storage::ArtemisVfs* vfs);
  ~ArtemisAudioEngine();

  ArtemisAudioEngine(const ArtemisAudioEngine&) = delete;
  ArtemisAudioEngine& operator=(const ArtemisAudioEngine&) = delete;

  bool Handles(const std::string& command) const;
  bool Execute(const RuntimeTag& tag, std::string* error);
  void Update(uint32_t delta_ms);
  void Pause();
  void Resume();
  void SetSystemVolumes(double bgm_volume, double effect_volume);
  void SetEffectSystemGain(const std::string& id, double gain);
  void ResetSystemVolumes();
  // CArtemis::SetAvoid mutes both native sound managers without stopping
  // their playback clocks. Keep the logical voices alive and only suppress
  // their OpenAL gain while the emergency-avoid surface is active.
  void SetMuted(bool muted);
  void Clear();

  std::vector<std::string> DrainFinishedSounds();
  std::vector<ArtemisSoundInfo> GetSoundInfo(
      const std::string& requested_id = {}) const;

 private:
  class Backend;
  std::unique_ptr<Backend> backend_;
};

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_AUDIO_ENGINE_H_
