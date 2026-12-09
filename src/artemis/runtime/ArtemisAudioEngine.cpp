#include "ArtemisAudioEngine.h"

#include "OpenALDeviceFollower.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <climits>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <unordered_map>
#include <utility>

#if defined(__ANDROID__)
#include <android/log.h>
#define AETHER_AUDIO_DIAG(message) \
  __android_log_print(ANDROID_LOG_INFO, "AetherArtemisDiag", "%s", message)
#else
#define AETHER_AUDIO_DIAG(message) ((void)0)
#endif

#include <AL/al.h>
#include <AL/alc.h>

#include <vorbis/vorbisfile.h>

namespace aetherinternal::artemis::runtime {
namespace {

std::string Lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

const Value* Attribute(const RuntimeTag& tag, const char* name) {
  const auto found = tag.attributes.find(name);
  return found != tag.attributes.end() ? &found->second : nullptr;
}

std::string StringAttribute(const RuntimeTag& tag, const char* name,
                            const std::string& fallback = {}) {
  const Value* value = Attribute(tag, name);
  return value != nullptr ? value->ToString() : fallback;
}

double NumberAttribute(const RuntimeTag& tag, const char* name,
                       double fallback = 0) {
  const Value* value = Attribute(tag, name);
  return value != nullptr ? value->ToNumber() : fallback;
}

bool BooleanAttribute(const RuntimeTag& tag, const char* name, bool fallback) {
  const Value* value = Attribute(tag, name);
  return value != nullptr ? value->ToBoolean() : fallback;
}

uint16_t ReadLe16(const uint8_t* data) {
  return static_cast<uint16_t>(data[0]) |
         static_cast<uint16_t>(data[1] << 8u);
}

uint32_t ReadLe32(const uint8_t* data) {
  return static_cast<uint32_t>(data[0]) |
         (static_cast<uint32_t>(data[1]) << 8u) |
         (static_cast<uint32_t>(data[2]) << 16u) |
         (static_cast<uint32_t>(data[3]) << 24u);
}

uint64_t NowMilliseconds() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

bool AudioTraceEnabled() {
  static const bool enabled = [] {
    const char* value = std::getenv("AETHERKIRI_AUDIO_TRACE");
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
  }();
  return enabled;
}

bool IsCharacterVoicePath(const std::string& path) {
  const std::string normalized = Lower(path);
  return normalized.rfind(":vo/", 0) == 0 ||
         normalized.find("/vo/") != std::string::npos;
}

void TraceAudio(const char* operation, const std::string& id,
                const std::string& file, double gain, double target_gain,
                double duration) {
  if (!AudioTraceEnabled()) return;
  std::fprintf(stderr,
               "[AetherAudio] %s id=%s effect=%s gain=%.0f target=%.0f "
               "duration_ms=%.0f file=%s\n",
               operation, id.c_str(), id == "bgm" ? "bgm" : "voice", gain,
               target_gain, duration, file.c_str());
}

void TraceAudioSystemVolume(const char* bus, const std::string& id,
                            double gain) {
  if (!AudioTraceEnabled()) return;
  std::fprintf(stderr, "[AetherAudio] system-volume bus=%s id=%s gain=%.0f\n",
               bus, id.c_str(), gain);
}

}  // namespace

class ArtemisAudioEngine::Backend {
 public:
  explicit Backend(storage::ArtemisVfs* vfs) : vfs_(vfs) {
    AETHER_AUDIO_DIAG("Audio Backend before alcGetCurrentContext");
    previous_context_ = alcGetCurrentContext();
    AETHER_AUDIO_DIAG("Audio Backend before alcOpenDevice");
    device_ = alcOpenDevice(nullptr);
    AETHER_AUDIO_DIAG("Audio Backend after alcOpenDevice");
    if (device_ != nullptr) context_ = alcCreateContext(device_, nullptr);
    AETHER_AUDIO_DIAG("Audio Backend after alcCreateContext");
    if (context_ != nullptr && alcMakeContextCurrent(context_) == ALC_TRUE) {
      available_ = true;
      aether_openal_track_device(device_);
      alDistanceModel(AL_NONE);
      LoadLifecycleExtensions();
    }
  }

  ~Backend() {
    Clear();
    if (context_ != nullptr) {
      alcMakeContextCurrent(previous_context_);
      alcDestroyContext(context_);
    }
    if (device_ != nullptr) {
      aether_openal_untrack_device(device_);
      alcCloseDevice(device_);
    }
  }

  bool Handles(const std::string& source) const {
    const std::string command = Lower(source);
    return command == "splay" || command == "sxfade" ||
           command == "sstop" || command == "sfade" ||
           command == "sfadein" || command == "sfadeout" ||
           command == "span" || command == "seplay" ||
           command == "sestop" || command == "sefade" ||
           command == "sefadein" || command == "sefadeout" ||
           command == "sepan" ||
           command == "voice" || command == "/voice";
  }

  bool Execute(const RuntimeTag& tag, std::string* error) {
    if (error != nullptr) error->clear();
    const std::string command = Lower(tag.name);
    if (command == "splay") return Play("bgm", tag, false, error);
    if (command == "sxfade") return CrossFade(tag, error);
    if (command == "seplay") {
      return Play(StringAttribute(tag, "id", "0"), tag, true, error);
    }
    if (command == "voice") {
      // CommandVoice delegates to CommandSeplay and additionally records the
      // paired inline tag for backlog reconstruction.
      return Play(StringAttribute(tag, "id", "0"), tag, true, error);
    }
    if (command == "/voice") return true;
    if (command == "sstop") {
      Stop("bgm", NumberAttribute(tag, "time"));
      return true;
    }
    if (command == "sestop") {
      Stop(StringAttribute(tag, "id", "0"), NumberAttribute(tag, "time"));
      return true;
    }
    if (command == "sfade" || command == "sfadein") {
      Fade("bgm", NumberAttribute(tag, "gain", 1000),
           NumberAttribute(tag, "time"), false);
      return true;
    }
    if (command == "sfadeout") {
      Fade("bgm", 0, NumberAttribute(tag, "time"), true);
      return true;
    }
    if (command == "span") {
      Pan("bgm", NumberAttribute(tag, "pan"),
          NumberAttribute(tag, "time"));
      return true;
    }
    if (command == "sefade" || command == "sefadein" ||
        command == "sefadeout") {
      const double fallback = command == "sefadeout" ? 0 : 1000;
      Fade(StringAttribute(tag, "id", "0"),
           NumberAttribute(tag, "gain", fallback),
           NumberAttribute(tag, "time"), command == "sefadeout");
      return true;
    }
    if (command == "sepan") {
      Pan(StringAttribute(tag, "id", "0"), NumberAttribute(tag, "pan"),
          NumberAttribute(tag, "time"));
      return true;
    }
    return false;
  }

  void Update(uint32_t delta_ms) {
    Activate();
    if (!host_suspended_) aether_openal_poll_device(device_);
    for (auto iterator = sounds_.begin(); iterator != sounds_.end();) {
      Sound& sound = *iterator->second;
      UpdateInterpolation(&sound, delta_ms);
      bool naturally_finished = false;
      if (sound.stop_now) {
        ReleaseSound(&sound);
      } else if (available_ && sound.source != 0) {
        naturally_finished = !UpdateStream(&sound);
      } else if (!sound.loop) {
        if (delta_ms >= sound.logical_remaining_ms) {
          sound.logical_remaining_ms = 0;
          naturally_finished = true;
        } else {
          sound.logical_remaining_ms -= delta_ms;
        }
      }

      if (sound.stop_now || naturally_finished) {
        if (naturally_finished && sound.notify_finish &&
            sound.id.find("#xfade") == std::string::npos) {
          finished_.push_back(sound.id);
        }
        ReleaseSound(&sound);
        iterator = sounds_.erase(iterator);
      } else {
        ++iterator;
      }
    }
  }

  void Pause() {
    if (paused_) return;
    paused_ = true;
    Activate();
    if (!available_) return;
    for (auto& item : sounds_) {
      if (item.second->source != 0) alSourcePause(item.second->source);
    }
    // On iOS, pausing the logical sources is insufficient: the shared
    // AVAudioSession tears down OpenAL Soft's RemoteIO unit in the background.
    // Stop the actual device and detach its context before that happens.
    if (device_pause_ != nullptr && device_resume_ != nullptr) {
      device_pause_(device_);
      used_device_pause_ = true;
    } else if (context_ != nullptr) {
      alcSuspendContext(context_);
      used_device_pause_ = false;
    }
    alcMakeContextCurrent(nullptr);
    host_suspended_ = true;
  }

  void Resume() {
    if (!paused_ && !host_suspended_) return;
    paused_ = false;
    if (!available_) return;
    if (host_suspended_) {
      // The public host has reactivated AVAudioSession before entering here.
      // Reopening preserves sources, queued buffers, and playback offsets while
      // rebuilding the CoreAudio output unit invalidated by suspension.
      if (reopen_device_ != nullptr) {
        reopen_device_(device_, nullptr, nullptr);
      }
      if (context_ != nullptr) {
        alcMakeContextCurrent(context_);
        if (used_device_pause_ && device_resume_ != nullptr) {
          device_resume_(device_);
        } else {
          alcProcessContext(context_);
        }
      }
      host_suspended_ = false;
      used_device_pause_ = false;
    } else {
      Activate();
    }
    for (auto& item : sounds_) {
      if (item.second->source == 0) continue;
      ALint queued = 0;
      alGetSourcei(item.second->source, AL_BUFFERS_QUEUED, &queued);
      if (queued > 0) alSourcePlay(item.second->source);
    }
  }

  void SetMuted(bool muted) {
    if (muted_ == muted) return;
    muted_ = muted;
    Activate();
    for (auto& item : sounds_) ApplyProperties(item.second.get());
  }

  void SetSystemVolumes(double bgm_volume, double effect_volume) {
    bgm_volume = std::clamp(bgm_volume, 0.0, 1000.0);
    effect_volume = std::clamp(effect_volume, 0.0, 1000.0);
    if (bgm_volume_ == bgm_volume && effect_volume_ == effect_volume) return;
    if (bgm_volume_ != bgm_volume) {
      bgm_volume_ = bgm_volume;
      TraceAudioSystemVolume("bgm", {}, bgm_volume_);
    }
    if (effect_volume_ != effect_volume) {
      effect_volume_ = effect_volume;
      TraceAudioSystemVolume("se", {}, effect_volume_);
    }
    Activate();
    for (auto& item : sounds_) ApplyProperties(item.second.get());
  }

  void SetEffectSystemGain(const std::string& id, double gain) {
    if (id.empty() || gain < 0.0) return;
    gain = std::clamp(gain, 0.0, 1000.0);
    const auto current = effect_system_gains_.find(id);
    if (current != effect_system_gains_.end() && current->second == gain) {
      return;
    }
    effect_system_gains_.insert_or_assign(id, gain);
    TraceAudioSystemVolume("segain", id, gain);
    Activate();
    const auto sound = sounds_.find(id);
    if (sound != sounds_.end() && sound->second->effect) {
      ApplyProperties(sound->second.get());
    }
  }

  void ResetSystemVolumes() {
    bgm_volume_ = 1000.0;
    effect_volume_ = 1000.0;
    effect_system_gains_.clear();
    Activate();
    for (auto& item : sounds_) ApplyProperties(item.second.get());
  }

  void Clear() {
    Activate();
    for (auto& item : sounds_) ReleaseSound(item.second.get());
    sounds_.clear();
    finished_.clear();
  }

  std::vector<std::string> DrainFinishedSounds() {
    std::vector<std::string> result;
    result.swap(finished_);
    return result;
  }

  std::vector<ArtemisSoundInfo> GetSoundInfo(
      const std::string& requested_id) const {
    std::vector<ArtemisSoundInfo> result;
    for (const auto& item : sounds_) {
      const Sound& sound = *item.second;
      if (!requested_id.empty() && sound.id != requested_id) continue;
      if (sound.id.find("#xfade") != std::string::npos) continue;
      ArtemisSoundInfo info;
      info.id = sound.id;
      info.file = sound.file;
      info.current_file = sound.current_file;
      info.loop_file = sound.loop_file;
      info.gain = sound.gain;
      info.target_gain = sound.target_gain;
      info.output_gain = OutputGain(sound);
      info.pan = sound.pan;
      info.target_pan = sound.target_pan;
      info.start_time_ms = sound.start_time_ms;
      info.playing = !sound.stop_now;
      info.loop = sound.loop;
      info.stopping = sound.stop_when_faded;
      info.fading = sound.fade_duration_ms != 0;
      info.panning = sound.pan_duration_ms != 0;
      result.push_back(std::move(info));
    }
    std::sort(result.begin(), result.end(),
              [](const ArtemisSoundInfo& left, const ArtemisSoundInfo& right) {
                return left.id < right.id;
              });
    return result;
  }

 private:
  using ALCDevicePauseProc = void(ALC_APIENTRY*)(ALCdevice*);
  using ALCDeviceResumeProc = void(ALC_APIENTRY*)(ALCdevice*);
  using ALCReopenDeviceProc = ALCboolean(ALC_APIENTRY*)(
      ALCdevice*, const ALCchar*, const ALCint*);

  static constexpr size_t kStreamBufferBytes = 64u * 1024u;
  static constexpr size_t kStreamBufferCount = 4u;

  struct Sound {
    std::string id;
    std::string file;
    std::string current_file;
    std::string loop_file;
    std::unique_ptr<storage::VfsStream> stream;
    OggVorbis_File vorbis{};
    bool vorbis_open = false;
    std::vector<uint8_t> wav_data;
    uint32_t rate = 0;
    int channels = 0;
    int bits = 16;
    bool loop = false;
    bool effect = false;
    bool character_voice = false;
    bool end_of_stream = false;
    bool stop_now = false;
    bool stop_when_faded = false;
    bool notify_finish = true;
    bool released = false;
    double gain = 1000;
    double target_gain = 1000;
    double fade_from = 1000;
    uint32_t fade_elapsed_ms = 0;
    uint32_t fade_duration_ms = 0;
    double pan = 0;
    double target_pan = 0;
    double pan_from = 0;
    uint32_t pan_elapsed_ms = 0;
    uint32_t pan_duration_ms = 0;
    uint64_t logical_remaining_ms = 0;
    uint64_t start_time_ms = 0;
    ALuint source = 0;
    std::array<ALuint, kStreamBufferCount> buffers{};
    size_t buffer_count = 0;
  };

  static size_t VorbisRead(void* pointer, size_t size, size_t count,
                           void* datasource) {
    Sound* sound = static_cast<Sound*>(datasource);
    if (sound == nullptr || sound->stream == nullptr || size == 0) return 0;
    const size_t maximum = std::numeric_limits<size_t>::max() / size;
    const size_t items = std::min(count, maximum);
    size_t bytes_read = 0;
    if (!sound->stream->Read(pointer, size * items, &bytes_read, nullptr)) {
      return 0;
    }
    return bytes_read / size;
  }

  static int VorbisSeek(void* datasource, ogg_int64_t offset, int whence) {
    Sound* sound = static_cast<Sound*>(datasource);
    if (sound == nullptr || sound->stream == nullptr) return -1;
    storage::PfSeekOrigin origin = storage::PfSeekOrigin::kBegin;
    if (whence == SEEK_CUR) origin = storage::PfSeekOrigin::kCurrent;
    else if (whence == SEEK_END) origin = storage::PfSeekOrigin::kEnd;
    return sound->stream->Seek(offset, origin, nullptr) ? 0 : -1;
  }

  static long VorbisTell(void* datasource) {
    Sound* sound = static_cast<Sound*>(datasource);
    if (sound == nullptr || sound->stream == nullptr ||
        sound->stream->position() > static_cast<uint64_t>(LONG_MAX)) {
      return -1;
    }
    return static_cast<long>(sound->stream->position());
  }

  void Activate() const {
    if (context_ != nullptr && alcGetCurrentContext() != context_) {
      alcMakeContextCurrent(context_);
    }
  }

  void LoadLifecycleExtensions() {
    if (device_ == nullptr) return;
    if (alcIsExtensionPresent(device_, "ALC_SOFT_pause_device") == ALC_TRUE) {
      device_pause_ = reinterpret_cast<ALCDevicePauseProc>(
          alcGetProcAddress(device_, "alcDevicePauseSOFT"));
      device_resume_ = reinterpret_cast<ALCDeviceResumeProc>(
          alcGetProcAddress(device_, "alcDeviceResumeSOFT"));
    }
    if (alcIsExtensionPresent(device_, "ALC_SOFT_reopen_device") == ALC_TRUE) {
      reopen_device_ = reinterpret_cast<ALCReopenDeviceProc>(
          alcGetProcAddress(device_, "alcReopenDeviceSOFT"));
    }
  }

  std::string ResolveFile(const std::string& requested) const {
    if (vfs_ == nullptr || requested.empty()) return {};
    std::string normalized = requested;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    const std::array<std::string, 5> candidates = {
        normalized, normalized + ".ogg", normalized + ".OGG",
        normalized + ".wav", normalized + ".WAV"};
    for (const auto& candidate : candidates) {
      if (vfs_->Exists(candidate)) return candidate;
    }
    return {};
  }

  bool OpenVorbis(Sound* sound, std::string* error) {
    ov_callbacks callbacks{};
    callbacks.read_func = &VorbisRead;
    callbacks.seek_func = &VorbisSeek;
    callbacks.close_func = nullptr;
    callbacks.tell_func = &VorbisTell;
    if (ov_open_callbacks(sound, &sound->vorbis, nullptr, 0, callbacks) != 0) {
      if (error != nullptr) {
        *error = "invalid Artemis Ogg/Vorbis stream: " + sound->current_file;
      }
      return false;
    }
    sound->vorbis_open = true;
    const vorbis_info* info = ov_info(&sound->vorbis, -1);
    if (info == nullptr || (info->channels != 1 && info->channels != 2) ||
        info->rate <= 0) {
      if (error != nullptr) {
        *error = "unsupported Artemis Vorbis format: " + sound->current_file;
      }
      return false;
    }
    sound->channels = info->channels;
    sound->rate = static_cast<uint32_t>(info->rate);
    const ogg_int64_t samples = ov_pcm_total(&sound->vorbis, -1);
    if (samples > 0) {
      sound->logical_remaining_ms = static_cast<uint64_t>(
          std::ceil(static_cast<double>(samples) * 1000.0 / info->rate));
    }
    return true;
  }

  bool OpenLoopFile(Sound* sound) {
    if (sound == nullptr || sound->loop_file.empty() ||
        sound->current_file == sound->loop_file || vfs_ == nullptr) {
      return false;
    }
    if (sound->vorbis_open) {
      ov_clear(&sound->vorbis);
      sound->vorbis_open = false;
    }
    sound->stream.reset();
    sound->stream = vfs_->Open(sound->loop_file, nullptr);
    if (sound->stream == nullptr) return false;
    sound->current_file = sound->loop_file;
    sound->end_of_stream = false;
    return OpenVorbis(sound, nullptr);
  }

  bool OpenWave(Sound* sound, std::string* error) {
    if (sound->stream == nullptr || sound->stream->size() >
                                        std::numeric_limits<size_t>::max()) {
      if (error != nullptr) *error = "Artemis WAV stream is too large";
      return false;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(sound->stream->size()));
    size_t bytes_read = 0;
    if (!sound->stream->Read(bytes.data(), bytes.size(), &bytes_read, nullptr) ||
        bytes_read != bytes.size() || bytes.size() < 12u ||
        std::memcmp(bytes.data(), "RIFF", 4) != 0 ||
        std::memcmp(bytes.data() + 8u, "WAVE", 4) != 0) {
      if (error != nullptr) *error = "invalid Artemis WAV stream: " + sound->file;
      return false;
    }
    uint16_t format = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;
    uint32_t rate = 0;
    const uint8_t* pcm = nullptr;
    size_t pcm_size = 0;
    for (size_t offset = 12u; offset + 8u <= bytes.size();) {
      const uint32_t size = ReadLe32(bytes.data() + offset + 4u);
      const size_t data_offset = offset + 8u;
      if (data_offset + size > bytes.size()) break;
      if (std::memcmp(bytes.data() + offset, "fmt ", 4) == 0 && size >= 16u) {
        format = ReadLe16(bytes.data() + data_offset);
        channels = ReadLe16(bytes.data() + data_offset + 2u);
        rate = ReadLe32(bytes.data() + data_offset + 4u);
        bits = ReadLe16(bytes.data() + data_offset + 14u);
      } else if (std::memcmp(bytes.data() + offset, "data", 4) == 0) {
        pcm = bytes.data() + data_offset;
        pcm_size = size;
      }
      offset = data_offset + size + (size & 1u);
    }
    if (format != 1 || (channels != 1 && channels != 2) ||
        (bits != 8 && bits != 16) || rate == 0 || pcm == nullptr) {
      if (error != nullptr) *error = "unsupported Artemis PCM WAV format: " + sound->file;
      return false;
    }
    sound->channels = channels;
    sound->rate = rate;
    sound->bits = bits;
    sound->wav_data.assign(pcm, pcm + pcm_size);
    const uint64_t bytes_per_second =
        static_cast<uint64_t>(rate) * channels * (bits / 8u);
    sound->logical_remaining_ms = bytes_per_second == 0
                                      ? 0
                                      : (pcm_size * 1000u + bytes_per_second - 1u) /
                                            bytes_per_second;
    return true;
  }

  ALenum Format(const Sound& sound) const {
    if (sound.channels == 1) {
      return sound.bits == 8 ? AL_FORMAT_MONO8 : AL_FORMAT_MONO16;
    }
    return sound.bits == 8 ? AL_FORMAT_STEREO8 : AL_FORMAT_STEREO16;
  }

  bool FillVorbisBuffer(Sound* sound, ALuint buffer) {
    std::array<char, kStreamBufferBytes> decoded{};
    size_t used = 0;
    int bitstream = 0;
    int loop_attempts = 0;
    while (used < decoded.size()) {
      const long count = ov_read(&sound->vorbis, decoded.data() + used,
                                 static_cast<int>(decoded.size() - used), 0, 2,
                                 1, &bitstream);
      if (count > 0) {
        used += static_cast<size_t>(count);
        continue;
      }
      if (count < 0) continue;
      // Several Artemis packages split looping music into a short `_a.ogg`
      // intro and a `_b.ogg` body. Treat the pair as one stream: the intro is
      // decoded once, then only the body is rewound. Filling the same OpenAL
      // buffer across the boundary keeps the hand-off gapless.
      if (sound->loop && !sound->loop_file.empty() &&
          sound->current_file != sound->loop_file) {
        if (OpenLoopFile(sound)) {
          loop_attempts = 0;
          continue;
        }
        sound->end_of_stream = true;
        break;
      }
      if (!sound->loop || ++loop_attempts > 1 ||
          ov_pcm_seek(&sound->vorbis, 0) != 0) {
        sound->end_of_stream = true;
        break;
      }
    }
    if (used == 0) return false;
    alBufferData(buffer, Format(*sound), decoded.data(),
                 static_cast<ALsizei>(used), static_cast<ALsizei>(sound->rate));
    return alGetError() == AL_NO_ERROR;
  }

  bool InitializeSource(Sound* sound, std::string* error) {
    if (!available_) return true;
    Activate();
    alGetError();
    alGenSources(1, &sound->source);
    if (sound->source == 0 || alGetError() != AL_NO_ERROR) {
      if (error != nullptr) *error = "OpenAL could not allocate an Artemis source";
      return false;
    }
    alSourcei(sound->source, AL_SOURCE_RELATIVE, AL_TRUE);
    alSourcef(sound->source, AL_ROLLOFF_FACTOR, 0.0f);
    alGenBuffers(static_cast<ALsizei>(sound->buffers.size()),
                 sound->buffers.data());
    if (alGetError() != AL_NO_ERROR) {
      if (error != nullptr) *error = "OpenAL could not allocate Artemis stream buffers";
      return false;
    }
    sound->buffer_count = sound->buffers.size();
    size_t queued = 0;
    if (sound->vorbis_open) {
      for (ALuint buffer : sound->buffers) {
        if (!FillVorbisBuffer(sound, buffer)) break;
        alSourceQueueBuffers(sound->source, 1, &buffer);
        ++queued;
      }
    } else if (!sound->wav_data.empty()) {
      alBufferData(sound->buffers[0], Format(*sound), sound->wav_data.data(),
                   static_cast<ALsizei>(sound->wav_data.size()),
                   static_cast<ALsizei>(sound->rate));
      alSourceQueueBuffers(sound->source, 1, &sound->buffers[0]);
      queued = 1;
      sound->end_of_stream = true;
      alSourcei(sound->source, AL_LOOPING, sound->loop ? AL_TRUE : AL_FALSE);
    }
    ApplyProperties(sound);
    if (queued != 0 && !paused_) alSourcePlay(sound->source);
    return true;
  }

  bool Play(const std::string& id, const RuntimeTag& tag, bool effect,
            std::string* error) {
    const std::string requested = StringAttribute(tag, "file");
    const std::string path = ResolveFile(requested);
    if (path.empty()) {
      if (error != nullptr) *error = "Artemis sound was not found: " + requested;
      return false;
    }
    auto sound = std::make_unique<Sound>();
    sound->id = id.empty() ? (effect ? "0" : "bgm") : id;
    sound->file = path;
    sound->current_file = path;
    sound->character_voice = effect && IsCharacterVoicePath(path);
    sound->start_time_ms = NowMilliseconds();
    sound->loop = BooleanAttribute(tag, "loop", !effect);
    sound->effect = effect;
    sound->gain = std::clamp(NumberAttribute(tag, "gain", 1000), 0.0, 1000.0);
    sound->target_gain = sound->gain;
    TraceAudio("play", sound->id, sound->file, sound->gain,
               sound->target_gain, NumberAttribute(tag, "time"));
    sound->pan = std::clamp(NumberAttribute(tag, "pan"), -1000.0, 1000.0);
    sound->target_pan = sound->pan;
    sound->stream = vfs_ != nullptr ? vfs_->Open(path, nullptr) : nullptr;
    if (sound->stream == nullptr) {
      if (error != nullptr) *error = "Artemis sound could not be opened: " + path;
      return false;
    }
    const std::string extension = Lower(path.substr(path.find_last_of('.') + 1u));
    if (!effect && sound->loop && extension == "ogg") {
      const size_t extension_offset = path.find_last_of('.');
      if (extension_offset >= 2u &&
          Lower(path.substr(extension_offset - 2u, 2u)) == "_a") {
        std::string companion = path;
        companion[extension_offset - 1u] = 'b';
        if (vfs_ != nullptr && vfs_->Exists(companion)) {
          sound->loop_file = std::move(companion);
        } else {
          companion[extension_offset - 1u] = 'B';
          if (vfs_ != nullptr && vfs_->Exists(companion)) {
            sound->loop_file = std::move(companion);
          }
        }
      }
    }
    const bool opened = extension == "wav" ? OpenWave(sound.get(), error)
                                            : OpenVorbis(sound.get(), error);
    if (!opened || !InitializeSource(sound.get(), error)) {
      ReleaseSound(sound.get());
      return false;
    }
    if (const double fade_time = NumberAttribute(tag, "time"); fade_time > 0) {
      sound->fade_from = 0;
      sound->target_gain = sound->gain;
      sound->gain = 0;
      sound->fade_duration_ms = static_cast<uint32_t>(fade_time);
      ApplyProperties(sound.get());
    }
    const auto previous = sounds_.find(sound->id);
    if (previous != sounds_.end()) {
      previous->second->notify_finish = false;
      ReleaseSound(previous->second.get());
      sounds_.erase(previous);
    }
    if (sound->character_voice) ++character_voice_count_;
    sounds_[sound->id] = std::move(sound);
    return true;
  }

  bool CrossFade(const RuntimeTag& tag, std::string* error) {
    const double duration = std::max(0.0, NumberAttribute(tag, "time"));
    const auto previous = sounds_.find("bgm");
    if (previous != sounds_.end()) {
      std::unique_ptr<Sound> old = std::move(previous->second);
      sounds_.erase(previous);
      old->id = "bgm#xfade" + std::to_string(++crossfade_serial_);
      old->notify_finish = false;
      const std::string old_id = old->id;
      sounds_[old_id] = std::move(old);
      Fade(old_id, 0, duration, true);
    }
    return Play("bgm", tag, false, error);
  }

  void Stop(const std::string& id, double duration) {
    const auto found = sounds_.find(id);
    if (found == sounds_.end()) return;
    found->second->notify_finish = false;
    if (duration <= 0) {
      found->second->stop_now = true;
    } else {
      Fade(id, 0, duration, true);
    }
  }

  void Fade(const std::string& id, double gain, double duration,
            bool stop_when_done) {
    const auto found = sounds_.find(id);
    if (found == sounds_.end()) return;
    Sound& sound = *found->second;
    sound.fade_from = sound.gain;
    sound.target_gain = std::clamp(gain, 0.0, 1000.0);
    // Artemis normally ducks BGM to 50% while character voice plays. That
    // leaves compressed dialogue competing with the music, so cap the short
    // voice-start fade at 30%. Lower user/game settings remain untouched. The
    // longer voice-end fade is deliberately not capped, so it restores the
    // original level even when the script and audio finish notifications race.
    if (id == "bgm" && character_voice_count_ != 0 &&
        duration > 0.0 && duration <= kVoiceDuckFadeMaxMs &&
        sound.target_gain > kVoiceDuckGain) {
      sound.target_gain = kVoiceDuckGain;
    }
    sound.fade_elapsed_ms = 0;
    sound.fade_duration_ms = static_cast<uint32_t>(std::max(0.0, duration));
    sound.stop_when_faded = stop_when_done;
    TraceAudio("fade", sound.id, sound.file, sound.gain, sound.target_gain,
               duration);
    if (sound.fade_duration_ms == 0) {
      sound.gain = sound.target_gain;
      sound.stop_now = stop_when_done;
      ApplyProperties(&sound);
    }
  }

  void Pan(const std::string& id, double pan, double duration) {
    const auto found = sounds_.find(id);
    if (found == sounds_.end()) return;
    Sound& sound = *found->second;
    sound.pan_from = sound.pan;
    sound.target_pan = std::clamp(pan, -1000.0, 1000.0);
    sound.pan_elapsed_ms = 0;
    sound.pan_duration_ms = static_cast<uint32_t>(std::max(0.0, duration));
    if (sound.pan_duration_ms == 0) {
      sound.pan = sound.target_pan;
      ApplyProperties(&sound);
    }
  }

  void UpdateInterpolation(Sound* sound, uint32_t delta_ms) {
    if (sound->fade_duration_ms != 0) {
      sound->fade_elapsed_ms = std::min(
          sound->fade_duration_ms, sound->fade_elapsed_ms + delta_ms);
      const double progress = static_cast<double>(sound->fade_elapsed_ms) /
                              sound->fade_duration_ms;
      sound->gain = sound->fade_from +
                    (sound->target_gain - sound->fade_from) * progress;
      if (sound->fade_elapsed_ms == sound->fade_duration_ms) {
        sound->fade_duration_ms = 0;
        if (sound->stop_when_faded) sound->stop_now = true;
      }
    }
    if (sound->pan_duration_ms != 0) {
      sound->pan_elapsed_ms = std::min(
          sound->pan_duration_ms, sound->pan_elapsed_ms + delta_ms);
      const double progress = static_cast<double>(sound->pan_elapsed_ms) /
                              sound->pan_duration_ms;
      sound->pan = sound->pan_from +
                   (sound->target_pan - sound->pan_from) * progress;
      if (sound->pan_elapsed_ms == sound->pan_duration_ms) {
        sound->pan_duration_ms = 0;
      }
    }
    ApplyProperties(sound);
  }

  void ApplyProperties(Sound* sound) {
    if (!available_ || sound == nullptr || sound->source == 0) return;
    alSourcef(sound->source, AL_GAIN,
              muted_ ? 0.0f
                     : static_cast<ALfloat>(OutputGain(*sound) / 1000.0));
    alSource3f(sound->source, AL_POSITION,
               static_cast<ALfloat>(sound->pan / 1000.0), 0.0f, -1.0f);
  }

  double OutputGain(const Sound& sound) const {
    double output = sound.gain *
                    (sound.effect ? effect_volume_ : bgm_volume_) / 1000.0;
    if (sound.effect) {
      const auto found = effect_system_gains_.find(sound.id);
      if (found != effect_system_gains_.end()) {
        output = output * found->second / 1000.0;
      }
    }
    return std::clamp(output, 0.0, 1000.0);
  }

  bool UpdateStream(Sound* sound) {
    ALint processed = 0;
    alGetSourcei(sound->source, AL_BUFFERS_PROCESSED, &processed);
    while (processed-- > 0) {
      ALuint buffer = 0;
      alSourceUnqueueBuffers(sound->source, 1, &buffer);
      if (sound->vorbis_open && FillVorbisBuffer(sound, buffer)) {
        alSourceQueueBuffers(sound->source, 1, &buffer);
      }
    }
    ALint queued = 0;
    ALint state = 0;
    alGetSourcei(sound->source, AL_BUFFERS_QUEUED, &queued);
    alGetSourcei(sound->source, AL_SOURCE_STATE, &state);
    if (!paused_ && queued > 0 && state != AL_PLAYING) {
      alSourcePlay(sound->source);
    }
    return queued > 0 || !sound->end_of_stream;
  }

  void ReleaseSound(Sound* sound) {
    if (sound == nullptr || sound->released) return;
    sound->released = true;
    if (sound->character_voice && character_voice_count_ != 0) {
      --character_voice_count_;
    }
    Activate();
    if (sound->source != 0) {
      alSourceStop(sound->source);
      ALint queued = 0;
      alGetSourcei(sound->source, AL_BUFFERS_QUEUED, &queued);
      while (queued-- > 0) {
        ALuint buffer = 0;
        alSourceUnqueueBuffers(sound->source, 1, &buffer);
      }
      alDeleteSources(1, &sound->source);
      sound->source = 0;
    }
    if (sound->buffer_count != 0) {
      alDeleteBuffers(static_cast<ALsizei>(sound->buffer_count),
                      sound->buffers.data());
      sound->buffer_count = 0;
    }
    if (sound->vorbis_open) {
      ov_clear(&sound->vorbis);
      sound->vorbis_open = false;
    }
    sound->stream.reset();
  }

  static constexpr double kVoiceDuckGain = 300.0;
  static constexpr double kVoiceDuckFadeMaxMs = 200.0;
  storage::ArtemisVfs* vfs_ = nullptr;
  ALCdevice* device_ = nullptr;
  ALCcontext* context_ = nullptr;
  ALCcontext* previous_context_ = nullptr;
  bool available_ = false;
  bool paused_ = false;
  bool host_suspended_ = false;
  bool used_device_pause_ = false;
  bool muted_ = false;
  double bgm_volume_ = 1000.0;
  double effect_volume_ = 1000.0;
  ALCDevicePauseProc device_pause_ = nullptr;
  ALCDeviceResumeProc device_resume_ = nullptr;
  ALCReopenDeviceProc reopen_device_ = nullptr;
  uint64_t crossfade_serial_ = 0;
  std::unordered_map<std::string, std::unique_ptr<Sound>> sounds_;
  std::unordered_map<std::string, double> effect_system_gains_;
  size_t character_voice_count_ = 0;
  std::vector<std::string> finished_;
};

ArtemisAudioEngine::ArtemisAudioEngine(storage::ArtemisVfs* vfs)
    : backend_(std::make_unique<Backend>(vfs)) {}

ArtemisAudioEngine::~ArtemisAudioEngine() = default;

bool ArtemisAudioEngine::Handles(const std::string& command) const {
  return backend_->Handles(command);
}

bool ArtemisAudioEngine::Execute(const RuntimeTag& tag, std::string* error) {
  return backend_->Execute(tag, error);
}

void ArtemisAudioEngine::Update(uint32_t delta_ms) {
  backend_->Update(delta_ms);
}

void ArtemisAudioEngine::Pause() { backend_->Pause(); }

void ArtemisAudioEngine::Resume() { backend_->Resume(); }

void ArtemisAudioEngine::SetSystemVolumes(double bgm_volume,
                                          double effect_volume) {
  backend_->SetSystemVolumes(bgm_volume, effect_volume);
}

void ArtemisAudioEngine::SetEffectSystemGain(const std::string& id,
                                             double gain) {
  backend_->SetEffectSystemGain(id, gain);
}

void ArtemisAudioEngine::ResetSystemVolumes() {
  backend_->ResetSystemVolumes();
}

void ArtemisAudioEngine::SetMuted(bool muted) { backend_->SetMuted(muted); }

void ArtemisAudioEngine::Clear() { backend_->Clear(); }

std::vector<std::string> ArtemisAudioEngine::DrainFinishedSounds() {
  return backend_->DrainFinishedSounds();
}

std::vector<ArtemisSoundInfo> ArtemisAudioEngine::GetSoundInfo(
    const std::string& requested_id) const {
  return backend_->GetSoundInfo(requested_id);
}

}  // namespace aetherinternal::artemis::runtime
