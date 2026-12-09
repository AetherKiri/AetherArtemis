#include "ArtemisRuntime.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <limits>
#include <unordered_set>
#include <utility>

#include <spdlog/spdlog.h>

#if defined(__ANDROID__)
#include <android/log.h>
#define AETHER_ARTEMIS_DIAG_LOG(message) \
  __android_log_print(ANDROID_LOG_INFO, "AetherArtemisDiag", "%s", message)
#else
#define AETHER_ARTEMIS_DIAG_LOG(message) ((void)0)
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include "ArtemisPresentation.h"
#include "LocalTextTranslation.h"
#include "Sha1.h"

namespace aetherinternal::artemis::runtime {
namespace {

constexpr uint32_t kEmoteRenderIntervalMs = 16u;
constexpr uint32_t kEmoteGpuImportRetryMs = 5000u;
// CPU readback is the expensive fallback used when the host cannot import an
// E-mote surface as a shared GPU texture. Even one full-size player can keep
// the main thread busy while the host itself is still ticking at 60 Hz.
// Holding the last completed frame for two host ticks keeps the animation at
// roughly 30 FPS while cutting the readback/composite work in half. The
// shared-texture path never uses this interval.
constexpr uint32_t kEmoteCpuFallbackRenderIntervalMs = 32u;
constexpr double kEmoteCpuFallbackThrottleCostMs = 12.0;
constexpr double kEmoteCpuFallbackReleaseCostMs = 8.0;

bool EmoteUpdateProfileEnabled() {
  static const bool enabled = [] {
    const auto enabled_value = [](const char* name) {
      const char* value = std::getenv(name);
      return value != nullptr && *value != '\0' &&
             std::strcmp(value, "0") != 0;
    };
    return enabled_value("AETHERKIRI_EMOTE_PROGRESS_PROFILE") ||
           enabled_value("AETHERKIRI_EMOTE_READBACK_PROFILE") ||
           enabled_value("AETHERKIRI_MOTION_RENDER_PROFILE");
  }();
  return enabled;
}

bool EmoteUpdateProfileVerbose() {
  static const bool enabled = [] {
    const char* value =
        std::getenv("AETHERKIRI_EMOTE_PROGRESS_PROFILE_VERBOSE");
    return value != nullptr && *value != '\0' &&
           std::strcmp(value, "0") != 0;
  }();
  return enabled;
}

double EmoteUpdateProfileSlowMs() {
  static const double threshold = [] {
    const char* value = std::getenv("AETHERKIRI_EMOTE_UPDATE_SLOW_MS");
    if (value == nullptr || *value == '\0') return 5.0;
    char* end = nullptr;
    const double parsed = std::strtod(value, &end);
    return end != value && std::isfinite(parsed) && parsed > 0.0
        ? parsed
        : 5.0;
  }();
  return threshold;
}

double EmoteUpdateProfileElapsedMs(
    const std::chrono::steady_clock::time_point& started) {
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now() - started)
      .count();
}

bool SupportsArtemisGpuOutput(const ArtemisEmotePlayerBridge* bridge) {
  return bridge != nullptr && bridge->SupportsGpuOutput();
}

bool RequiresArtemisCpuSeedFrame() {
#if defined(__APPLE__) && TARGET_OS_IPHONE
  // Keep a switch for device A/B tests. The default preserves the first-frame
  // compatibility seed; setting it to 0 uses the asynchronous path, which
  // retains the host's last presented layer until the shared frame is ready.
  const char* value = std::getenv("AETHERKIRI_EMOTE_CPU_SEED");
  return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
#else
  return false;
#endif
}

void UpdateCostAverage(double sample_ms, double* average_ms) {
  if (average_ms == nullptr) return;
  *average_ms = *average_ms == 0.0
      ? sample_ms
      : *average_ms * 0.875 + sample_ms * 0.125;
}

std::string Lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

// Artemis titles can ship E-mote PSB v3/v4 objects with the header protected
// by the same StructCryptFilter used by the original native player.  The
// portable bridge receives a file path, so it cannot provide the original
// PSBFilter callback while the SDK parses the object.  Decode the protected
// header before publishing the cache file; the body is filtered only when the
// second flag bit requests it, matching PSBObject's native constructor.
bool DecryptArtemisEncryptedPsb(std::vector<uint8_t>* bytes) {
  if (bytes == nullptr || bytes->size() < 8u ||
      std::memcmp(bytes->data(), "PSB\0", 4u) != 0) {
    return false;
  }
  const uint16_t version = static_cast<uint16_t>((*bytes)[4]) |
      static_cast<uint16_t>((*bytes)[5]) << 8u;
  if (version < 3u || version > 4u) return false;
  const uint16_t flags = static_cast<uint16_t>((*bytes)[6]) |
      static_cast<uint16_t>((*bytes)[7]) << 8u;
  if ((flags & 1u) == 0u) return false;
  const size_t header_size = version >= 4u ? 56u : 44u;
  if (bytes->size() < header_size) return false;
  const std::array<uint8_t, 56u> original_header = [&] {
    std::array<uint8_t, 56u> header{};
    std::copy_n(bytes->begin(), header_size, header.begin());
    return header;
  }();
  const auto restore_header = [&] {
    std::copy_n(original_header.begin(), header_size, bytes->begin());
  };

  // StructCryptFilter is a four-word xorshift stream. These constants are
  // the values used by PEmotePlayer in the original libartemis binary.
  uint32_t state0 = 0x075BCD15u;
  uint32_t state1 = 0x159A55E5u;
  uint32_t state2 = 0x1F123BB5u;
  uint32_t state3 = 49327924u;  // atoi("49327924") in the native player.
  // Some version-four models share a header-only filter. The directory size
  // and names offset select this layout, and the first word recovers its
  // initial stream state. The native checksum is still mandatory.
  constexpr uint8_t header_filter_prefix[] = {
      0xa9, 0xf6, 0x88, 0xe7, 0xc0, 0xa2, 0x7a, 0x20};
  const bool has_header_filter = version == 4u && flags == 1u &&
      std::memcmp(original_header.data() + 8u, header_filter_prefix, 8u) == 0;
  if (has_header_filter) {
    const uint32_t x = state0 ^ (state0 << 11u);
    const uint32_t folded = (0xe788f6a9u ^ 56u) ^ x ^ (x >> 8u);
    state3 = folded ^ (folded >> 19u);
  }
  uint32_t stream = 0;
  uint32_t stream_bytes = 0;
  auto filter = [&](size_t offset, size_t length) {
    for (size_t index = offset; index < offset + length; ++index) {
      if (stream_bytes == 0u) {
        const uint32_t previous = state3;
        uint32_t next = state0 ^ (state0 << 11u);
        next ^= next >> 8u;
        next ^= previous;
        next ^= previous >> 19u;
        state0 = state1;
        state1 = state2;
        state2 = state3;
        state3 = next;
        stream = next;
        stream_bytes = 4u;
      }
      (*bytes)[index] ^= static_cast<uint8_t>(stream);
      stream >>= 8u;
      --stream_bytes;
    }
  };

  filter(8u, 36u);
  if (version >= 4u) filter(44u, 12u);

  const auto read_u32 = [&](size_t offset) {
    return static_cast<uint32_t>((*bytes)[offset]) |
        static_cast<uint32_t>((*bytes)[offset + 1u]) << 8u |
        static_cast<uint32_t>((*bytes)[offset + 2u]) << 16u |
        static_cast<uint32_t>((*bytes)[offset + 3u]) << 24u;
  };

  // The native decoder validates the Adler-style header checksum before
  // touching the optional encrypted body. This rejects a wrong title filter
  // instead of writing a corrupt cache entry.
  uint32_t checksum_a = 1u;
  uint32_t checksum_b = 0u;
  const auto update_checksum = [&](size_t offset, size_t length) {
    for (size_t index = offset; index < offset + length; ++index) {
      checksum_a = (checksum_a + (*bytes)[index]) % 0xFFF1u;
      checksum_b = (checksum_b + checksum_a) % 0xFFF1u;
    }
  };
  update_checksum(8u, 32u);
  if (version >= 4u) update_checksum(44u, 12u);
  if (((checksum_b << 16u) | checksum_a) != read_u32(40u)) {
    restore_header();
    return false;
  }

  if (has_header_filter) {
    for (size_t at = 8u; at < header_size; at += 4u) {
      if (at == 40u) continue;  // checksum
      if (read_u32(at) < header_size || read_u32(at) >= bytes->size()) {
        restore_header();
        return false;
      }
    }
  }
  if ((flags & 2u) != 0u) {
    const uint32_t body_begin = read_u32(8u);
    const uint32_t body_end =
        read_u32(version >= 4u ? 44u : 24u);
    if (body_begin > body_end || body_end > bytes->size()) {
      restore_header();
      return false;
    }
    filter(body_begin, body_end - body_begin);
  }

  // Clear the native filter bits so a file based SDK treats the now-plain
  // object as an ordinary PSB instead of trying to invoke a missing callback.
  (*bytes)[6] = static_cast<uint8_t>(flags & 0xFCu);
  (*bytes)[7] = static_cast<uint8_t>(flags >> 8u);
  return true;
}

std::string EmoteTemplateKey(const std::vector<std::string>& files,
                             uint32_t width, uint32_t height,
                             bool automatic_progress) {
  std::string key;
  size_t capacity = 48u;
  for (const std::string& file : files) capacity += file.size() + 24u;
  key.reserve(capacity);
  key.append(std::to_string(width));
  key.push_back('x');
  key.append(std::to_string(height));
  key.push_back(':');
  key.push_back(automatic_progress ? '1' : '0');
  key.push_back('\0');
  for (std::string file : files) {
    if (!file.empty() && file.front() == ':') {
      const size_t alias_end = file.find_first_of("/\\", 1);
      if (alias_end != std::string::npos && alias_end + 1 < file.size()) {
        // Authoring scripts often spell the same PF entry through :fg while
        // the archive index stores image/hd/fg. Match that logical resource
        // before hashing it into the player-template lookup key.
        file = "image/hd/" + file.substr(1);
      }
    }
    std::replace(file.begin(), file.end(), '\\', '/');
    while (file.rfind("./", 0) == 0) file.erase(0, 2);
    key.append(std::to_string(file.size()));
    key.push_back(':');
    key.append(file);
    key.push_back('\0');
  }
  return key;
}

std::string HexDigest(const std::array<uint8_t, 20>& digest) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string result;
  result.reserve(digest.size() * 2u);
  for (uint8_t byte : digest) {
    result.push_back(kHex[byte >> 4u]);
    result.push_back(kHex[byte & 0x0fu]);
  }
  return result;
}

std::filesystem::path PerGameWritableRoot(
    const std::filesystem::path& writable_root,
    const std::filesystem::path& game_root) {
  if (writable_root.empty()) return {};
  std::error_code error;
  std::filesystem::path identity =
      std::filesystem::weakly_canonical(game_root, error);
  if (error) {
    error.clear();
    identity = std::filesystem::absolute(game_root, error);
  }
  if (error) identity = game_root.lexically_normal();
  const std::string identity_text = identity.generic_u8string();
  const auto digest =
      storage::ComputeSha1(identity_text.data(), identity_text.size());
  return writable_root / ".artemis-games" /
         HexDigest(digest).substr(0, 20);
}

bool UsesApplicationLocalSavePath(const ArtemisConfig& config) {
  const auto found = config.values.find("SAVEPATH");
  if (found == config.values.end()) return true;
  std::string path = found->second;
  std::replace(path.begin(), path.end(), '\\', '/');
  while (!path.empty() && (path.front() == '/' || path.front() == '.')) {
    if (path.front() == '.' &&
        (path.size() == 1 || path[1] != '/')) {
      break;
    }
    path.erase(path.begin());
  }
  while (!path.empty() && path.back() == '/') path.pop_back();
  path = Lower(path);
  return path.empty() || path == "save" || path == "savedata";
}

bool IsReadOnlyEmoteMethod(const std::string& method) {
  return method == "refcount" || method.rfind("get", 0) == 0 ||
         method.rfind("is", 0) == 0 || method.rfind("count", 0) == 0;
}

bool InvalidatesPendingEmoteFrame(const std::string& method) {
  return method == "show" || method == "hide" || method == "pass" ||
         method == "skip" || method == "step" ||
         method == "playtimeline" || method == "stoptimeline" ||
         method == "fadeintimeline" || method == "fadeouttimeline";
}

bool NormalizeRelativeSavePath(const std::string& input,
                               std::filesystem::path* output) {
  if (output == nullptr) return false;
  output->clear();
  if (input.empty()) return true;
  std::string segment;
  const auto flush = [&]() {
    if (segment.empty() || segment == ".") {
      segment.clear();
      return true;
    }
    if (segment == "..") return false;
    *output /= std::filesystem::u8path(segment);
    segment.clear();
    return true;
  };
  if (input.front() == '/' || input.front() == '\\') return false;
  for (const char character : input) {
    if (character == '\0') return false;
    if (character == '/' || character == '\\') {
      if (!flush()) return false;
    } else {
      segment.push_back(character);
    }
  }
  return flush();
}

bool MigrateLegacySaveTree(const std::filesystem::path& source_root,
                           const std::string& source_save_path,
                           const std::filesystem::path& destination_root,
                           const std::string& destination_save_path,
                           size_t* copied_files,
                           std::string* error) {
  if (copied_files != nullptr) *copied_files = 0;
  if (source_root.empty() || destination_root.empty()) return true;
  std::filesystem::path relative_source;
  std::filesystem::path relative_destination;
  if (!NormalizeRelativeSavePath(source_save_path, &relative_source) ||
      !NormalizeRelativeSavePath(destination_save_path,
                                 &relative_destination)) {
    if (error != nullptr) {
      *error = "unsafe Artemis save path cannot be migrated";
    }
    return false;
  }
  const std::filesystem::path source =
      (source_root / relative_source).lexically_normal();
  const std::filesystem::path destination =
      (destination_root / relative_destination).lexically_normal();
  if (source == destination) return true;

  std::error_code filesystem_error;
  if (!std::filesystem::is_directory(source, filesystem_error)) {
    return !filesystem_error;
  }
  std::filesystem::recursive_directory_iterator iterator(
      source, std::filesystem::directory_options::skip_permission_denied,
      filesystem_error);
  const std::filesystem::recursive_directory_iterator end;
  if (filesystem_error) {
    if (error != nullptr) {
      *error = "unable to enumerate legacy Artemis saves: " +
               filesystem_error.message();
    }
    return false;
  }
  for (; iterator != end; iterator.increment(filesystem_error)) {
    if (filesystem_error) break;
    if (iterator->is_symlink(filesystem_error)) {
      filesystem_error.clear();
      continue;
    }
    if (!iterator->is_regular_file(filesystem_error)) {
      filesystem_error.clear();
      continue;
    }
    const std::filesystem::path relative =
        iterator->path().lexically_relative(source);
    if (relative.empty() || relative.generic_string().find("..") == 0) continue;
    const std::filesystem::path target =
        (destination / relative).lexically_normal();
    if (std::filesystem::exists(target, filesystem_error)) {
      filesystem_error.clear();
      continue;
    }
    std::filesystem::create_directories(target.parent_path(),
                                        filesystem_error);
    if (filesystem_error) break;
    if (std::filesystem::copy_file(
            iterator->path(), target,
            std::filesystem::copy_options::none, filesystem_error)) {
      if (copied_files != nullptr) ++*copied_files;
    } else if (!filesystem_error) {
      continue;
    }
    if (filesystem_error) break;
  }
  if (filesystem_error) {
    if (error != nullptr) {
      *error = "unable to migrate legacy Artemis saves: " +
               filesystem_error.message();
    }
    return false;
  }
  return true;
}

bool StartsWith(const std::string& value, const char* prefix) {
  return value.rfind(prefix, 0) == 0;
}

bool IsDescendantId(const std::string& value, const std::string& parent) {
  return value == parent ||
         (value.size() > parent.size() &&
          value.compare(0, parent.size(), parent) == 0 &&
          value[parent.size()] == '.');
}

std::string RenameDescendantId(const std::string& value,
                               const std::string& from,
                               const std::string& to) {
  return IsDescendantId(value, from) ? to + value.substr(from.size()) : value;
}

bool IsLayerEventType(const std::string& type) {
  static const std::unordered_set<std::string> layer_event_types = {
      "click", "rollover", "rollout", "dragin", "drag", "dragout"};
  return layer_event_types.find(type) != layer_event_types.end();
}

std::string FormEncode(const std::string& value) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string output;
  output.reserve(value.size());
  for (const unsigned char character : value) {
    if ((character >= 'a' && character <= 'z') ||
        (character >= 'A' && character <= 'Z') ||
        (character >= '0' && character <= '9') || character == '-' ||
        character == '_' || character == '.' || character == '~') {
      output.push_back(static_cast<char>(character));
      continue;
    }
    output.push_back('%');
    output.push_back(kHex[character >> 4u]);
    output.push_back(kHex[character & 0x0fu]);
  }
  return output;
}

std::vector<std::string> SplitComma(const std::string& value) {
  std::vector<std::string> result;
  size_t begin = 0;
  while (begin <= value.size()) {
    const size_t end = value.find(',', begin);
    std::string item = value.substr(begin, end == std::string::npos
                                               ? std::string::npos
                                               : end - begin);
    item.erase(item.begin(), std::find_if(item.begin(), item.end(), [](unsigned char c) {
                 return !std::isspace(c);
               }));
    item.erase(std::find_if(item.rbegin(), item.rend(), [](unsigned char c) {
                 return !std::isspace(c);
               }).base(), item.end());
    if (!item.empty()) result.push_back(std::move(item));
    if (end == std::string::npos) break;
    begin = end + 1u;
  }
  return result;
}

std::string JoinStrings(const std::vector<std::string>& values) {
  std::string result;
  for (const std::string& value : values) {
    if (!result.empty()) result.push_back(',');
    result += value;
  }
  return result;
}

template <typename Set>
std::string JoinSortedSet(const Set& values) {
  std::vector<std::string> ordered(values.begin(), values.end());
  std::sort(ordered.begin(), ordered.end());
  return JoinStrings(ordered);
}

size_t Utf8CharacterCount(const std::string& value) {
  return static_cast<size_t>(std::count_if(
      value.begin(), value.end(), [](unsigned char byte) {
        return (byte & 0xc0u) != 0x80u;
      }));
}

void AppendUtf8(uint32_t codepoint, std::string* output) {
  if (output == nullptr || codepoint == 0 || codepoint > 0x10ffffu ||
      (codepoint >= 0xd800u && codepoint <= 0xdfffu)) {
    return;
  }
  if (codepoint <= 0x7fu) {
    output->push_back(static_cast<char>(codepoint));
  } else if (codepoint <= 0x7ffu) {
    output->push_back(static_cast<char>(0xc0u | (codepoint >> 6u)));
    output->push_back(static_cast<char>(0x80u | (codepoint & 0x3fu)));
  } else if (codepoint <= 0xffffu) {
    output->push_back(static_cast<char>(0xe0u | (codepoint >> 12u)));
    output->push_back(static_cast<char>(0x80u | ((codepoint >> 6u) & 0x3fu)));
    output->push_back(static_cast<char>(0x80u | (codepoint & 0x3fu)));
  } else {
    output->push_back(static_cast<char>(0xf0u | (codepoint >> 18u)));
    output->push_back(static_cast<char>(0x80u | ((codepoint >> 12u) & 0x3fu)));
    output->push_back(static_cast<char>(0x80u | ((codepoint >> 6u) & 0x3fu)));
    output->push_back(static_cast<char>(0x80u | (codepoint & 0x3fu)));
  }
}

void PopUtf8(std::string* value) {
  if (value == nullptr || value->empty()) return;
  size_t begin = value->size() - 1u;
  while (begin > 0 &&
         (static_cast<unsigned char>((*value)[begin]) & 0xc0u) == 0x80u) {
    --begin;
  }
  value->erase(begin);
}

std::string TruncateUtf8(const std::string& value, size_t characters) {
  if (characters == 0) return value;
  size_t count = 0;
  for (size_t index = 0; index < value.size(); ++index) {
    if ((static_cast<unsigned char>(value[index]) & 0xc0u) == 0x80u) continue;
    if (count++ == characters) return value.substr(0, index);
  }
  return value;
}

}  // namespace

ArtemisRuntime::ArtemisRuntime(RuntimeLogger* logger)
    : logger_(logger),
      renderer_(&vfs_),
      script_(&vfs_, this),
      audio_(&vfs_),
      http_(&vfs_),
      video_(&vfs_) {
  AETHER_ARTEMIS_DIAG_LOG("ArtemisRuntime constructor body");
  ResetKeyRoles();
}

void ArtemisRuntime::ApplyVolumeSystemVariables() {
  const VariableStore& variables = script_.variables();
  const auto volume = [&](const char* name) {
    return variables.Exists(name) ? variables.Get(name).ToNumber() : 1000.0;
  };
  audio_.SetSystemVolumes(volume("s.bgmvol"), volume("s.sevol"));
  video_.SetVolume(volume("s.videovol"));

  constexpr const char* kEffectGainPrefix = "s.segain.";
  constexpr size_t kEffectGainPrefixLength = 9u;
  const auto apply_effect_gains = [&](const VariableStore::Frame& values) {
    for (const auto& [name, value] : values) {
      if (name.rfind(kEffectGainPrefix, 0) != 0 ||
          name.size() <= kEffectGainPrefixLength) {
        continue;
      }
      audio_.SetEffectSystemGain(name.substr(kEffectGainPrefixLength),
                                 value.ToNumber());
    }
  };
  apply_effect_gains(variables.persistent_values());
  if (!variables.local_values().empty()) {
    apply_effect_gains(variables.local_values().back());
  }
}

size_t ArtemisRuntime::emote_gpu_output_capable_count() const {
  return static_cast<size_t>(std::count_if(
      emote_players_.begin(), emote_players_.end(), [](const auto& item) {
        return SupportsArtemisGpuOutput(item.second.bridge.get());
      }));
}

std::vector<std::string> ArtemisRuntime::native_command_coverage() const {
  std::vector<std::string> result(native_command_coverage_.begin(),
                                  native_command_coverage_.end());
  std::sort(result.begin(), result.end());
  return result;
}

void ArtemisRuntime::Pause() {
  paused_ = true;
  audio_.Pause();
  video_.Pause();
}

void ArtemisRuntime::Resume() {
  paused_ = false;
  audio_.Resume();
  video_.Resume();
}

void ArtemisRuntime::Resize(uint32_t width, uint32_t height) {
  renderer_.Resize(width, height);
  InvalidateSurfaceFrame();
}

void ArtemisRuntime::SetSurfaceSize(uint32_t width, uint32_t height) {
  if (width == 0 || height == 0 ||
      (surface_width_ == width && surface_height_ == height)) {
    return;
  }
  surface_width_ = width;
  surface_height_ = height;
  InvalidateSurfaceFrame();
}

void ArtemisRuntime::DiscardSurfaceFrameCache() {
  std::vector<uint8_t>().swap(surface_frame_);
  surface_source_frame_serial_ = std::numeric_limits<uint64_t>::max();
  surface_frame_dirty_ = true;
}

void ArtemisRuntime::InvalidateSurfaceFrame() {
  surface_frame_dirty_ = true;
}

void ArtemisRuntime::EnsureSurfaceFrame() {
  const uint64_t source_serial = renderer_.frame_serial();
  if (!surface_frame_dirty_ &&
      surface_source_frame_serial_ == source_serial) {
    return;
  }

  const uint32_t output_width = surface_width();
  const uint32_t output_height = surface_height();
  const auto presentation_started = std::chrono::steady_clock::now();
  if (output_width == renderer_.width() &&
      output_height == renderer_.height()) {
    surface_frame_.clear();
  } else if (!BuildArtemisPresentationFrame(
                 renderer_.frame(), renderer_.width(), renderer_.height(),
                 output_width, output_height, &surface_frame_)) {
    surface_frame_.clear();
  }
  UpdateCostAverage(std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() -
                        presentation_started).count(),
                    &presentation_cost_ms_);
  surface_source_frame_serial_ = source_serial;
  surface_frame_dirty_ = false;
  if (surface_frame_serial_ != std::numeric_limits<uint64_t>::max()) {
    ++surface_frame_serial_;
  }
}

const std::vector<uint8_t>& ArtemisRuntime::surface_frame() {
  EnsureSurfaceFrame();
  if (surface_width() == renderer_.width() &&
      surface_height() == renderer_.height()) {
    return renderer_.frame();
  }
  return surface_frame_;
}

uint64_t ArtemisRuntime::surface_frame_serial() {
  EnsureSurfaceFrame();
  return surface_frame_serial_;
}

void ArtemisRuntime::Log(int level, const std::string& subsystem,
                         const std::string& message) const {
  if (logger_ != nullptr) logger_->Log(level, subsystem, message);
}

std::string ArtemisRuntime::AttributeString(const RuntimeTag& tag,
                                            const std::string& name) {
  const auto found = tag.attributes.find(name);
  return found != tag.attributes.end() ? found->second.ToString() : std::string();
}

std::string ArtemisRuntime::EventKey(const std::string& type,
                                     const std::string& id) {
  return Lower(type) + "\x1f" + id;
}

void ArtemisRuntime::BeginNativeDialog(const RuntimeTag& tag) {
  // CommandDialog is guarded while a previous platform dialog is active in
  // all three libraries. Presence (not truthiness) of varname/textfield
  // controls which native controls are shown.
  if (native_dialog_.active) return;
  native_dialog_.active = true;
  native_dialog_.yes_no = tag.attributes.find("varname") != tag.attributes.end();
  native_dialog_.text_field =
      tag.attributes.find("textfield") != tag.attributes.end();
  native_dialog_.title = AttributeString(tag, "title");
  native_dialog_.message = AttributeString(tag, "message");
  native_dialog_.result_variable = AttributeString(tag, "varname");
  native_dialog_.text_variable = AttributeString(tag, "textfield");
  native_dialog_.text.clear();
  const auto size = tag.attributes.find("textfieldsize");
  native_dialog_.maximum_characters =
      size == tag.attributes.end()
          ? 0u
          : static_cast<size_t>(std::max<int64_t>(
                0, std::strtoll(size->second.ToString().c_str(), nullptr, 10)));

  // Native CommandDialog calls CInputBase::Clear before saving status 9.
  native_keys_down_.clear();
  deferred_pointer_key_releases_.clear();
  consumed_pointer_releases_.clear();
  skip_activated_by_pointer_click_.clear();
  deferred_surface_inputs_.clear();
  replaying_deferred_surface_input_ = false;
  pointer_states_.clear();
  pressed_layers_.clear();
  pressed_text_links_.clear();
  ClearTextLinkHover();
  dragged_layers_.clear();
  hovered_layers_.clear();
  renderer_.SetInputWaiting(false);
  const std::string request =
      "title=" + FormEncode(native_dialog_.title) +
      "&message=" + FormEncode(native_dialog_.message) +
      "&yes_no=" + (native_dialog_.yes_no ? "1" : "0") +
      "&text_field=" + (native_dialog_.text_field ? "1" : "0") +
      "&maximum_characters=" +
      std::to_string(native_dialog_.maximum_characters);
  native_dialog_.platform_owned =
      logger_ != nullptr && logger_->PlatformRequest("dialog", request);
  if (!native_dialog_.platform_owned) {
    // Headless hosts keep a deterministic in-frame fallback. The production
    // host follows CDialog::Init and owns the focusable platform modal.
    renderer_.ShowNativeDialog(native_dialog_.title, native_dialog_.message,
                               native_dialog_.yes_no,
                               native_dialog_.text_field);
  }
  script_.BeginExternalWait("dialog");
}

bool ArtemisRuntime::CompleteDialog(int result, const std::string& text) {
  if (!native_dialog_.active) return false;
  native_dialog_.text = text;
  CompleteNativeDialog(result);
  return true;
}

void ArtemisRuntime::CompleteNativeDialog(int result) {
  if (!native_dialog_.active) return;
  const NativeDialogState completed = native_dialog_;
  native_dialog_ = NativeDialogState{};
  if (!completed.result_variable.empty()) {
    script_.variables().Set(completed.result_variable,
                            Value(static_cast<int64_t>(result)));
  }
  if (!completed.text_variable.empty()) {
    script_.variables().Set(
        completed.text_variable,
        Value(TruncateUtf8(completed.text, completed.maximum_characters)));
  }
  // OnFinishDialog clears input, dismisses the platform view, then performs
  // RewindStatus in libartemis, compatible, and compatible-v2.
  native_keys_down_.clear();
  deferred_pointer_key_releases_.clear();
  consumed_pointer_releases_.clear();
  skip_activated_by_pointer_click_.clear();
  deferred_surface_inputs_.clear();
  replaying_deferred_surface_input_ = false;
  pointer_states_.clear();
  pressed_layers_.clear();
  pressed_text_links_.clear();
  ClearTextLinkHover();
  dragged_layers_.clear();
  hovered_layers_.clear();
  if (!completed.platform_owned) renderer_.HideNativeDialog();
  ResumeExternalWaitAndDispatchEvents("dialog");
}

bool ArtemisRuntime::HandleNativeDialogInput(const RuntimeInput& input) {
  if (!native_dialog_.active) return false;
  if (input.type == RuntimeInputType::kText && native_dialog_.text_field &&
      input.codepoint >= 0x20u && input.codepoint != 0x7fu &&
      (native_dialog_.maximum_characters == 0 ||
       Utf8CharacterCount(native_dialog_.text) <
           native_dialog_.maximum_characters)) {
    AppendUtf8(input.codepoint, &native_dialog_.text);
    renderer_.UpdateNativeDialogText(native_dialog_.text);
    return true;
  }
  if (input.type == RuntimeInputType::kKeyDown) {
    const int64_t key = NormalizeNativeKey(input.key);
    if (key == 8 && native_dialog_.text_field) {
      PopUtf8(&native_dialog_.text);
      renderer_.UpdateNativeDialogText(native_dialog_.text);
    } else if (key == 13) {
      CompleteNativeDialog(1);
    } else if (key == 27) {
      CompleteNativeDialog(0);
    }
    return true;
  }
  if (input.type == RuntimeInputType::kBack) {
    CompleteNativeDialog(0);
    return true;
  }
  if (input.type == RuntimeInputType::kPointerUp && input.button == 0) {
    const int choice = renderer_.NativeDialogChoiceAt(input.x, input.y);
    if (choice >= 0) CompleteNativeDialog(choice);
    return true;
  }
  // Modal dialogs consume every pointer/key event until their callback.
  return true;
}

bool ArtemisRuntime::ConfigureLayerEvent(const RuntimeTag& tag) {
  const std::string id = AttributeString(tag, "id");
  const std::string type = Lower(AttributeString(tag, "type"));
  const std::string mode = Lower(AttributeString(tag, "mode"));
  if (id.empty()) return true;
  const auto matches = [&](const RuntimeTag& event) {
    const std::string event_id = AttributeString(event, "id");
    const std::string event_type = Lower(AttributeString(event, "type"));
    const bool descendant = event_id == id ||
        (event_id.size() > id.size() && event_id.rfind(id + ".", 0) == 0);
    return descendant && (type.empty() || event_type == type);
  };
  if (mode == "reset" || mode == "delete" || mode == "del") {
    for (auto iterator = layer_events_.begin(); iterator != layer_events_.end();) {
      if (matches(iterator->second)) {
        disabled_layer_events_.erase(iterator->first);
        iterator = layer_events_.erase(iterator);
      } else {
        ++iterator;
      }
    }
    return true;
  }
  if (mode == "enable" || mode == "disable") {
    for (const auto& event : layer_events_) {
      if (!matches(event.second)) continue;
      if (mode == "enable") disabled_layer_events_.erase(event.first);
      else disabled_layer_events_.insert(event.first);
    }
    return true;
  }
  if (!mode.empty() && mode != "init") return true;
  const std::string event_type = type.empty() ? "click" : type;
  const std::string key = EventKey(event_type, id);
  layer_events_[key] = tag;
  disabled_layer_events_.erase(key);
  return true;
}

bool ArtemisRuntime::ConfigureKeyEvent(const RuntimeTag& tag) {
  const int64_t key = static_cast<int64_t>(
      tag.attributes.count("key") != 0 ? tag.attributes.at("key").ToNumber() : 0);
  if (key == 0) return true;
  if (Lower(tag.name) == "delonpush") {
    // CommandSeton removes the key from both native maps. The maps are
    // evaluated through IsDecide (normal release edge) and IsPush
    // (down/repeat state), respectively.
    key_events_.erase(key);
    key_repeat_events_.erase(key);
  } else {
    const auto repeat = tag.attributes.find("keyrepeat");
    const bool key_repeat = repeat != tag.attributes.end() &&
                            repeat->second.ToString() != "0";
    if (key_repeat) key_repeat_events_[key] = tag;
    else key_events_[key] = tag;
  }
  return true;
}

void ArtemisRuntime::ResetKeyRoles() {
  // CArtemisKeyConfig's constructor initializes the mobile-compatible
  // defaults below.  The compatible SO exposes the inserts directly; the
  // main and compatible-v2 constructors build the same three-tree object.
  key_roles_.clear();
  key_roles_[0] = {1};
  key_roles_[1] = {27, 139};
  key_roles_[2] = {8, 27, 139};
  key_roles_[3] = {8, 154};
  key_roles_[4] = {1, 8, 27, 139, 140, 143, 151, 152, 153, 154};
  key_roles_[5] = {151};
  key_roles_[6] = {8, 27, 139};
  key_roles_[7] = {151};
  key_roles_[8] = {153};
  key_roles_[9] = {143};
  key_roles_[10] = {1, 8, 27, 139, 140, 143, 151, 152, 153, 154};
  key_roles_[11] = {8, 27, 139, 140, 143, 151, 152, 153, 154};
  key_roles_[12] = {152};
  key_roles_[13] = {1, 8, 27, 139, 140, 143, 151, 152, 153, 154};
  key_roles_[14] = {140};
  key_roles_[15] = {};
  key_roles_[16] = {};
  native_keys_down_.clear();
  deferred_pointer_key_releases_.clear();
  consumed_pointer_releases_.clear();
  skip_activated_by_pointer_click_.clear();
}

bool ArtemisRuntime::ConfigureKeyRole(const RuntimeTag& tag) {
  const auto role_attribute = tag.attributes.find("role");
  if (role_attribute == tag.attributes.end()) {
    // CommandKeyconfig logs a missing role and returns without failing the
    // script dispatcher in all three native libraries.
    Log(1, "input", "keyconfig requires role");
    return true;
  }
  const int role = std::atoi(role_attribute->second.ToString().c_str());
  std::unordered_set<int64_t>& keys = key_roles_[role];
  keys.clear();  // CKeyConfig::Remove is called before looking up `keys`.
  const auto keys_attribute = tag.attributes.find("keys");
  if (keys_attribute == tag.attributes.end()) return true;

  const std::string value = keys_attribute->second.ToString();
  size_t begin = 0;
  while (begin <= value.size()) {
    const size_t end = value.find(',', begin);
    const std::string item = value.substr(
        begin, end == std::string::npos ? std::string::npos : end - begin);
    keys.insert(static_cast<int64_t>(std::strtoll(item.c_str(), nullptr, 10)));
    if (end == std::string::npos) break;
    begin = end + 1u;
  }
  return true;
}

bool ArtemisRuntime::RoleContainsKey(int role, int64_t key) const {
  const auto found = key_roles_.find(role);
  return found != key_roles_.end() && found->second.find(key) != found->second.end();
}

bool ArtemisRuntime::RoleIsDown(int role) const {
  const auto found = key_roles_.find(role);
  if (found == key_roles_.end()) return false;
  return std::any_of(found->second.begin(), found->second.end(),
                     [&](int64_t key) {
                       return native_keys_down_.find(key) !=
                              native_keys_down_.end();
                     });
}

int64_t ArtemisRuntime::NormalizeNativeKey(int64_t key) {
  // AetherKiri forwards Godot 4 Key values. Printable keys already use their
  // Unicode/ASCII value; special keys carry bit 24 and need conversion to the
  // VK-style integers used by Artemis scripts and CKeyConfig.
  constexpr int64_t kGodotSpecial = int64_t{1} << 24;
  if ((key & kGodotSpecial) == 0) {
    // The public host normalizes KEY_CTRL to Win32 VK_CONTROL (17), whereas
    // all three Android Artemis variants expose it to CKeyConfig as key 140.
    // Keeping 17 made Control miss role 14 and allowed game-defined key 17
    // handlers to run instead of entering the native held skip state.
    if (key == 17) return 140;
    if (key >= 'a' && key <= 'z') return key - 'a' + 'A';
    return key;
  }
  const int64_t code = key & 0x00ffffff;
  switch (code) {
    case 1: return 27;   // Escape
    case 2: return 9;    // Tab
    case 4: return 8;    // Backspace
    case 5:              // Enter
    case 6: return 13;   // Keypad Enter
    case 7: return 45;   // Insert
    case 8: return 46;   // Delete
    case 13: return 36;  // Home
    case 14: return 35;  // End
    case 15: return 37;  // Left
    case 16: return 38;  // Up
    case 17: return 39;  // Right
    case 18: return 40;  // Down
    case 19: return 33;  // Page Up
    case 20: return 34;  // Page Down
    case 21: return 16;  // Shift
    case 22: return 140; // Control
    case 23: return 91;  // Meta
    case 24: return 18;  // Alt
    default:
      if (code >= 33 && code <= 44) return 112 + code - 33;  // F1-F12
      return key;
  }
}

int64_t ArtemisRuntime::PointerButtonKey(int64_t button) {
  if (button < 0 || button > 2) return 0;
  return int64_t{1} << button;  // left=1, right=2, middle=4
}

bool ArtemisRuntime::ConfigureNativeEvent(const RuntimeTag& tag) {
  const std::string command = Lower(tag.name);
  const bool remove = StartsWith(command, "delon");
  if (!remove && !StartsWith(command, "seton")) return false;
  std::string key = remove ? "seton" + command.substr(5u) : command;
  if (key == "setonwindowbutton") {
    key += "\x1f" + AttributeString(tag, "button");
  }
  if (remove) native_events_.erase(key);
  else {
    RuntimeTag event = tag;
    // CScriptBlock retains the caret that parsed a label-only event.  The
    // event can fire much later while a macro or another IET file owns the
    // live caret, but its label is still resolved in the registration file.
    // Keep that otherwise implicit native context in Aether save journals.
    if (AttributeString(event, "file").empty() &&
        !AttributeString(event, "label").empty() &&
        event.attributes.find("__aether_source_file") ==
            event.attributes.end()) {
      event.attributes.emplace("__aether_source_file",
                               Value(script_.current_file()));
    }
    native_events_[key] = std::move(event);
  }
  return true;
}

bool ArtemisRuntime::DispatchNativeEvent(const std::string& name) {
  const auto found = native_events_.find(name);
  return found == native_events_.end() || DispatchEvent(found->second, name);
}

void ArtemisRuntime::FireLuaLifecycle(
    const std::string& name,
    const std::unordered_map<std::string, Value>& parameters) {
  if (script_.lua().EventHandler(name).empty()) return;
  bool handled = false;
  script::LuaError event_error;
  if (!script_.lua().CallEventHandler(
          name, parameters, &handled, &event_error)) {
    Log(1, "lua", name + ": " + event_error.message);
    // All native lifecycle call sites clear a callback that raises an error.
    script_.lua().SetEventHandler(name, "");
  }
}

bool ArtemisRuntime::SetAutoMode(bool enabled, bool force) {
  // CArtemis::SetAutoMode: disabling is always permitted; enabling requires
  // either the command's force flag or CommandAutomode's allow state.
  if (enabled && !force && !automode_allowed_) return true;
  if (automode_enabled_ == enabled) return true;
  automode_enabled_ = enabled;
  automode_deadline_ms_ = 0;
  const auto icon = automode_icons_.find(renderer_.current_message());
  if (icon != automode_icons_.end() && !icon->second.layer.empty() &&
      (!enabled || icon->second.enabled)) {
    renderer_.SetLayerVisible(icon->second.layer, enabled);
  }
  script_.variables().Set("s.status.automode", Value(int64_t{enabled ? 1 : 0}));
  return DispatchNativeEvent(enabled ? "setonautomodein"
                                     : "setonautomodeout");
}

bool ArtemisRuntime::SetCommandSkip(bool enabled, bool force) {
  if (enabled && !force && !command_skip_allowed_) return true;
  if (command_skip_enabled_ == enabled) return true;
  command_skip_enabled_ = enabled;
  script_.variables().Set("s.status.commandskip",
                          Value(int64_t{enabled ? 1 : 0}));
  aetherinternal::translation::SetRuntimeSkipping(
      "artemis", NativeSkipStatusActive());
  return DispatchNativeEvent(enabled ? "setoncommandskipin"
                                     : "setoncommandskipout");
}

bool ArtemisRuntime::SetControlSkip(bool enabled, bool force) {
  if (enabled && !force && !command_skip_allowed_) return true;
  if (control_skip_enabled_ == enabled) return true;
  control_skip_enabled_ = enabled;
  script_.variables().Set("s.status.controlskip",
                          Value(int64_t{enabled ? 1 : 0}));
  aetherinternal::translation::SetRuntimeSkipping(
      "artemis", NativeSkipStatusActive());
  return DispatchNativeEvent(enabled ? "setoncontrolskipin"
                                     : "setoncontrolskipout");
}

bool ArtemisRuntime::NativeSkipStatusActive() const {
  // CArtemis::Execute gates command/control skip with CommandSkip's `allow`
  // byte. Scenario skip is a separate counter and remains effective even
  // while ordinary skip input is disabled.
  return (command_skip_allowed_ &&
          (command_skip_enabled_ || control_skip_enabled_)) ||
         script_.variables().Get("t.sceneskip").ToBoolean();
}

bool ArtemisRuntime::ResumeMissingOpeningWait() {
  const std::string missing = Lower(renderer_.last_missing_surface());
  if (missing.empty()) return false;
  // Only the stock illustrated opening uses the ab_* cut-in family. Keep the
  // fallback out of ordinary scenario playback, where a missing optional
  // layer should remain a visible diagnostic rather than advance the story.
  if (missing.find("evimage/cutin") == std::string::npos ||
      missing.find("ab_") == std::string::npos) {
    renderer_.ClearMissingSurfaceNotice();
    return false;
  }
  const auto is_opening_macro = [](const std::string& path) {
    constexpr char kOpeningMacro[] = "mymacro.iet";
    return path.size() >= sizeof(kOpeningMacro) - 1u &&
           path.compare(path.size() - (sizeof(kOpeningMacro) - 1u),
                        sizeof(kOpeningMacro) - 1u, kOpeningMacro) == 0;
  };
  // The live frame is the authoritative caller. Keep the stack fallback for
  // restored/event carets whose public frame list may contain a saved macro
  // rather than the currently executing document.
  const bool in_opening_macro =
      is_opening_macro(Lower(script_.current_file())) ||
      [&]() {
        const auto stack = script_.GetScriptStack();
        return std::any_of(
            stack.begin(), stack.end(),
            [&](const script::ScriptFrameInfo& frame) {
              const auto found = frame.fields.find("file");
              if (found == frame.fields.end()) return false;
              const std::string file = Lower(found->second.ToString());
              return is_opening_macro(file);
            });
      }();
  if (!in_opening_macro || script_.state() != ScriptRunState::kWaitingForInput) {
    if (!in_opening_macro) renderer_.ClearMissingSurfaceNotice();
    return false;
  }

  renderer_.ClearMissingSurfaceNotice();
  if ((script_.WaitingForReason("text_tween") ||
       script_.WaitingForReason("text_clear_tween")) &&
      renderer_.text_tween_wait_active()) {
    renderer_.FinishTextTweenWait();
    const std::string reason =
        script_.WaitingForReason("text_clear_tween")
            ? "text_clear_tween"
            : "text_tween";
    if (!ResumeExternalWaitAndDispatchEvents(reason)) return false;
  } else {
    renderer_.FinishInputTextTween();
    FireLuaLifecycle("onClickWaitOut");
    script_.ResumeInput();
    notified_input_wait_exit_generation_ =
        script_.input_wait_exit_generation();
  }
  renderer_.SetInputWaiting(false);
  Log(2, "runtime", "Skipped an Artemis opening wait for missing cut-in: " +
                         missing);
  return true;
}

bool ArtemisRuntime::AdvanceNativeSkipStatus() {
  if (!NativeSkipStatusActive() || avoid_active_ ||
      native_ui_mode_ != NativeUiMode::kNormal) {
    return true;
  }

  // STATUS_TRANSITION: all three native Execute variants call
  // CTween::Finish, CStage::Evolution and RewindStatus without waiting for an
  // input edge while command/control/scenario skip is active.
  if (script_.WaitingForReason("transition") &&
      renderer_.transition_active()) {
    renderer_.FinishTransition();
    // All native Artemis Execute variants publish this flag after
    // CTween::Finish -> CStage::Evolution -> RewindStatus.  The stock
    // trans_flag helper uses it to choose its click-skipped cleanup path.
    script_.variables().Set("s.clickskip", Value(int64_t{1}));
    if (renderer_.DrainTransitionCompletion() &&
        !ResumeExternalWaitAndDispatchEvents("transition")) {
      return false;
    }
  }

  if (script_.state() != ScriptRunState::kWaitingForInput) return true;

  // STATUS_CLICK_WAIT: native Execute first finishes an assigned CTextLayer
  // tween, then re-enters the status dispatcher and rewinds the same input
  // wait in the current engine frame. A physical click intentionally needs a
  // second edge; persistent skip does not.
  if ((script_.WaitingForReason("text_tween") ||
       script_.WaitingForReason("text_clear_tween")) &&
      renderer_.text_tween_wait_active()) {
    renderer_.FinishTextTweenWait();
    if (renderer_.DrainTextTweenCompletion()) {
      const std::string reason =
          script_.WaitingForReason("text_clear_tween")
              ? "text_clear_tween"
              : "text_tween";
      if (!ResumeExternalWaitAndDispatchEvents(reason)) return false;
    }
  } else {
    renderer_.FinishInputTextTween();
    FireLuaLifecycle("onClickWaitOut");
    script_.ResumeInput();
    notified_input_wait_exit_generation_ =
        script_.input_wait_exit_generation();
  }
  renderer_.SetInputWaiting(false);
  return true;
}

bool ArtemisRuntime::BeforeScriptNode(const std::string& file, size_t index,
                                     const script::IetNode& node,
                                     VariableStore* variables,
                                     std::string* error) {
  // Native Execute checks the current file/index before Command, excluding
  // the alreadyread command itself. Control skip remains held on unread text.
  if (!already_read_mode_ || node.name == "alreadyread" || file.empty() ||
      node.type == script::IetNodeType::kLabel ||
      node.type == script::IetNodeType::kLua) return true;
  auto& read = script_.read_script_nodes()[file];
  const auto native_index = static_cast<uint32_t>(index);
  const bool was_read = read.find(native_index) != read.end();
  if (!was_read && !skip_unread_ && command_skip_enabled_) {
    const size_t depth = script_.GetScriptStack().size();
    if (!SetCommandSkip(false, false)) {
      if (error != nullptr) *error = last_error_;
      return false;
    }
    if (script_.GetScriptStack().size() != depth) return true;
  }
  read.insert(native_index);
  variables->Set("s.status.alreadyread", Value(int64_t{was_read ? 1 : 0}));
  return true;
}

bool ArtemisRuntime::SetAvoid(bool enabled) {
  if (avoid_active_ == enabled) return true;
  if (enabled && avoid_file_.empty()) return true;

  std::string error;
  if (!renderer_.SetAvoidSurface(enabled ? avoid_file_ : std::string{},
                                 &error)) {
    // Native SetAvoid receives a nullable CSurface from CSurfaceManager::Load
    // and does not turn a missing emergency image into a script error.
    Log(1, "avoid", error);
    return true;
  }
  avoid_active_ = enabled;
  audio_.SetMuted(enabled);
  script_.variables().Set("s.status.avoid",
                          Value(int64_t{enabled ? 1 : 0}));
  for (auto& pointer : pointer_states_) pointer.second.edges.clear();
  pressed_layers_.clear();
  pressed_text_links_.clear();
  ClearTextLinkHover();
  dragged_layers_.clear();
  return true;
}

bool ArtemisRuntime::DispatchRclick() {
  if (rclick_file_.empty()) return true;
  ScriptEngineError script_error;
  if (rclick_active_) {
    if (!script_.LeaveRclick(rclick_file_, rclick_base_depth_,
                             &script_error)) {
      Log(1, "rclick", script_error.message);
      return false;
    }
    return true;
  }
  if (script_.current_file() == rclick_file_) return true;
  if (!script_.BeginRclick(rclick_file_, &script_error)) {
    if (!script_error.message.empty()) {
      Log(1, "rclick", script_error.message);
      return false;
    }
    return true;
  }
  rclick_active_ = true;
  rclick_base_depth_ = script_.stack_depth();
  return true;
}

bool ArtemisRuntime::EnterHide() {
  if (native_ui_mode_ != NativeUiMode::kNormal || !hide_allowed_) return true;
  native_ui_mode_ = NativeUiMode::kHide;
  if (!DispatchNativeEvent("setonhidein")) return false;
  for (const std::string& id : hide_windows_) renderer_.FadeLayer(id, false);
  renderer_.SetInputWaiting(false);
  return true;
}

bool ArtemisRuntime::LeaveHide() {
  if (native_ui_mode_ != NativeUiMode::kHide) return true;
  native_ui_mode_ = NativeUiMode::kNormal;
  if (!DispatchNativeEvent("setonhideout")) return false;
  for (const std::string& id : hide_windows_) renderer_.FadeLayer(id, true);
  renderer_.SetInputWaiting(script_.CanShowWaitGlyph());
  return true;
}

bool ArtemisRuntime::EnterBacklog() {
  if (native_ui_mode_ != NativeUiMode::kNormal || !backlog_allowed_) return true;
  native_ui_mode_ = NativeUiMode::kBacklog;
  if (!DispatchNativeEvent("setonbacklogin")) return false;
  for (const std::string& id : backlog_hide_layers_) {
    renderer_.FadeLayer(id, false);
  }
  const auto icon = backlog_icons_.find(renderer_.current_message());
  if (icon != backlog_icons_.end() && icon->second.enabled &&
      !icon->second.layer.empty()) {
    renderer_.SetLayerVisible(icon->second.layer, true);
  }
  renderer_.SetInputWaiting(false);
  return true;
}

bool ArtemisRuntime::LeaveBacklog() {
  if (native_ui_mode_ != NativeUiMode::kBacklog) return true;
  native_ui_mode_ = NativeUiMode::kNormal;
  if (!DispatchNativeEvent("setonbacklogout")) return false;
  for (const std::string& id : backlog_hide_layers_) {
    renderer_.FadeLayer(id, true);
  }
  const auto icon = backlog_icons_.find(renderer_.current_message());
  if (icon != backlog_icons_.end() && !icon->second.layer.empty()) {
    renderer_.SetLayerVisible(icon->second.layer, false);
  }
  renderer_.SetInputWaiting(script_.CanShowWaitGlyph());
  return true;
}

bool ArtemisRuntime::HandleNativePreDecide(int64_t key) {
  // CArtemis::Execute checks mode-ending roles before its status switch and
  // returns after changing the mode. This consumption is important for keys
  // that are also registered through setonpush (the target game deliberately
  // adds its function keys to roles 10/11/13 for this reason).
  if (automode_enabled_) {
    const int stop_role = automode_stop_by_click_ ? 10 : 11;
    if (RoleContainsKey(stop_role, key)) {
      SetAutoMode(false, true);
      return true;
    }
  }
  if (command_skip_enabled_ && RoleContainsKey(13, key)) {
    SetCommandSkip(false, true);
    return true;
  }

  // The three CArtemis::Execute variants branch around the entire script
  // status dispatcher while avoid is active. Only role 16 can leave it; when
  // inactive, role 15 enters it before any normal input role is considered.
  if (avoid_active_) {
    if (RoleContainsKey(16, key)) SetAvoid(false);
    return true;
  }
  if (!avoid_file_.empty() && RoleContainsKey(15, key)) {
    SetAvoid(true);
    return true;
  }

  return false;
}

bool ArtemisRuntime::HandleNativeStatusDecide(int64_t key) {
  // CArtemis uses status 5 for the native save/load-style overlay page. It is
  // not a ScriptRunState input wait, so the normal role-0 path cannot close
  // it. Consume role 4, restore the status saved before the overlay, and only
  // then dispatch the layer events queued by the native listener.
  if (script_.ScriptStatus() == 5) {
    if (!RoleContainsKey(4, key)) return true;
    script_.RewindStatus();
    renderer_.SetInputWaiting(
        !avoid_active_ && native_ui_mode_ == NativeUiMode::kNormal &&
        script_.CanShowWaitGlyph());
    return DrainPendingLayerEvents();
  }

  if (native_ui_mode_ == NativeUiMode::kHide) {
    if (RoleContainsKey(4, key)) LeaveHide();
    return true;
  }
  if (native_ui_mode_ == NativeUiMode::kBacklog) {
    if (RoleContainsKey(6, key)) {
      LeaveBacklog();
    } else if (RoleContainsKey(7, key)) {
      std::string error;
      if (!renderer_.NavigateBacklog(true, &error) && !error.empty()) {
        Log(1, "backlog", error);
      }
    } else if (RoleContainsKey(8, key)) {
      std::string error;
      if (!renderer_.NavigateBacklog(false, &error) && !error.empty()) {
        Log(1, "backlog", error);
      }
    }
    return true;
  }

  if (rclick_active_ && RoleContainsKey(2, key)) {
    DispatchRclick();
    return true;
  }
  if (rclick_allowed_ && RoleContainsKey(1, key)) {
    DispatchRclick();
    return true;
  }
  if (hide_allowed_ && RoleContainsKey(3, key)) {
    EnterHide();
    return true;
  }
  if (backlog_allowed_ && RoleContainsKey(5, key)) {
    EnterBacklog();
    return true;
  }
  if (!automode_enabled_ && RoleContainsKey(9, key)) {
    SetAutoMode(true, false);
    if (automode_enabled_) return true;
  }
  if (!command_skip_enabled_ && RoleContainsKey(12, key)) {
    SetCommandSkip(true, false);
    if (command_skip_enabled_) return true;
  }

  if (RoleContainsKey(0, key)) {
    if (script_.state() == ScriptRunState::kWaitingForInput) {
      if ((script_.WaitingForReason("text_tween") ||
           script_.WaitingForReason("text_clear_tween")) &&
          renderer_.text_tween_wait_active()) {
        // Native scenario=1/status=1 consumes the first decide by completing
        // CTextLayer::AssignTween. The completion callback advances to the
        // following @; it must not let the same decide cross that boundary.
        renderer_.FinishTextTweenWait();
      } else if (renderer_.FinishInputTextTween()) {
        // CommandAtMark assigns its text tween and then sets status 1. While
        // glyphs are still animating, decide finishes them but leaves the
        // scenario caret on the same @ for the next decide.
      } else {
        FireLuaLifecycle("onClickWaitOut");
        script_.ResumeInput();
        notified_input_wait_exit_generation_ =
            script_.input_wait_exit_generation();
        renderer_.SetInputWaiting(false);
      }
    } else if (script_.state() == ScriptRunState::kStopped) {
      // CArtemis' role-0 decide branch also changes STATUS_STOP back to RUN.
      // ADV templates depend on this indirect path: setonpush records a
      // dummy click in Lua, then onEnterFrame exposes key 124 as IsDecide.
      // Resuming a physical key-1 event directly would leak title/UI clicks;
      // honoring the configured role here preserves the native one-frame
      // translation and resumes only the synthesized key.
      script_.ResumeStopped();
    }
  }
  return false;
}

void ArtemisRuntime::DispatchNativeKeyRelease(int64_t key,
                                              bool suppress_status_decide,
                                              bool synthetic_source,
                                              int64_t pointer_id) {
  const ScriptRunState state_before = script_.state();
  // The desktop and touch hosts expose a primary pointer release as
  // VK_LBUTTON. ADV templates commonly stop command skip from a deferred Lua
  // setonpush callback instead of putting that key in role 13, which leaves
  // one or more scenario frames free to advance before the callback runs.
  // Native players stop skip on the physical click itself. Keep delivering
  // the game's setonpush callback so its button state is refreshed, but do
  // not translate the same edge into a scenario decide below.
  const bool skip_started_by_pointer_click =
      skip_activated_by_pointer_click_.erase(pointer_id) != 0;
  const bool pointer_stopped_skip =
      command_skip_enabled_ && !synthetic_source && key == 1 &&
      !skip_started_by_pointer_click;
  if (pointer_stopped_skip) SetCommandSkip(false, true);
  // A layer click is evaluated before the matching pointer-key release.  If
  // that click just enabled Auto, the same physical release must not also be
  // interpreted as role 10 and immediately disable it.  Native CLayer owns
  // this release for mode-ending decisions, while setonpush still observes
  // the edge below so the game's event filter keeps its normal ordering.
  const bool consumed =
      !suppress_status_decide && HandleNativePreDecide(key);
  // A pointer tap that was queued while a synchronous load/transition was in
  // progress can be replayed after the script has left its scenario input
  // wait (RUNNING, EXTERNAL, or STOPPED).  There is no active scenario wait
  // for an unowned pointer edge in those states; dispatching its setonpush
  // callback would re-enter the just-finished dialog caret and strand the
  // save/load page.  The release that opened a dialog is still observed while
  // the script was in its input wait, and layer-owned clicks pass through
  // below (they set suppress_status_decide), as do keyboard and synthetic
  // releases.
  bool visible_script_modal = false;
  if (state_before == ScriptRunState::kStopped &&
      native_ui_mode_ == NativeUiMode::kNormal) {
    for (const auto& item : layer_events_) {
      const RuntimeTag& event = item.second;
      if (Lower(AttributeString(event, "name")) != "dlg" ||
          Lower(AttributeString(event, "type")) != "click") {
        continue;
      }
      if (renderer_.IsLayerVisible(AttributeString(event, "id"))) {
        visible_script_modal = true;
        break;
      }
    }
  }
  const bool stale_unowned_pointer_release =
      !suppress_status_decide && !synthetic_source && key == 1 &&
      state_before != ScriptRunState::kWaitingForInput &&
      script_.ScriptStatus() != 5 &&
      !(state_before == ScriptRunState::kStopped &&
        native_ui_mode_ == NativeUiMode::kNormal && !visible_script_modal &&
        !script_.lua().EventHandler("onEnterFrame").empty());
  if (!consumed) {
    const auto event = key_events_.find(key);
    if (event != key_events_.end() && !stale_unowned_pointer_release) {
      if (!synthetic_source && !pointer_stopped_skip) {
        // ADV templates commonly translate this real release into a dummy
        // role-0 decide from the following onEnterFrame callback. Remember
        // the status that owned the release so that delayed edge cannot cross
        // a different STOP reached later in this script frame.
        pending_setonpush_release_ = true;
        pending_setonpush_release_frame_ =
            static_cast<uint64_t>(script_.FrameNumber());
        pending_setonpush_release_state_ = state_before;
      }
      DispatchEvent(event->second, "setonpush");
    }
    if (!suppress_status_decide && !pointer_stopped_skip &&
        !stale_unowned_pointer_release) {
      HandleNativeStatusDecide(key);
    }
  }
}

void ArtemisRuntime::SetNativeKey(int64_t key, bool down,
                                  bool defer_release, int64_t pointer_id) {
  key = NormalizeNativeKey(key);
  if (key == 0) return;
  const bool was_down = native_keys_down_.find(key) != native_keys_down_.end();
  if (down) native_keys_down_.insert(key);
  else native_keys_down_.erase(key);
  script_.SetKey(key, down, false);

  const bool control_down = RoleIsDown(14);
  if (control_down != control_skip_enabled_) {
    SetControlSkip(control_down, false);
  }

  if (down) {
    // IsPush is true for the native input states 1 (initial down) and 3
    // (repeat). Repeated host key-down events therefore intentionally fire
    // keyrepeat callbacks even though the key is already in the down set.
    if (!avoid_active_) {
      const auto event = key_repeat_events_.find(key);
      if (event != key_repeat_events_.end()) {
        DispatchEvent(event->second, "setonpush");
      }
    }
    return;
  }

  if (was_down) {
    if (defer_release) {
      // CArtemis samples one native key-release state per host frame.  Keep
      // the first release for a key in this frame; mouse and touch pointers
      // share the global VK_LBUTTON state, so deduplicating by pointer would
      // still replay a confirmation click when a host switches pointer IDs
      // during the same frame.
      const auto already_queued = std::find_if(
          deferred_pointer_key_releases_.begin(),
          deferred_pointer_key_releases_.end(),
          [&](const DeferredPointerKeyRelease& release) {
            return release.key == key;
          });
      if (already_queued != deferred_pointer_key_releases_.end()) return;
      deferred_pointer_key_releases_.push_back({key, pointer_id});
    } else {
      DispatchNativeKeyRelease(key);
    }
  }
}

std::string ArtemisRuntime::HitEvent(const std::string& type, double x,
                                     double y) const {
  const std::vector<std::string> hits = renderer_.HitTest(x, y);
  for (const std::string& id : hits) {
    const std::string key = EventKey(type, id);
    if (layer_events_.find(key) != layer_events_.end() &&
        disabled_layer_events_.find(key) == disabled_layer_events_.end()) {
      return id;
    }
  }
  return {};
}

std::vector<RuntimeUiTarget> ArtemisRuntime::click_targets() const {
  std::vector<RuntimeUiTarget> result;
  for (const auto& item : layer_events_) {
    if (disabled_layer_events_.find(item.first) != disabled_layer_events_.end()) {
      continue;
    }
    if (Lower(AttributeString(item.second, "type")) != "click") continue;
    RuntimeUiTarget target;
    target.id = AttributeString(item.second, "id");
    if (renderer_.GetLayerBounds(target.id, &target.left, &target.top,
                                 &target.width, &target.height)) {
      target.has_hit_point =
          renderer_.GetLayerHitPoint(target.id, &target.hit_x, &target.hit_y);
      const auto hits = renderer_.HitTest(target.left + target.width * 0.5,
                                          target.top + target.height * 0.5);
      target.center_hit =
          std::find(hits.begin(), hits.end(), target.id) != hits.end();
      result.push_back(std::move(target));
    }
  }
  std::sort(result.begin(), result.end(), [](const RuntimeUiTarget& left,
                                             const RuntimeUiTarget& right) {
    return left.id < right.id;
  });
  return result;
}

bool ArtemisRuntime::DispatchEvent(const RuntimeTag& event,
                                   const std::string& type, double x,
                                   double y) {
  const int native_status = script_.ScriptStatus();
  const bool native_layer_event_wait =
      native_status == 2 || native_status > 4;
  if (IsLayerEventType(type) &&
      script_.state() == ScriptRunState::kWaitingForExternal &&
      (native_layer_event_wait || !script_.ScriptWaitReason().empty())) {
    // LayerEventListener in all three native libraries copies the complete
    // CScriptBlock into its pending deque for status 2 or >4. RewindStatus
    // restores the interrupted caret before dispatching those blocks. A menu
    // caret may retain STATUS_EXTERNAL after its transition has completed,
    // but with no wait reason it is already interactive; do not queue its
    // buttons forever in that inert status.
    pending_layer_events_.push_back({event, type, x, y});
    last_input_debug_ += " queued=1";
    return true;
  }
  std::unordered_map<std::string, Value> parameters = event.attributes;
  parameters.erase("__aether_source_file");
  parameters["x"] = Value(x);
  parameters["y"] = Value(y);
  bool handled = false;
  std::string event_error;
  const std::string event_name =
      type == "setonpush" ? type
      : (type == "soundfinish" ? "setonsoundfinish"
      : (type == "videofinish" ? "setonvideofinish"
      : (StartsWith(type, "seton") ? type : "lyevent")));
  if (event_name == "lyevent") {
    last_input_debug_ +=
        " event=" + type + ":" + AttributeString(event, "name") + "/" +
        AttributeString(event, "key");
  }
  if (!script_.FireEvent(event_name, parameters, &handled, &event_error)) {
    last_error_ = event_error;
    Log(4, "event", last_error_);
    return false;
  }
  last_input_debug_ += " filterHandled=" + std::to_string(handled ? 1 : 0);
  if (handled) return true;

  std::string handler = Lower(AttributeString(event, "handler"));
  last_input_debug_ += " handler=" + handler;
  RuntimeTag resolved_event = event;
  std::string file = AttributeString(resolved_event, "file");
  const std::string label = AttributeString(event, "label");
  if (file.empty() && !label.empty()) {
    const auto source = event.attributes.find("__aether_source_file");
    if (source != event.attributes.end() && !source->second.ToString().empty()) {
      file = source->second.ToString();
      resolved_event.attributes["file"] = Value(file);
    }
  }
  if (!file.empty() || !label.empty()) {
    const auto call = event.attributes.find("call");
    const std::string target =
        call != event.attributes.end() && call->second.ToString() != "0"
            ? "call"
            : "jump";
    last_input_debug_ += " target=" + target + ":" + file + "#" + label;
  }
  if (!script_.DispatchEvent(resolved_event, &event_error)) {
    last_error_ = event_error;
    Log(4, "event", last_error_);
    return false;
  }
  return true;
}

bool ArtemisRuntime::DrainPendingLayerEvents() {
  if (pending_layer_events_.empty()) return true;
  std::deque<PendingLayerEvent> pending = std::move(pending_layer_events_);
  pending_layer_events_.clear();
  // Native RewindStatus walks the deque from back to front. DispatchEvent
  // pushes event carets, so the resulting stack executes them in original
  // arrival order.
  for (auto event = pending.rbegin(); event != pending.rend(); ++event) {
    if (!DispatchEvent(event->event, event->type, event->x, event->y)) {
      return false;
    }
  }
  return true;
}

bool ArtemisRuntime::ResumeExternalWaitAndDispatchEvents(
    const std::string& reason) {
  return !script_.ResumeExternalWait(reason) || DrainPendingLayerEvents();
}

bool ArtemisRuntime::Open(const std::filesystem::path& game_root,
                          const std::string& startup_script,
                          const std::string& platform) {
  AETHER_ARTEMIS_DIAG_LOG("Open begin");
  for (const PendingRuntimeCommand& pending : pending_runtime_commands_) {
    for (const std::string& surface : pending.surfaces) {
      renderer_.UnbindSurface(surface);
    }
  }
  pending_runtime_commands_.clear();
  completing_renderer_command_ = false;
  surface_barrier_chain_active_ = false;
  defer_zero_wait_tween_frame_ = false;
  transition_input_blocked_until_tick_ = false;
  deferred_surface_inputs_.clear();
  replaying_deferred_surface_input_ = false;
  last_error_.clear();
  last_input_debug_.clear();
  audio_.ResetSystemVolumes();
  video_.SetVolume(1000.0);
  pending_setonpush_release_ = false;
  pending_setonpush_release_frame_ = 0;
  pending_setonpush_release_state_ = ScriptRunState::kIdle;
  native_command_coverage_.clear();
  debug_mode_ = 0;
  debug_level_ = 0;
  debug_server_port_ = 0;
  debug_server_root_.clear();
  automode_icons_.clear();
  backlog_icons_.clear();
  rclick_active_ = false;
  rclick_base_depth_ = 0;
  native_dialog_ = NativeDialogState{};
  native_sliders_.clear();
  dragged_sliders_.clear();
  purchase_pending_ = false;
  purchase_result_variable_.clear();
  call_native_pending_ = false;
  call_native_result_variable_.clear();
  emote_layers_.clear();
  emote_players_.clear();
  retired_emote_handles_.clear();
  retired_emote_handle_order_.clear();
  emote_player_templates_.clear();
  emote_player_template_order_.clear();
  {
    std::lock_guard<std::mutex> lock(emote_materialize_mutex_);
    emote_materialized_files_.clear();
  }
  emote_templates_prewarm_attempted_ = false;
  next_emote_handle_ = 1;
  emote_render_submitted_count_ = 0;
  emote_render_completed_count_ = 0;
  emote_render_active_completed_count_ = 0;
  emote_scene_render_interval_ms_ = kEmoteRenderIntervalMs;
  emote_scene_render_accumulator_ms_ = 0;
  emote_render_cost_ms_ = 0.0;
  emote_create_cost_ms_ = 0.0;
  emote_create_max_cost_ms_ = 0.0;
  emote_cache_clone_cost_ms_ = 0.0;
  emote_materialize_cost_ms_ = 0.0;
  emote_sdk_create_cost_ms_ = 0.0;
  emote_template_seed_cost_ms_ = 0.0;
  emote_template_hit_count_ = 0;
  emote_template_miss_count_ = 0;
  emote_gpu_batch_cost_ms_ = 0.0;
  renderer_.HideNativeDialog();
  renderer_.ClearMissingSurfaceNotice();
  // Match native SaveDataPath semantics. AetherKiri maps that path into the
  // selected game's directory; an explicit SAVEPATH remains a child path,
  // while a missing SAVEPATH means the game root itself.
  vfs_.SetWritableRoot(save_in_game_directory_
                           ? std::filesystem::path{}
                           : writable_root_);
  storage::PfError storage_error;
  if (!vfs_.Mount(game_root, {}, &storage_error)) {
    last_error_ = storage_error.message;
    Log(4, "storage", last_error_);
    return false;
  }
  AETHER_ARTEMIS_DIAG_LOG("Open mounted");
  std::vector<uint8_t> config_bytes;
  ArtemisConfig mounted_config;
  std::string config_error;
  if (vfs_.ReadAll("system.ini", &config_bytes, &storage_error) &&
      ArtemisConfig::Parse(
          std::string(reinterpret_cast<const char*>(config_bytes.data()),
                      config_bytes.size()),
          platform, &mounted_config, &config_error)) {
    if (save_in_game_directory_) {
      const std::filesystem::path legacy_root =
          UsesApplicationLocalSavePath(mounted_config)
              ? PerGameWritableRoot(writable_root_, vfs_.root())
              : writable_root_;
      const bool native_root_save =
          mounted_config.values.find("SAVEPATH") ==
              mounted_config.values.end() ||
          mounted_config.save_path.empty();
      const std::string legacy_save_path =
          native_root_save ? "savedata" : mounted_config.save_path;
      size_t migrated_files = 0;
      const auto migrate = [&](const std::filesystem::path& source_root,
                               const std::string& source_path) {
        size_t copied = 0;
        std::string migration_error;
        if (!MigrateLegacySaveTree(
                source_root, source_path, vfs_.root(),
                mounted_config.save_path, &copied, &migration_error)) {
          Log(1, "storage", migration_error);
        } else {
          migrated_files += copied;
        }
      };
      migrate(legacy_root, legacy_save_path);
      // The immediately preceding AetherKiri build already wrote below the
      // game, but inherited the non-native "savedata" default. Flatten that
      // tree non-destructively when the package did not request a subfolder.
      if (native_root_save) migrate(vfs_.root(), "savedata");
      // Some Artemis menu scripts resolve save filenames relative to the game
      // root even when SAVEPATH names the on-disk subdirectory. Mirror the
      // native files into the root so both forms remain discoverable.
      if (!native_root_save) migrate(vfs_.root(), mounted_config.save_path);
      if (migrated_files != 0) {
        Log(2, "storage",
            "Migrated " + std::to_string(migrated_files) +
                " Artemis save file(s) into the game directory");
      }
    } else if (!writable_root_.empty() &&
               UsesApplicationLocalSavePath(mounted_config)) {
      vfs_.SetWritableRoot(PerGameWritableRoot(writable_root_, vfs_.root()));
    }
  }
  if (save_in_game_directory_) vfs_.SetWritableRoot(vfs_.root());
  AETHER_ARTEMIS_DIAG_LOG("Open config handled");
  if (!vfs_.writable_root().empty()) {
    std::filesystem::path relative_save_path;
    if (!NormalizeRelativeSavePath(mounted_config.save_path,
                                   &relative_save_path)) {
      last_error_ = "unsafe Artemis SAVEPATH: " + mounted_config.save_path;
      Log(4, "storage", last_error_);
      return false;
    }
    std::error_code directory_error;
    std::filesystem::create_directories(
        vfs_.writable_root() / relative_save_path, directory_error);
    if (directory_error) {
      last_error_ = "unable to create Artemis save directory: " +
                    directory_error.message();
      Log(4, "storage", last_error_);
      return false;
    }
  }
  ScriptEngineError script_error;
  AETHER_ARTEMIS_DIAG_LOG("Open before Boot");
  if (!script_.Boot(platform, &script_error)) {
    last_error_ = script_error.file + ":" + std::to_string(script_error.line) +
                  ": " + script_error.message;
    Log(4, "script", last_error_);
    return false;
  }
  AETHER_ARTEMIS_DIAG_LOG("Open after Boot");
  Resize(script_.config().width, script_.config().height);
  if (!startup_script.empty() && startup_script != script_.config().boot &&
      !script_.Start(startup_script, {}, &script_error)) {
    last_error_ = script_error.file + ":" + std::to_string(script_error.line) +
                  ": " + script_error.message;
    Log(4, "script", last_error_);
    return false;
  }
  const ScriptRunState state = script_.Step(250000, &script_error);
  AETHER_ARTEMIS_DIAG_LOG("Open after Step");
  if (state == ScriptRunState::kError) {
    last_error_ = script_error.file + ":" + std::to_string(script_error.line) +
                  ": " + script_error.message;
    Log(4, "script", last_error_);
    return false;
  }
  ApplyVolumeSystemVariables();
  notified_input_wait_exit_generation_ =
      script_.input_wait_exit_generation();
  renderer_.SetInputWaiting(script_.CanShowWaitGlyph());
  if (script_.ZeroDurationWaitPrecedesTween()) {
    defer_zero_wait_tween_frame_ = true;
  } else {
    renderer_.Update(0);
  }
  opened_ = true;
  Log(2, "runtime", "Artemis game initialized; script state=" +
                         std::to_string(static_cast<int>(state)));
  return true;
}

bool ArtemisRuntime::ShouldJournal(const std::string& command) {
  static const std::unordered_set<std::string> excluded = {
      "",          "@",           "save",       "load",
      "loadexit",  "file",        "savess",     "lysave",
      "autosave",  "flip",        "trans",      "var",
      "debug",     "debugprint",   "wait",       "stop",
      "exit",      "dialog",      "callnative", "httpget",
      "httppost",  "purchase",     "openbrowser", "video",
      "exec",      "skip",         "alreadyread", "hide",
      "rclick",    "mouse",        "caption"};
  return excluded.find(command) == excluded.end() &&
         !IsTransientAudioCommand(command);
}

bool ArtemisRuntime::IsTransientAudioCommand(const std::string& command) {
  return command == "splay" || command == "sxfade" ||
         command == "sstop" || command == "sfade" ||
         command == "sfadein" || command == "sfadeout" ||
         command == "span" || command == "seplay" ||
         command == "sestop" || command == "sefade" ||
         command == "sefadein" || command == "sefadeout" ||
         command == "sepan";
}

void ArtemisRuntime::JournalCommand(const RuntimeTag& tag) {
  runtime_journal_.push_back(tag);
  constexpr size_t kMaximumChronologicalJournalEntries = 4096u;
  if (runtime_journal_.size() < kMaximumChronologicalJournalEntries ||
      runtime_journal_.size() % kMaximumChronologicalJournalEntries != 0u) {
    return;
  }

  std::vector<RuntimeTag> compacted;
  std::string compact_error;
  if (!ArtemisStateCodec::CompactRuntimeJournal(
          runtime_journal_, &compacted, &compact_error)) {
    Log(1, "save", "could not compact runtime journal: " + compact_error);
    return;
  }
  // CompactRuntimeJournal uses the same native CSaveData graph that is
  // authoritative after an Encode/Decode round trip. Swap with a fresh vector
  // so the chronological buffer's old capacity is returned as well.
  runtime_journal_.swap(compacted);
}

void ArtemisRuntime::JournalTweenLayerDeletions() {
  for (const std::string& id : renderer_.DrainTweenLayerDeletions()) {
    if (restoring_state_) continue;
    // Native delete-tween callbacks run CommandLydel, which removes the
    // complete subtree from CSaveData as well as from the displayed stage.
    RuntimeTag removed;
    removed.name = "lydel";
    removed.attributes.emplace("id", Value(id));
    JournalCommand(removed);
  }
}

bool ArtemisRuntime::IsPersistentBgmCommand(const std::string& command) {
  return command == "splay" || command == "sxfade";
}

void ArtemisRuntime::UpdatePersistentBgmJournal(const RuntimeTag& tag) {
  const std::string command = Lower(tag.name);
  auto active = std::find_if(
      runtime_journal_.begin(), runtime_journal_.end(),
      [](const RuntimeTag& saved) {
        return IsPersistentBgmCommand(Lower(saved.name));
      });
  const auto remove_active = [&] {
    runtime_journal_.erase(
        std::remove_if(runtime_journal_.begin(), runtime_journal_.end(),
                       [](const RuntimeTag& saved) {
                         return IsPersistentBgmCommand(Lower(saved.name));
                       }),
        runtime_journal_.end());
  };

  if (IsPersistentBgmCommand(command)) {
    remove_active();
    // Native CommandSplay/CommandSxfade clear CSaveData field 28 only for
    // the literal loop="0" case. Missing loop means a persistent BGM.
    if (AttributeString(tag, "loop") != "0") runtime_journal_.push_back(tag);
    return;
  }
  if (command == "sstop") {
    remove_active();
    return;
  }
  if (active == runtime_journal_.end()) return;
  if (command == "sfade" || command == "sfadein") {
    const auto gain = tag.attributes.find("gain");
    active->attributes["gain"] =
        gain == tag.attributes.end() ? Value(int64_t{1000}) : gain->second;
  } else if (command == "sfadeout") {
    active->attributes["gain"] = Value(int64_t{0});
  } else if (command == "span") {
    const auto pan = tag.attributes.find("pan");
    active->attributes["pan"] =
        pan == tag.attributes.end() ? Value(int64_t{0}) : pan->second;
  }
}

bool ArtemisRuntime::SaveStateFile(const std::string& file,
                                   std::string* error) {
  if (file.empty()) {
    if (error != nullptr) *error = "Artemis save requires a file";
    return false;
  }
  // CSaveData::Save invokes onSave with the logical file before it captures
  // the serializer graph, allowing the callback to mutate saved variables.
  FireLuaLifecycle("onSave", {{"file", Value(file)}});
  ArtemisStateSnapshot snapshot;
  if (!script_.CaptureState(&snapshot, error)) return false;
  snapshot.runtime_journal = runtime_journal_;
  snapshot.runtime_journal.push_back(CaptureRuntimeStateTag());
  renderer_.CaptureNativeBacklog(&snapshot);
  std::vector<uint8_t> bytes;
  if (!ArtemisStateCodec::Encode(snapshot, &bytes, error)) return false;
  storage::PfError storage_error;
  if (!vfs_.WriteAll(script_.SaveLogicalPath(file), bytes, &storage_error)) {
    if (error != nullptr) *error = storage_error.message;
    return false;
  }
  // CommandSave passes both trailing flags as true to native
  // CSaveData::Save(file, true, true), which writes the ordinary BOWS graph
  // and then persists the separate g.* variable store.
  return script_.SavePersistentVariables(error);
}

bool ArtemisRuntime::RestoreRuntimeJournal(
    const ArtemisStateSnapshot& snapshot, std::string* error) {
  // CSaveData::Deserialize clears the two active skip bytes after restoring
  // the saved graph. Preserve their pre-load values only so the matching
  // native "out" events can be dispatched once the saved handlers exist.
  const bool command_skip_was_enabled = command_skip_enabled_;
  const bool control_skip_was_enabled = control_skip_enabled_;
  RuntimeTag reset;
  reset.name = "reset";
  std::string subsystem_error;
  layer_events_.clear();
  disabled_layer_events_.clear();
  sound_events_.clear();
  video_events_.clear();
  key_events_.clear();
  key_repeat_events_.clear();
  ResetKeyRoles();
  native_events_.clear();
  deferred_surface_inputs_.clear();
  replaying_deferred_surface_input_ = false;
  pointer_states_.clear();
  pressed_layers_.clear();
  pressed_text_links_.clear();
  ClearTextLinkHover();
  dragged_layers_.clear();
  hovered_layers_.clear();
  pending_layer_events_.clear();
  rclick_active_ = false;
  rclick_base_depth_ = 0;
  avoid_active_ = false;
  avoid_file_.clear();
  avoid_window_button_ = 0;
  hide_windows_.clear();
  backlog_hide_layers_.clear();
  native_ui_mode_ = NativeUiMode::kNormal;
  native_dialog_ = NativeDialogState{};
  call_native_pending_ = false;
  call_native_result_variable_.clear();
  renderer_.HideNativeDialog();
  audio_.SetMuted(false);
  video_.Clear();
  if (!renderer_.Execute(reset, &script_.variables(), &subsystem_error)) {
    if (error != nullptr) *error = subsystem_error;
    return false;
  }
  // CSaveData replaces the native stage graph during Deserialize. Any
  // CEmotePlayerProxy retained by the previous stage is no longer attached to
  // a visible CEmoteSurface, even if Lua still owns another reference to it.
  std::vector<uint64_t> attached_emote_players;
  attached_emote_players.reserve(emote_players_.size());
  for (const auto& [handle, player] : emote_players_) {
    if (player.attached || player.surface_reference_owned) {
      attached_emote_players.push_back(handle);
    }
  }
  for (const uint64_t handle : attached_emote_players) {
    DetachEmotePlayer(handle);
  }
  emote_layers_.clear();
  if (!renderer_.RestoreNativeBacklog(snapshot, &subsystem_error)) {
    if (error != nullptr) *error = subsystem_error;
    return false;
  }

  const auto normalize_legacy_lua_tag = [](const RuntimeTag& source) {
    RuntimeTag normalized = source;
    if (Lower(normalized.name) == "__aether_restore_runtime_state") {
      return normalized;
    }
    for (auto iterator = normalized.attributes.begin();
         iterator != normalized.attributes.end();) {
      if (iterator->second.is_bool() && !iterator->second.ToBoolean()) {
        iterator = normalized.attributes.erase(iterator);
      } else {
        ++iterator;
      }
    }
    return normalized;
  };
  const std::vector<RuntimeTag>& restore_commands = snapshot.runtime_journal;
  restoring_state_ = true;
  bool restored = true;
  for (const auto& saved_command : restore_commands) {
    const RuntimeTag command = normalize_legacy_lua_tag(saved_command);
    // A completed CDialog is not part of the serialized stage. Older
    // Older runtime saves could contain the command because the replay
    // journal used to retain every dialog that had ever opened; replaying one
    // resurrected name/confirmation prompts long after their callbacks had
    // completed.
    const std::string name = Lower(command.name);
    // Native CommandVideo stores only id-bearing layer videos in
    // CSaveData's per-layer command map. An id-less video is the independent
    // fullscreen activity player and is never serialized. Older
    // Older saves retained those completed startup movies in the
    // generic journal, so discard them while restoring as well as when
    // producing new saves.
    if ((IsTransientAudioCommand(name) &&
         !IsPersistentBgmCommand(name)) ||
        name == "dialog" ||
        (name == "video" &&
         command.attributes.find("id") == command.attributes.end())) {
      continue;
    }
    if (!Execute(command, &script_.variables(), &subsystem_error)) {
      restored = false;
      break;
    }
  }
  restoring_state_ = false;
  if (!restored) {
    if (error != nullptr) {
      *error = subsystem_error.empty() ? "unable to replay Artemis runtime state"
                                        : subsystem_error;
    }
    return false;
  }
  runtime_journal_.clear();
  runtime_journal_.reserve(restore_commands.size());
  for (const RuntimeTag& saved_command : restore_commands) {
    RuntimeTag command = normalize_legacy_lua_tag(saved_command);
    const std::string name = Lower(command.name);
    if ((!IsTransientAudioCommand(name) || IsPersistentBgmCommand(name)) &&
        name != "dialog" &&
        !(name == "video" &&
          command.attributes.find("id") == command.attributes.end()) &&
        name != "__aether_restore_message_state" &&
        name != "__aether_restore_runtime_state") {
      runtime_journal_.push_back(command);
    }
  }
  // command/control skip are live input modes, not save-state properties.
  // libartemis CSaveData::Deserialize explicitly zeros CArtemis+0x51/+0x52
  // and publishes their status-out events after the graph is restored. Also
  // normalize old Aether saves that serialized these flags in the extension.
  command_skip_enabled_ = false;
  control_skip_enabled_ = false;
  script_.variables().Set("s.status.commandskip", Value(int64_t{0}));
  script_.variables().Set("s.status.controlskip", Value(int64_t{0}));
  if (command_skip_was_enabled &&
      !DispatchNativeEvent("setoncommandskipout")) {
    if (error != nullptr) *error = "unable to leave command skip after load";
    return false;
  }
  if (control_skip_was_enabled &&
      !DispatchNativeEvent("setoncontrolskipout")) {
    if (error != nullptr) *error = "unable to leave control skip after load";
    return false;
  }
  renderer_.SetInputWaiting(script_.CanShowWaitGlyph());
  ApplyVolumeSystemVariables();
  renderer_.Update(0);
  return true;
}

bool ArtemisRuntime::RestoreEmoteSurfacesAfterLoad(std::string* error) {
#if !defined(AETHERARTEMIS_EMOTE_BRIDGE) && \
    !defined(AETHERARTEMIS_LIVE2D)
  (void)error;
  return true;
#else
  // Native CEmoteSurface::Clone(true) clones its IEmotePlayer and installs a
  // new CEmotePlayerProxy on the restored surface. The portable save codec
  // restores the ordinary Artemis layer graph instead, so direct Lua-created
  // E-mote surfaces need to be reconstructed from the game's saved logical
  // foreground state after onLoad/loadconv has restored it.
  const bool has_restored_surface = std::any_of(
      emote_layers_.begin(), emote_layers_.end(),
      [&](const auto& item) { return renderer_.HasEmoteLayer(item.first); });
  if (has_restored_surface) {
    return true;
  }

  script::LuaError lua_error;
  Value ignored;
  const bool was_restoring = restoring_state_;
  restoring_state_ = true;
  bool restored = false;
  if (script_.lua().HasFunction("emote.loading")) {
    // Some game packages provide an explicit loader for their E-mote state.
    restored = script_.lua().Call("emote.loading", {}, &ignored, &lua_error);
  } else {
    // Older Artemis packages expose only emote.restore(). That callback clears
    // the Lua-side character cache, while the saved `scr.img.fg` table retains
    // the foreground parameters needed to recreate each E-mote surface. The
    // stock native engine replays those foreground entries as part of its
    // CEmoteSurface restore; do the equivalent when the portable layer graph
    // contains no native E-mote surface.
    restored = true;
    if (script_.lua().HasFunction("emote.restore")) {
      restored = script_.lua().Call("emote.restore", {}, &ignored, &lua_error);
    }
    if (restored) {
      restored = script_.lua().Execute(
          "__aether_restore_emote_surfaces",
          R"LUA(
local foreground = type(scr) == "table" and type(scr.img) == "table"
    and scr.img.fg or nil
if type(emote) == "table" and emote.flag
    and type(emote.fg) == "function"
    and type(fg) == "function" and type(foreground) == "table" then
  for _, entry in pairs(foreground) do
    local parameters = type(entry) == "table" and entry.p or nil
    if type(parameters) == "table" then
      fg(parameters, true)
    end
  end
end
)LUA",
          &lua_error);
    }
  }
  restoring_state_ = was_restoring;
  if (!restored) {
    const std::string message =
        "unable to restore Artemis E-mote surfaces: " + lua_error.message;
    Log(1, "emote", message);
    if (error != nullptr) *error = message;
    return false;
  }
  PublishPendingEmotePlayers();
  renderer_.Update(0);
  Log(2, "emote", "restored saved E-mote surfaces");
  return true;
#endif
}

RuntimeTag ArtemisRuntime::CaptureRuntimeStateTag() const {
  RuntimeTag state;
  state.name = "__aether_restore_runtime_state";
  const auto boolean = [&](const char* name, bool value) {
    state.attributes.emplace(name, Value(static_cast<int64_t>(value)));
  };
  state.attributes.emplace("autosave_mode",
                           Value(static_cast<int64_t>(autosave_mode_)));
  boolean("automode_allowed", automode_allowed_);
  boolean("automode_enabled", automode_enabled_);
  boolean("automode_stop_by_click", automode_stop_by_click_);
  boolean("automode_stop_by_stop", automode_stop_by_stop_);
  state.attributes.emplace("automode_sync_sounds",
                           Value(JoinStrings(automode_sync_sounds_)));
  const uint64_t now = script_.NowMilliseconds();
  state.attributes.emplace(
      "automode_remaining_ms",
      Value(static_cast<int64_t>(
          automode_deadline_ms_ > now ? automode_deadline_ms_ - now : 0u)));
  boolean("command_skip_allowed", command_skip_allowed_);
  boolean("skip_unread", skip_unread_);
  boolean("already_read_mode", already_read_mode_);
  boolean("hide_allowed", hide_allowed_);
  boolean("backlog_allowed", backlog_allowed_);
  state.attributes.emplace("hide_windows",
                           Value(JoinSortedSet(hide_windows_)));
  state.attributes.emplace("backlog_hide_layers",
                           Value(JoinSortedSet(backlog_hide_layers_)));
  state.attributes.emplace("root_layer_order",
                           Value(JoinStrings(renderer_.root_layer_order())));
  boolean("rclick_allowed", rclick_allowed_);
  state.attributes.emplace("rclick_file", Value(rclick_file_));
  state.attributes.emplace("avoid_file", Value(avoid_file_));
  state.attributes.emplace(
      "avoid_window_button",
      Value(static_cast<int64_t>(avoid_window_button_)));
  boolean("avoid_active", avoid_active_);
  state.attributes.emplace("mouse_autohide_ms",
                           Value(mouse_autohide_ms_));
  state.attributes.emplace("use_multi_touch",
                           Value(static_cast<int64_t>(use_multi_touch_)));
  boolean("use_touch_hold", use_touch_hold_);
  state.attributes.emplace("flick_sensitivity",
                           Value(flick_sensitivity_));
  state.attributes.emplace("debug_mode",
                           Value(static_cast<int64_t>(debug_mode_)));
  state.attributes.emplace("debug_level",
                           Value(static_cast<int64_t>(debug_level_)));
  boolean("rclick_active", rclick_active_);
  const size_t rclick_depth =
      rclick_active_ && script_.stack_depth() >= rclick_base_depth_
          ? script_.stack_depth() - rclick_base_depth_
          : 0;
  state.attributes.emplace(
      "rclick_depth", Value(static_cast<int64_t>(rclick_depth)));
  for (const char* handler :
       {"onEnterFrame", "onClickWait", "onClickWaitOut", "onSave",
        "onLoad", "onInputEvent", "onDebugSkipOut"}) {
    state.attributes.emplace(
        std::string("lua_handler.") + handler,
        Value(script_.lua().EventHandler(handler)));
  }
  return state;
}

bool ArtemisRuntime::RestoreRuntimeStateTag(const RuntimeTag& tag) {
  const auto boolean = [&](const char* name, bool fallback) {
    const auto found = tag.attributes.find(name);
    return found == tag.attributes.end() ? fallback
                                         : found->second.ToBoolean();
  };
  const auto number = [&](const char* name, double fallback) {
    const auto found = tag.attributes.find(name);
    return found == tag.attributes.end() ? fallback
                                         : found->second.ToNumber();
  };
  const auto string = [&](const char* name, const std::string& fallback) {
    const auto found = tag.attributes.find(name);
    return found == tag.attributes.end() ? fallback
                                         : found->second.ToString();
  };
  autosave_mode_ = static_cast<int>(
      std::clamp<double>(number("autosave_mode", autosave_mode_), 0, 2));
  automode_allowed_ = boolean("automode_allowed", automode_allowed_);
  automode_enabled_ = boolean("automode_enabled", automode_enabled_);
  automode_stop_by_click_ =
      boolean("automode_stop_by_click", automode_stop_by_click_);
  automode_stop_by_stop_ =
      boolean("automode_stop_by_stop", automode_stop_by_stop_);
  automode_sync_sounds_ =
      SplitComma(string("automode_sync_sounds",
                        JoinStrings(automode_sync_sounds_)));
  const uint64_t remaining = static_cast<uint64_t>(std::max<double>(
      0, number("automode_remaining_ms", 0)));
  automode_deadline_ms_ =
      remaining == 0 ? 0 : script_.NowMilliseconds() + remaining;
  command_skip_allowed_ =
      boolean("command_skip_allowed", command_skip_allowed_);
  skip_unread_ = boolean("skip_unread", skip_unread_);
  already_read_mode_ =
      boolean("already_read_mode", already_read_mode_);
  hide_allowed_ = boolean("hide_allowed", hide_allowed_);
  backlog_allowed_ = boolean("backlog_allowed", backlog_allowed_);
  hide_windows_.clear();
  for (const std::string& id :
       SplitComma(string("hide_windows", std::string{}))) {
    hide_windows_.insert(id);
  }
  backlog_hide_layers_.clear();
  for (const std::string& id :
       SplitComma(string("backlog_hide_layers", std::string{}))) {
    backlog_hide_layers_.insert(id);
  }
  rclick_allowed_ = boolean("rclick_allowed", rclick_allowed_);
  rclick_file_ = string("rclick_file", rclick_file_);
  avoid_file_ = string("avoid_file", avoid_file_);
  avoid_window_button_ =
      static_cast<int>(number("avoid_window_button", avoid_window_button_));
  mouse_autohide_ms_ =
      static_cast<int64_t>(number("mouse_autohide_ms", mouse_autohide_ms_));
  use_multi_touch_ =
      static_cast<int>(number("use_multi_touch", use_multi_touch_));
  use_touch_hold_ = boolean("use_touch_hold", use_touch_hold_);
  flick_sensitivity_ =
      number("flick_sensitivity", flick_sensitivity_);
  debug_mode_ = static_cast<int>(number("debug_mode", debug_mode_));
  debug_level_ = static_cast<int>(number("debug_level", debug_level_));
  rclick_active_ = boolean("rclick_active", false);
  const size_t restored_rclick_depth = static_cast<size_t>(
      std::max<double>(0, number("rclick_depth", 0)));
  rclick_base_depth_ =
      rclick_active_ && script_.stack_depth() >= restored_rclick_depth
          ? script_.stack_depth() - restored_rclick_depth
          : 0;
  for (const char* handler :
       {"onEnterFrame", "onClickWait", "onClickWaitOut", "onSave",
        "onLoad", "onInputEvent", "onDebugSkipOut"}) {
    const std::string attribute = std::string("lua_handler.") + handler;
    script_.lua().SetEventHandler(handler, string(attribute.c_str(), ""));
  }
  script_.variables().Set(
      "s.status.automode",
      Value(static_cast<int64_t>(automode_enabled_)));
  avoid_active_ = false;
  if (!SetAvoid(boolean("avoid_active", false))) return false;
  renderer_.RestoreRootLayerOrder(
      SplitComma(string("root_layer_order", std::string{})));
  return true;
}

bool ArtemisRuntime::LoadStateFile(const std::string& file,
                                   std::string* error) {
  if (file.empty()) {
    if (error != nullptr) *error = "Artemis load requires a file";
    return false;
  }
  const std::vector<std::string> pre_load_root_order =
      renderer_.root_layer_order();
  std::vector<uint8_t> bytes;
  storage::PfError storage_error;
  if (!vfs_.ReadAll(script_.SaveLogicalPath(file), &bytes, &storage_error)) {
    if (error != nullptr) *error = storage_error.message;
    return false;
  }
  ArtemisStateSnapshot snapshot;
  if (!ArtemisStateCodec::Decode(bytes.data(), bytes.size(), &snapshot,
                                 error)) {
    return false;
  }
  const bool has_saved_bgm =
      std::any_of(snapshot.runtime_journal.begin(),
                  snapshot.runtime_journal.end(),
                  [](const RuntimeTag& command) {
                    return IsPersistentBgmCommand(Lower(command.name));
                  });
  const bool has_saved_root_layer_order =
      std::any_of(snapshot.runtime_journal.begin(),
                  snapshot.runtime_journal.end(),
                  [](const RuntimeTag& command) {
                    return Lower(command.name) ==
                               "__aether_restore_runtime_state" &&
                           command.attributes.find("root_layer_order") !=
                               command.attributes.end();
                  });
  if (!script_.RestoreState(snapshot, error)) return false;
  if (!RestoreRuntimeJournal(snapshot, error)) return false;
  if (!has_saved_root_layer_order) {
    // Native CSaveData replays its saved layer map onto the live stage. Old
    // Aether saves reset the stage instead, so map-key order could raise a
    // persistent transition/background root above the restored scene. Keep
    // roots that survived from the pre-load stage in their native context and
    // place newly restored roots after them. New saves carry an exact order.
    const std::vector<std::string> restored_roots =
        renderer_.root_layer_order();
    std::vector<std::string> migrated_order;
    migrated_order.reserve(restored_roots.size());
    const auto append_if_restored = [&](const std::string& root) {
      if (std::find(restored_roots.begin(), restored_roots.end(), root) ==
              restored_roots.end() ||
          std::find(migrated_order.begin(), migrated_order.end(), root) !=
              migrated_order.end()) {
        return;
      }
      migrated_order.push_back(root);
    };
    for (const std::string& root : pre_load_root_order) {
      append_if_restored(root);
    }
    for (const std::string& root : restored_roots) {
      append_if_restored(root);
    }
    renderer_.RestoreRootLayerOrder(migrated_order);
    renderer_.Update(0);
  }
  // Native CSaveData::Load calls onLoad only after Deserialize has completed.
  FireLuaLifecycle("onLoad", {{"file", Value(file)}});
  legacy_stale_selection_migration_pending_ = true;
  if (!RestoreLegacyStaleSelectionMessage(error)) return false;
  if (!has_saved_bgm) RestoreLegacyBgmFromLua();
  return RestoreEmoteSurfacesAfterLoad(error);
}

bool ArtemisRuntime::RestoreLegacyStaleSelectionMessage(std::string* error) {
  if (!legacy_stale_selection_migration_pending_) return true;
  if (script_.state() == ScriptRunState::kStopped ||
      script_.state() == ScriptRunState::kError ||
      script_.state() == ScriptRunState::kExited) {
    legacy_stale_selection_migration_pending_ = false;
    return true;
  }
  if (script_.state() != ScriptRunState::kWaitingForInput) return true;
  legacy_stale_selection_migration_pending_ = false;
  const std::string source = renderer_.current_message();
  // A save taken while a transient `notify()` was active can serialize
  // znotify as the current selection even though that layer is deleted by
  // the time the scenario resumes.  The dialogue layer is still restored,
  // but clickEnd's adv_cls4() would send rp to the stale znotify selection
  // and leave old dialogue glyphs in place.  Re-select the live `.mw.adv`
  // layer before the first input click; this mirrors the native stage's
  // current-layer pointer after a deleted notification surface.
  const bool stale_notification =
      source == "znotify" && renderer_.message_script_blocks(source).empty();
  if (stale_notification) {
    const auto has_print = [](const std::vector<RuntimeTag>& blocks) {
      return std::any_of(blocks.begin(), blocks.end(), [](const RuntimeTag& tag) {
        return Lower(tag.name) == "print";
      });
    };
    std::string dialogue_layer;
    std::string fallback_dialogue_layer;
    for (const std::string& id : renderer_.layer_ids()) {
      constexpr char kSuffix[] = ".mw.adv";
      constexpr size_t kSuffixSize = sizeof(kSuffix) - 1u;
      if (id.size() <= kSuffixSize ||
          id.compare(id.size() - kSuffixSize, kSuffixSize, kSuffix) != 0 ||
          !has_print(renderer_.message_script_blocks(id))) {
        continue;
      }
      if (fallback_dialogue_layer.empty()) fallback_dialogue_layer = id;
      if (renderer_.IsLayerVisible(id)) {
        dialogue_layer = id;
        break;
      }
    }
    if (dialogue_layer.empty()) dialogue_layer = fallback_dialogue_layer;
    if (!dialogue_layer.empty()) {
      RuntimeTag restore;
      restore.name = "__aether_restore_message_state";
      restore.attributes["current"] = Value(dialogue_layer);
      restore.attributes["stack_size"] = Value(int64_t{0});
      if (!Execute(restore, &script_.variables(), error)) return false;
      Log(2, "save", "restored stale znotify selection to " + dialogue_layer);
      return true;
    }
  }
  static constexpr char kSelectionSuffix[] = ".select";
  constexpr size_t kSelectionSuffixSize = sizeof(kSelectionSuffix) - 1u;
  if (source.size() <= kSelectionSuffixSize ||
      source.compare(source.size() - kSelectionSuffixSize,
                     kSelectionSuffixSize, kSelectionSuffix) != 0) {
    return true;
  }

  const std::vector<RuntimeTag> source_blocks =
      renderer_.message_script_blocks(source);
  const std::vector<RuntimeTag> default_blocks =
      renderer_.message_script_blocks("message");
  const auto has_print = [](const std::vector<RuntimeTag>& blocks) {
    return std::any_of(blocks.begin(), blocks.end(), [](const RuntimeTag& tag) {
      return Lower(tag.name) == "print";
    });
  };
  // Older Aether saves could retain the choice renderer as the current
  // message after the choice script had resumed. A real choice remains in
  // STATUS_STOP, so only repair ordinary scenario-input saves whose canonical
  // dialogue layer is empty.
  if (!has_print(source_blocks) || has_print(default_blocks)) return true;

  const auto execute = [&](RuntimeTag command) {
    return Execute(command, &script_.variables(), error);
  };
  RuntimeTag select_source;
  select_source.name = "chgmsg";
  select_source.attributes["id"] = Value(source);
  select_source.attributes["stack"] = Value("0");
  if (!execute(std::move(select_source))) return false;

  RuntimeTag clear;
  clear.name = "rp";
  clear.attributes["backlog"] = Value("0");
  if (!execute(clear)) return false;
  RuntimeTag finish_source;
  finish_source.name = "sceout";
  finish_source.attributes["__aether_restore_finish"] = Value("1");
  if (!execute(std::move(finish_source))) return false;

  RuntimeTag select_default;
  select_default.name = "chgmsg";
  select_default.attributes["id"] = Value("");
  select_default.attributes["stack"] = Value("0");
  if (!execute(std::move(select_default)) || !execute(clear)) return false;
  for (const RuntimeTag& block : source_blocks) {
    const std::string command = Lower(block.name);
    if (command == "fontdefault" || command == "fontinit" ||
        command == "font" || command == "/font" ||
        command == "scetween" || command == "scein" ||
        command == "sceout") {
      continue;
    }
    if (!execute(block)) return false;
  }
  RuntimeTag finish_default;
  finish_default.name = "scein";
  finish_default.attributes["__aether_restore_finish"] = Value("1");
  if (!execute(std::move(finish_default))) return false;

  RuntimeTag restore_selection;
  restore_selection.name = "__aether_restore_message_state";
  restore_selection.attributes["current"] = Value("");
  restore_selection.attributes["stack_size"] = Value(int64_t{0});
  if (!execute(std::move(restore_selection))) return false;
  renderer_.Update(0);
  Log(2, "save", "migrated stale selection message " + source +
                     " to the default dialogue layer");
  return true;
}

bool ArtemisRuntime::RestoreLegacyBgmFromLua() {
  // Builds before native field-28/29 support omitted the saved BGM command.
  // The common Artemis Lua system restores scr.bgm during onLoad, which is
  // later than CSaveData::Deserialize, so this migration must run after the
  // lifecycle callback rather than during generic journal replay.
  std::string logical_file =
      script_.DebugLuaVariable("scr.bgm.file").ToString();
  if (logical_file.empty() || logical_file == "nil") return true;
  const std::string extension =
      script_.DebugLuaVariable("game.soundext").ToString();
  const auto append_extension = [&](std::string path) {
    if (!extension.empty() && extension != "nil" &&
        (path.size() < extension.size() ||
         path.compare(path.size() - extension.size(), extension.size(),
                      extension) != 0)) {
      path += extension;
    }
    return path;
  };

  std::string file = logical_file.front() == ':'
                         ? append_extension(logical_file)
                         : append_extension(":bgm/" + logical_file);
  std::string direct = logical_file;
  if (direct.find('/') == std::string::npos &&
      direct.find('\\') == std::string::npos) {
    direct = "sound/bgm/" + direct;
  }
  direct = append_extension(std::move(direct));
  if (vfs_.Exists(direct)) file = std::move(direct);

  RuntimeTag bgm;
  bgm.name = "splay";
  bgm.attributes["file"] = Value(std::move(file));
  std::string loop = script_.DebugLuaVariable("scr.bgm.loop").ToString();
  bgm.attributes["loop"] =
      Value(loop.empty() || loop == "nil" ? "1" : std::move(loop));
  const std::string volume =
      script_.DebugLuaVariable("scr.bgm.vol").ToString();
  if (!volume.empty() && volume != "nil") {
    const double value = std::strtod(volume.c_str(), nullptr);
    bgm.attributes["gain"] = Value(static_cast<int64_t>(std::llround(
        value >= 0.0 && value <= 100.0 ? value * 10.0 : value)));
  }

  std::string audio_error;
  if (!audio_.Execute(bgm, &audio_error)) {
    Log(1, "audio", audio_error);
    return true;
  }
  UpdatePersistentBgmJournal(bgm);
  return true;
}

bool ArtemisRuntime::ExecuteFileCommand(const RuntimeTag& tag,
                                        std::string* error) {
  if (error != nullptr) error->clear();
  const std::string operation = Lower(AttributeString(tag, "command"));
  const bool save = tag.attributes.find("save") != tag.attributes.end() &&
                    tag.attributes.at("save").ToBoolean();
  storage::PfError storage_error;
  if (operation == "copy") {
    std::string source = AttributeString(tag, "src");
    std::string destination = AttributeString(tag, "dst");
    if (save) {
      source = script_.SaveLogicalPath(source);
      destination = script_.SaveLogicalPath(destination);
    }
    if (source.empty() || destination.empty() ||
        !vfs_.Copy(source, destination, &storage_error)) {
      // CommandFile reports pack-open/create failures through CArtemis::Log
      // and always returns to the script dispatcher.
      Log(1, "file",
          storage_error.message.empty()
              ? "Artemis file copy requires src and dst"
              : storage_error.message);
    }
    return true;
  }
  if (operation == "delete") {
    std::string target = AttributeString(tag, "target");
    if (save) target = script_.SaveLogicalPath(target);
    // CFile::Delete's return value is ignored by all three native variants.
    if (!target.empty()) vfs_.Delete(target, &storage_error);
    return true;
  }
  if (operation == "clear_cache") {
    // Native calls CPackFile::DeleteCache. ArtemisVfs does not retain decoded
    // pack-file payloads between opens, so its observable cache is already
    // empty.
    return true;
  }
  // Unknown operations also fall through CommandFile without changing the
  // script status.
  return true;
}

bool ArtemisRuntime::SaveScreenshot(const RuntimeTag& tag, bool layer,
                                    std::string* error) {
  std::string file = AttributeString(tag, "file");
  // CommandLysave and CommandSavess always encode PNG, but only append the
  // suffix when the requested basename has no extension. A caller-provided
  // extension such as .jpg is retained even though the contents remain PNG.
  if (std::filesystem::path(file).extension().empty()) {
    file += ".png";
  }
  const auto number = [&](const char* name, uint32_t fallback) -> uint32_t {
    const auto found = tag.attributes.find(name);
    if (found == tag.attributes.end()) return fallback;
    const double parsed = std::floor(found->second.ToNumber());
    if (parsed <= 0 ||
        parsed > static_cast<double>(std::numeric_limits<uint32_t>::max())) {
      return 0;
    }
    return static_cast<uint32_t>(parsed);
  };
  const uint32_t width = number("width", renderer_.width());
  const uint32_t height = number("height", renderer_.height());
  // All three native variants log an invalid size and return to the script
  // dispatcher without turning it into a fatal script error.
  if (!layer && (width == 0 || height == 0)) {
    Log(1, "screenshot", "invalid Artemis screenshot dimensions");
    if (error != nullptr) error->clear();
    return true;
  }
  std::vector<uint8_t> png;
  // None of the three CommandLysave implementations reads width or height;
  // it serializes CLayerSet::GetSurface at the surface's native dimensions.
  const bool encoded = layer
      ? renderer_.EncodeLayerPng(AttributeString(tag, "id"), 0, 0, &png,
                                 error)
      : renderer_.EncodeScreenshotPng(width, height, &png, error);
  if (!encoded) {
    Log(1, "screenshot", error != nullptr ? *error
                                           : "unable to save screenshot");
    if (error != nullptr) error->clear();
    return true;
  }
  storage::PfError storage_error;
  if (!vfs_.WriteAll(script_.SaveLogicalPath(file), png, &storage_error)) {
    if (error != nullptr) *error = storage_error.message;
    return false;
  }
  return true;
}

bool ArtemisRuntime::BeginLayerDrag(int64_t pointer_id, const std::string& id,
                                    double x, double y) {
  if (id.empty() || !renderer_.IsLayerDraggable(id)) return true;
  LayerDragState drag;
  drag.id = id;
  drag.pointer_left = x;
  drag.pointer_top = y;
  if (!renderer_.GetLayerDragOrigin(id, &drag.layer_left, &drag.layer_top)) {
    return true;
  }
  dragged_layers_[pointer_id] = std::move(drag);
  const std::string key = EventKey("dragin", id);
  const auto event = layer_events_.find(key);
  if (event == layer_events_.end() ||
      disabled_layer_events_.find(key) != disabled_layer_events_.end()) {
    return true;
  }
  return DispatchEvent(event->second, "dragin", x, y);
}

bool ArtemisRuntime::CreateNativeSlider(const RuntimeTag& tag) {
  const std::string id = AttributeString(tag, "id");
  DeleteNativeSlider(id);

  const bool has_width = tag.attributes.find("width") != tag.attributes.end();
  const bool has_height = tag.attributes.find("height") != tag.attributes.end();
  if (!has_width && !has_height) {
    Log(1, "slider", "CUISlider requires width or height");
    return true;
  }
  const std::string background = AttributeString(tag, "background_path");
  const std::string controller = AttributeString(tag, "controller_path");
  if (background.empty() || controller.empty()) {
    Log(1, "slider", "CUISlider requires background_path and controller_path");
    return true;
  }

  NativeSliderState slider;
  slider.id = id;
  slider.root_layer = "__artemis_ui_slider." + id;
  // Native CUISlider owns two sibling display objects. Making the controller
  // a child of the translated background applies the background offset twice.
  slider.background_layer = slider.root_layer + ".background";
  slider.controller_layer = slider.root_layer + ".controller";
  slider.variable = AttributeString(tag, "var_name");
  slider.vertical = !has_width;
  slider.minimum =
      std::atoi(AttributeString(tag, "var_min").c_str());
  slider.maximum =
      std::atoi(AttributeString(tag, "var_max").c_str());

  RuntimeTag background_tag;
  background_tag.name = "lyc";
  background_tag.attributes["id"] = Value(slider.background_layer);
  background_tag.attributes["file"] = Value(background);
  background_tag.attributes["left"] =
      Value(tag.attributes.count("x") != 0
                ? tag.attributes.at("x").ToNumber()
                : 0.0);
  background_tag.attributes["top"] =
      Value(tag.attributes.count("y") != 0
                ? tag.attributes.at("y").ToNumber()
                : 0.0);
  std::string render_error;
  if (!renderer_.Execute(background_tag, &script_.variables(), &render_error)) {
    Log(1, "slider", render_error);
    return true;
  }

  double background_left = 0;
  double background_top = 0;
  double background_width = 0;
  double background_height = 0;
  renderer_.GetLayerBounds(slider.background_layer, &background_left,
                           &background_top, &background_width,
                           &background_height);
  // All three native CUISlider::Init implementations use width/height only
  // to select horizontal or vertical orientation. They never read the value,
  // and render both assets at their natural dimensions.

  RuntimeTag controller_tag;
  controller_tag.name = "lyc";
  controller_tag.attributes["id"] = Value(slider.controller_layer);
  controller_tag.attributes["file"] = Value(controller);
  controller_tag.attributes["left"] = Value(background_left);
  controller_tag.attributes["top"] = Value(background_top);
  if (!renderer_.Execute(controller_tag, &script_.variables(), &render_error)) {
    RuntimeTag remove;
    remove.name = "lydel";
    remove.attributes["id"] = Value(slider.background_layer);
    renderer_.Execute(remove, &script_.variables(), nullptr);
    Log(1, "slider", render_error);
    return true;
  }

  renderer_.GetLayerBounds(slider.background_layer, &background_left,
                           &background_top, &background_width,
                           &background_height);
  double controller_left = 0;
  double controller_top = 0;
  double controller_width = 0;
  double controller_height = 0;
  renderer_.GetLayerBounds(slider.controller_layer, &controller_left,
                           &controller_top, &controller_width,
                           &controller_height);
  const double track =
      std::max(0.0, (slider.vertical ? background_height - controller_height
                                    : background_width - controller_width));
  const int range = slider.maximum - slider.minimum;
  const int current =
      static_cast<int>(script_.variables().Get(slider.variable).ToNumber());
  const double position =
      range != 0
          ? track * static_cast<double>(current - slider.minimum) /
                static_cast<double>(range)
          : 0.0;
  renderer_.SetLayerPosition(
      slider.controller_layer,
      background_left + (slider.vertical ? 0.0 : position),
      background_top + (slider.vertical ? position : 0.0));
  native_sliders_[id] = std::move(slider);
  return true;
}

void ArtemisRuntime::DeleteNativeSlider(const std::string& id) {
  const auto found = native_sliders_.find(id);
  if (found == native_sliders_.end()) return;
  RuntimeTag remove;
  remove.name = "lydel";
  remove.attributes["id"] = Value(found->second.root_layer);
  renderer_.Execute(remove, &script_.variables(), nullptr);
  native_sliders_.erase(found);
  for (auto drag = dragged_sliders_.begin();
       drag != dragged_sliders_.end();) {
    if (drag->second == id) {
      drag = dragged_sliders_.erase(drag);
    } else {
      ++drag;
    }
  }
  if (native_sliders_.empty()) {
    remove.attributes["id"] = Value("__artemis_ui_slider");
    renderer_.Execute(remove, &script_.variables(), nullptr);
  }
}

void ArtemisRuntime::UpdateNativeSlider(const std::string& id,
                                        double x, double y) {
  const auto found = native_sliders_.find(id);
  if (found == native_sliders_.end()) return;
  const NativeSliderState& slider = found->second;
  double background_left = 0;
  double background_top = 0;
  double background_width = 0;
  double background_height = 0;
  double controller_left = 0;
  double controller_top = 0;
  double controller_width = 0;
  double controller_height = 0;
  if (!renderer_.GetLayerBounds(slider.background_layer, &background_left,
                                &background_top, &background_width,
                                &background_height) ||
      !renderer_.GetLayerBounds(slider.controller_layer, &controller_left,
                                &controller_top, &controller_width,
                                &controller_height)) {
    return;
  }
  const double track =
      std::max(0.0, (slider.vertical ? background_height - controller_height
                                    : background_width - controller_width));
  double position =
      (slider.vertical ? y - controller_height * 0.5 - background_top
                       : x - controller_width * 0.5 - background_left);
  position = std::clamp(position, 0.0, track);
  renderer_.SetLayerPosition(
      slider.controller_layer,
      background_left + (slider.vertical ? 0.0 : position),
      background_top + (slider.vertical ? position : 0.0));
  const int range = slider.maximum - slider.minimum;
  const int value =
      slider.minimum +
      (track > 0
           ? static_cast<int>(position * static_cast<double>(range) / track)
           : 0);
  script_.variables().Set(slider.variable,
                          Value(static_cast<int64_t>(value)));
}

bool ArtemisRuntime::ProcessPointerFrame() {
  // Artemis' script UI uses named event groups for modal pages (the stock
  // confirmation dialog is named `dlg`).  CLayer dispatches the topmost
  // modal control exclusively; allowing the stage below to receive the same
  // rollover/click edge changes the selected save slot while the dialog is
  // being confirmed and leaves the UI caret parked forever.  Resolve this
  // once per host frame so a dialog that closes from its own click still owns
  // the complete physical gesture.
  const auto has_visible_modal = [&]() {
    for (const auto& item : layer_events_) {
      const RuntimeTag& event = item.second;
      if (Lower(AttributeString(event, "name")) != "dlg" ||
          Lower(AttributeString(event, "type")) != "click") {
        continue;
      }
      if (renderer_.IsLayerVisible(AttributeString(event, "id"))) {
        return true;
      }
    }
    return false;
  };
  const bool modal_active = has_visible_modal();
  const auto modal_hit_event = [&](const std::string& type, double x,
                                   double y) {
    if (!modal_active) return std::string();
    for (const std::string& id : renderer_.HitTest(x, y)) {
      const auto found = layer_events_.find(EventKey(type, id));
      if (found == layer_events_.end() ||
          disabled_layer_events_.find(found->first) !=
              disabled_layer_events_.end() ||
          Lower(AttributeString(found->second, "name")) != "dlg") {
        continue;
      }
      return id;
    }
    return std::string();
  };
  const auto hit_event = [&](const std::string& type, double x, double y) {
    // Keep rollover/rollout propagation intact.  The stock UI updates its
    // shared button cursor through those events before the modal callback
    // runs; filtering them would strand the confirmation state machine even
    // though the click itself was correctly captured by the dialog.
    if (!modal_active || type == "rollover" || type == "rollout") {
      return HitEvent(type, x, y);
    }
    return modal_hit_event(type, x, y);
  };
  const auto dispatch_layer_event = [&](const std::string& type,
                                        const std::string& id,
                                        double x, double y) {
    if (id.empty()) return true;
    const std::string key = EventKey(type, id);
    const auto found = layer_events_.find(key);
    if (found == layer_events_.end() ||
        disabled_layer_events_.find(key) != disabled_layer_events_.end()) {
      return true;
    }
    return DispatchEvent(found->second, type, x, y);
  };

  for (auto& pointer : pointer_states_) {
    const int64_t pointer_id = pointer.first;
    PointerState& state = pointer.second;
    std::deque<bool> pending_edges;
    pending_edges.swap(state.edges);
    // CArtemis samples the pointer state once per host frame.  A native
    // desktop/mobile producer can therefore report several taps before the
    // script thread gets to execute, but those edges must not be replayed as
    // several independent CLayer callbacks in one Execute pass.  In
    // particular, confirming a save/load dialog followed by a burst of taps
    // would otherwise enqueue the same `bt_yes` event repeatedly and leave
    // the UI caret parked in the dialog's stop branch.  Keep the first
    // complete primary gesture for this frame; later edges are observed by
    // the next host frame only when the producer submits them there.
    if (pending_edges.size() > 2) {
      pending_edges.resize(2);
    }
    const bool has_edge = !pending_edges.empty();

    // CLayer::ExecuteInner evaluates rollover/rollout every frame before its
    // drag branch, using the latest reported mouse position.
    const std::string hovered = hit_event("rollover", state.x, state.y);
    const auto previous = hovered_layers_.find(pointer_id);
    if (previous != hovered_layers_.end() && previous->second != hovered &&
        !dispatch_layer_event("rollout", previous->second, state.x, state.y)) {
      return false;
    }
    if (!hovered.empty() &&
        (previous == hovered_layers_.end() || previous->second != hovered)) {
      hovered_layers_[pointer_id] = hovered;
      if (!dispatch_layer_event("rollover", hovered, state.x, state.y)) {
        return false;
      }
    } else if (hovered.empty() && previous != hovered_layers_.end()) {
      hovered_layers_.erase(previous);
    }

    // CLinkableTextLayer attaches listeners to individual glyphs, while
    // COneLink collapses their state into one rollover/rollout transition for
    // the whole span. Keep one ownership count for each host pointer.
    const auto hovered_text_link = renderer_.TextLinkAt(state.x, state.y);
    const auto previous_text_link = hovered_text_links_.find(pointer_id);
    if (previous_text_link != hovered_text_links_.end() &&
        (!hovered_text_link.has_value() ||
         previous_text_link->second.id != hovered_text_link->id)) {
      const ArtemisTextLinkHit previous_hit = previous_text_link->second;
      renderer_.SetTextLinkHovered(previous_hit.id, false);
      hovered_text_links_.erase(previous_text_link);
      if (!DispatchEvent(previous_hit.event, "rollout", state.x, state.y)) {
        return false;
      }
    }
    if (hovered_text_link.has_value()) {
      const auto current = hovered_text_links_.find(pointer_id);
      if (current == hovered_text_links_.end() ||
          current->second.id != hovered_text_link->id) {
        renderer_.SetTextLinkHovered(hovered_text_link->id, true);
        hovered_text_links_[pointer_id] = *hovered_text_link;
        if (!DispatchEvent(hovered_text_link->event, "rollover", state.x,
                           state.y)) {
          return false;
        }
      }
    }

    // Touch hosts can report move, down, and up between two runtime ticks.
    // Drain that complete physical gesture after rollover has moved the
    // logical pointer to the touch location. Desktop mouse presses still
    // arrive on separate frames and therefore retain their drag semantics.
    for (const bool down_edge : pending_edges) {
      if (down_edge) {
        // CUISlider executes before the ordinary stage. It starts tracking on
        // a primary-button push anywhere inside its background image.
        for (auto slider = native_sliders_.rbegin();
             slider != native_sliders_.rend(); ++slider) {
          double left = 0;
          double top = 0;
          double width = 0;
          double height = 0;
          if (renderer_.GetLayerBounds(slider->second.background_layer, &left,
                                       &top, &width, &height) &&
              state.x >= left && state.y >= top &&
              state.x <= left + width && state.y <= top + height) {
            dragged_sliders_[pointer_id] = slider->first;
            // Preserve a complete touch tap whose down/up edges can arrive in
            // one host tick; a held desktop press will continue updating on
            // subsequent frames just like CUISlider::ExecuteInner.
            UpdateNativeSlider(slider->first, state.x, state.y);
            break;
          }
        }
        pressed_layers_[pointer_id] = hit_event("click", state.x, state.y);
        const auto text_link = renderer_.TextLinkAt(state.x, state.y);
        if (text_link.has_value()) {
          pressed_text_links_[pointer_id] = text_link->id;
        } else {
          pressed_text_links_.erase(pointer_id);
        }
        for (const std::string& id : renderer_.HitTest(state.x, state.y)) {
          if (!renderer_.IsLayerDraggable(id)) continue;
          if (!BeginLayerDrag(pointer_id, id, state.x, state.y)) return false;
          break;
        }
        last_input_debug_ = "down x=" + std::to_string(state.x) +
                            " y=" + std::to_string(state.y) + " target=" +
                            pressed_layers_[pointer_id];
        continue;
      }

      const bool released_slider =
          dragged_sliders_.erase(pointer_id) != 0u;
      if (released_slider) {
        // The native UI stage owns this gesture. Do not let its release leak
        // into the story-stage setonpush handler after the menu closes.
        consumed_pointer_releases_.insert(pointer_id);
      }
      const auto pressed = pressed_layers_.find(pointer_id);
      const std::string released = hit_event("click", state.x, state.y);
      const auto pressed_link = pressed_text_links_.find(pointer_id);
      const auto released_link = renderer_.TextLinkAt(state.x, state.y);
      last_input_debug_ =
          "up x=" + std::to_string(state.x) +
          " y=" + std::to_string(state.y) + " pressed=" +
          (pressed != pressed_layers_.end() ? pressed->second : std::string()) +
          " released=" + released;
      if (pressed != pressed_layers_.end() && !pressed->second.empty() &&
          pressed->second == released) {
        // The layer callback is a deferred event caret. It may enable skip
        // only when the caret is stepped below, after this dispatch returns;
        // reserve the gesture while skip is still disabled so its release is
        // not mistaken for a later stop click.
        if (!command_skip_enabled_) {
          skip_activated_by_pointer_click_.insert(pointer_id);
        }
        if (!dispatch_layer_event("click", released, state.x, state.y)) {
          last_input_debug_ += " dispatched=0";
          return false;
        }
        // A click listener owns this physical release even when the game's
        // Lua event filter intentionally discards the lyevent. The native
        // stage still exposes the later setonpush edge, but it must not reuse
        // that same edge to advance an underlying status-1 dialogue wait.
        consumed_pointer_releases_.insert(pointer_id);
        last_input_debug_ += " dispatched=1";
      }
      if (pressed_link != pressed_text_links_.end() &&
          released_link.has_value() &&
          pressed_link->second == released_link->id) {
        if (!DispatchEvent(released_link->event, "link", state.x, state.y)) {
          return false;
        }
      }
      if (pressed_link != pressed_text_links_.end()) {
        pressed_text_links_.erase(pressed_link);
      }
      if (pressed != pressed_layers_.end()) pressed_layers_.erase(pressed);
      const auto dragged = dragged_layers_.find(pointer_id);
      if (dragged != dragged_layers_.end()) {
        const std::string id = dragged->second.id;
        dragged_layers_.erase(dragged);
        if (!dispatch_layer_event("dragout", id, state.x, state.y)) {
          return false;
        }
      }
    }
    if (has_edge) continue;

    const auto dragged = dragged_layers_.find(pointer_id);
    const auto slider_drag = dragged_sliders_.find(pointer_id);
    if (slider_drag != dragged_sliders_.end()) {
      if (state.reported_down) {
        UpdateNativeSlider(slider_drag->second, state.x, state.y);
      } else {
        dragged_sliders_.erase(slider_drag);
      }
    }
    if (dragged == dragged_layers_.end()) continue;
    if (!state.reported_down) {
      const std::string id = dragged->second.id;
      dragged_layers_.erase(dragged);
      if (!dispatch_layer_event("dragout", id, state.x, state.y)) {
        return false;
      }
      continue;
    }
    const LayerDragState& drag = dragged->second;
    renderer_.SetLayerDragPosition(
        drag.id, drag.layer_left + state.x - drag.pointer_left,
        drag.layer_top + state.y - drag.pointer_top);
    if (!dispatch_layer_event("drag", drag.id, state.x, state.y)) return false;
  }
  return true;
}

void ArtemisRuntime::ClearTextLinkHover() {
  for (const auto& item : hovered_text_links_) {
    renderer_.SetTextLinkHovered(item.second.id, false);
  }
  hovered_text_links_.clear();
}

bool ArtemisRuntime::Tick(uint32_t delta_ms) {
  const auto tick_started = std::chrono::steady_clock::now();
  if (!opened_) {
    last_error_ = "Artemis runtime is not open";
    return false;
  }
  // A transition-skip gesture belongs to the preceding host input sample.
  // Release the one-frame guard before the next sample is collected.
  transition_input_blocked_until_tick_ = false;
  if (paused_) return true;
  aetherinternal::translation::SetRuntimeSkipping(
      "artemis", NativeSkipStatusActive());
  // The frame returned by the preceding Tick is the only stage the host has
  // actually displayed. Commands later in this tick may synchronously reset
  // or clear the writable stage before an uncached surface starts a private
  // barrier; preserve the displayed frame rather than that intermediate
  // black stage.
  renderer_.CaptureHostPresentedFrame();
  ResumeMissingOpeningWait();
  if (pending_runtime_commands_.empty() &&
      !surface_barrier_chain_active_) {
    ReplayDeferredSurfaceInput();
  }
  if (!pending_runtime_commands_.empty()) {
    // A native synchronous surface open blocks inside the current script
    // batch: no extra onEnterFrame, input dispatch, tween evolution, or
    // script-clock advance is observable between the command before it and
    // the command after it. Poll only the background loader while preserving
    // that atomic boundary.
    renderer_.PollSurfaceLoads();
    // A Lua tag filter can emit several e:tag calls before it returns. Queue
    // every later command behind the first surface miss, then replay the
    // complete sequence in order. This prevents a deferred lyc from replacing
    // the lyprop/event state that originally followed it synchronously.
    if (script_.ScriptWaitReason() == "surface") {
      script_.ResumeExternalWait("surface");
    }
    while (!pending_runtime_commands_.empty()) {
      PendingRuntimeCommand& front = pending_runtime_commands_.front();
      const bool still_loading = std::any_of(
          front.surfaces.begin(), front.surfaces.end(),
          [&](const std::string& surface) {
            return renderer_.IsLoadingSurface(surface);
          });
      if (still_loading) {
        // Resuming the external wait above can return a stopped caret to its
        // native terminal reason before the asynchronous decoder has finished.
        // Keep the public wait reason pinned to "surface" for the whole
        // synchronous-load interval; otherwise callers stop polling early and
        // observe the old frame as if the command had completed.
        if (script_.ScriptWaitReason() != "surface") {
          script_.BeginExternalWait("surface");
        }
        return true;
      }

      PendingRuntimeCommand pending = std::move(front);
      pending_runtime_commands_.pop_front();
      completing_renderer_command_ = true;
      std::string command_error;
      const bool completed =
          Execute(pending.tag, &script_.variables(), &command_error);
      completing_renderer_command_ = false;
      for (const std::string& surface : pending.surfaces) {
        renderer_.UnbindSurface(surface);
      }
      if (!completed) {
        last_error_ = command_error.empty()
                          ? "deferred Artemis runtime command failed"
                          : std::move(command_error);
        Log(4, "runtime", last_error_);
        return false;
      }
    }
    if (script_.ScriptWaitReason() == "surface") {
      script_.ResumeExternalWait("surface");
    }
    if (!DrainPendingLayerEvents()) return false;
    // This is a continuation of the native frame that entered synchronous
    // CommandLyc, not a new CArtemis::Execute call. Resume the scenario
    // immediately without repeating onEnterFrame, time evolution, input, or
    // stage presentation. A following uncached face-difference lyc can then
    // extend the same private barrier instead of exposing the base face.
    const bool stepped = StepScriptFrame();
    // Tick captures the host-visible frame at its beginning so commands
    // issued during the tick cannot leak a writable intermediate stage.
    // Once this continuation has published its completed stage, refresh that
    // snapshot as well: callers may issue another native command before the
    // next Tick (as the synchronous Artemis dispatcher does).
    if (pending_runtime_commands_.empty() && !surface_barrier_chain_active_) {
      renderer_.CaptureHostPresentedFrame();
    }
    return stepped;
  }
  // A zero-duration native wait still yields one frame. If the next batch is
  // the title-page tween setup, keep that writable setup hidden for this
  // frame; otherwise the image is presented once at full opacity before its
  // alpha/position tween starts.
  const bool defer_zero_wait_tween_frame = defer_zero_wait_tween_frame_;
  script_.AdvanceTime(delta_ms);
  // CArtemis::Execute calls onEnterFrame at the beginning of every active
  // engine frame with an empty parameter map.
  const ScriptRunState before_enter_frame = script_.state();
  const uint64_t before_enter_frame_wait_generation =
      script_.input_wait_generation();
  const uint64_t before_enter_frame_wait_exit_generation =
      script_.input_wait_exit_generation();
  const auto before_enter_frame_wait_reasons =
      script_.ScriptWaitReasons();
  FireLuaLifecycle("onEnterFrame");
  ApplyVolumeSystemVariables();
  // CLua::OverrideKey writes directly into the native frame's 320-key input
  // table.  A synthetic IsDecide edge therefore participates in the same
  // CArtemis status dispatch as a hardware key release during this frame.
  // Artemis ADV templates use this to translate a physical click into the
  // role-0 dummy key 124; treating overrideKey as Lua-query-only leaves the
  // scenario parked on its @ command and makes tags such as inputname require
  // an extra click (or never execute at all).
  const std::vector<int64_t> override_decide_keys =
      script_.ConsumeOverrideDecideKeys();
  for (const int64_t key : override_decide_keys) {
    const uint64_t current_frame =
        static_cast<uint64_t>(script_.FrameNumber());
    const bool crosses_new_stop =
        pending_setonpush_release_ &&
        current_frame == pending_setonpush_release_frame_ + 1 &&
        pending_setonpush_release_state_ != ScriptRunState::kStopped &&
        script_.state() == ScriptRunState::kStopped;
    DispatchNativeKeyRelease(key, crosses_new_stop, true);
  }
  if (!override_decide_keys.empty() ||
      (pending_setonpush_release_ &&
       static_cast<uint64_t>(script_.FrameNumber()) >
           pending_setonpush_release_frame_ + 1)) {
    pending_setonpush_release_ = false;
  }
  const bool exited_enter_frame_wait =
      script_.input_wait_exit_generation() !=
      notified_input_wait_exit_generation_;
  const bool entered_enter_frame_wait =
      script_.state() == ScriptRunState::kWaitingForInput &&
      (before_enter_frame != ScriptRunState::kWaitingForInput ||
       script_.input_wait_generation() !=
           before_enter_frame_wait_generation);
  // Native SetStatus(0) calls onClickWaitOut synchronously before a later
  // SetStatus(1) calls onClickWaitIn. Both transitions can occur inside one
  // Lua onEnterFrame callback, so compare the independent enter/exit
  // generations instead of reducing them to only the final state.
  if (exited_enter_frame_wait) {
    const auto& exit_reasons =
        script_.input_wait_exit_generation() !=
                before_enter_frame_wait_exit_generation
            ? before_enter_frame_wait_reasons
            : script_.last_input_wait_exit_reasons();
    script_.SetScriptWaitReasonsOverride(exit_reasons);
    FireLuaLifecycle("onClickWaitOut");
    script_.SetScriptWaitReasonsOverride(std::nullopt);
    notified_input_wait_exit_generation_ =
        script_.input_wait_exit_generation();
  }
  if (entered_enter_frame_wait) FireLuaLifecycle("onClickWait");
  if (http_.active() &&
      script_.variables().Get("s.http.cancel").ToBoolean()) {
    http_.Cancel();
  }
  if (std::optional<ArtemisHttpResult> response = http_.Poll();
      response.has_value()) {
    if (!response->filename.empty() && !response->cancelled) {
      std::vector<uint8_t> bytes(response->data.begin(), response->data.end());
      storage::PfError storage_error;
      if (!vfs_.WriteAll(response->filename, bytes, &storage_error)) {
        response->code = -1;
        response->error = storage_error.message;
      }
    }
    if (!response->varname_code.empty()) {
      script_.variables().Set(
          response->varname_code,
          Value(static_cast<int64_t>(response->code)));
    }
    if (!response->varname_data.empty()) {
      script_.variables().Set(
          response->varname_data,
          Value(response->cancelled ? std::string() : response->data));
    }
    script_.variables().Set("s.http.cancel", Value(int64_t{0}));
    if (!response->error.empty()) Log(1, "http", response->error);
    if (!ResumeExternalWaitAndDispatchEvents("http")) return false;
  }
  audio_.Update(delta_ms);
  for (const std::string& id : audio_.DrainFinishedSounds()) {
    if (script_.ScriptWaitReason() == "sound:" + id &&
        !ResumeExternalWaitAndDispatchEvents("sound:" + id)) {
      return false;
    }
    const auto event = sound_events_.find(id);
    if (event != sound_events_.end()) {
      DispatchEvent(event->second, "soundfinish");
    }
  }
  video_.Update(delta_ms);
  for (auto& frame : video_.DrainFrameUpdates()) {
    renderer_.SetVideoFrame(frame.id, frame.image, frame.fullscreen);
  }
  for (const auto& finish : video_.DrainFinishedVideos()) {
    if (finish.fullscreen) {
      renderer_.DeleteVideoFrame("__artemis_fullscreen_video__");
      if (!ResumeExternalWaitAndDispatchEvents("video")) return false;
      continue;
    }
    if (script_.ScriptWaitReason() == "video:" + finish.id &&
        !ResumeExternalWaitAndDispatchEvents("video:" + finish.id)) {
      return false;
    }
    const auto found = video_events_.find(finish.id);
    if (found != video_events_.end()) {
      const RuntimeTag event = found->second;
      const bool delete_after = AttributeString(event, "delete") == "1";
      DispatchEvent(event, "videofinish");
      if (delete_after) video_events_.erase(finish.id);
    }
  }
  const uint32_t visual_delta_ms = max_visual_delta_ms_ == 0
      ? delta_ms
      : std::min(delta_ms, max_visual_delta_ms_);
  const auto emote_started = std::chrono::steady_clock::now();
  UpdateEmotePlayers(visual_delta_ms);
  const auto renderer_started = std::chrono::steady_clock::now();
  if (!defer_zero_wait_tween_frame) {
    renderer_.Update(visual_delta_ms);
  }
  JournalTweenLayerDeletions();
  const auto renderer_finished = std::chrono::steady_clock::now();
  renderer_.SetInputWaiting(
      !avoid_active_ && native_ui_mode_ == NativeUiMode::kNormal &&
      script_.CanShowWaitGlyph());
  if (renderer_.DrainTextTweenCompletion()) {
    if (script_.WaitingForReason("text_clear_tween")) {
      if (!ResumeExternalWaitAndDispatchEvents("text_clear_tween")) {
        return false;
      }
    } else if (!ResumeExternalWaitAndDispatchEvents("text_tween")) {
      return false;
    }
  }
  if (renderer_.DrainTransitionCompletion()) {
    // Mirrors OnTransitionFinished: Evolution has already promoted the next
    // frame, then RewindStatus lets the script continue.
    if (!ResumeExternalWaitAndDispatchEvents("transition")) return false;
  }
  for (const ArtemisTweenCompletion& completion :
       renderer_.DrainTweenCompletions()) {
    if (completion.sync &&
        !ResumeExternalWaitAndDispatchEvents("tween")) {
      return false;
    }
    if (completion.has_callback &&
        !DispatchEvent(completion.callback, "tweenfinish")) {
      return false;
    }
  }
  if (avoid_active_ || native_ui_mode_ != NativeUiMode::kNormal) {
    // CArtemis::Execute returns immediately after checking role 16 while the
    // emergency surface is active; hide/backlog also disable stage event
    // dispatch while their configured windows are faded out.
    for (auto& pointer : pointer_states_) pointer.second.edges.clear();
  } else if (!ProcessPointerFrame()) {
    return false;
  }
  // CLayer::ExecuteInner dispatches the layer click before CArtemis evaluates
  // the pointer button's IsDecide/setonpush edge. The shipped event filter
  // depends on that order: a lyevent click marks the current frame so the
  // matching key=1 callback is discarded instead of pushing a second script
  // caret over the button's own jump.
  std::vector<DeferredPointerKeyRelease> pointer_releases =
      std::move(deferred_pointer_key_releases_);
  deferred_pointer_key_releases_.clear();
  if (!pointer_releases.empty() && !consumed_pointer_releases_.empty() &&
      script_.state() == ScriptRunState::kRunning) {
    // Native DispatchEvent installs the layer event caret before the same
    // physical release reaches CommandSeton. Run that caret now so handlers
    // such as btn_clickex can publish their click state before
    // setonpush_calllua examines it. If both carets are installed first, the
    // key callback becomes the top stack and observes the old Lua state.
    ScriptEngineError layer_event_error;
    if (script_.Step(100000, &layer_event_error) ==
        ScriptRunState::kError) {
      last_error_ = layer_event_error.file + ":" +
                    std::to_string(layer_event_error.line) + ": " +
                    layer_event_error.message;
      Log(4, "script", last_error_);
      return false;
    }
  }
  for (const DeferredPointerKeyRelease& release : pointer_releases) {
    const bool consumed =
        release.pointer_id >= 0 &&
        consumed_pointer_releases_.erase(release.pointer_id) != 0;
    DispatchNativeKeyRelease(release.key, consumed, false, release.pointer_id);
  }
  // A malformed/incomplete gesture must not leave a pointer exempt forever.
  // Completed releases erase their entry in DispatchNativeKeyRelease above.
  for (const auto& [pointer_id, pointer] : pointer_states_) {
    if (!pointer.reported_down && pointer.edges.empty()) {
      skip_activated_by_pointer_click_.erase(pointer_id);
    }
  }
  if (!AdvanceNativeSkipStatus()) return false;
  if (!avoid_active_ && native_ui_mode_ == NativeUiMode::kNormal &&
      script_.state() == ScriptRunState::kWaitingForInput &&
      automode_enabled_) {
    // CArtemis::Execute starts s.automodewait after the current text/wait
    // condition settles, then holds for every playing sound named by syncse
    // before rewinding input status back to running.
    if (renderer_.input_text_tween_active()) {
      automode_deadline_ms_ = 0;
    } else if (automode_deadline_ms_ == 0) {
      const int64_t delay = static_cast<int64_t>(
          script_.variables().Get("s.automodewait").ToNumber());
      automode_deadline_ms_ = script_.NowMilliseconds() +
          static_cast<uint64_t>(std::max<int64_t>(0, delay));
    }
    bool synchronized_sound_playing = false;
    for (const std::string& id : automode_sync_sounds_) {
      const auto sounds = audio_.GetSoundInfo(id);
      if (std::any_of(sounds.begin(), sounds.end(),
                      [](const ArtemisSoundInfo& sound) {
                        return sound.playing;
                      })) {
        synchronized_sound_playing = true;
        break;
      }
    }
    if (!renderer_.input_text_tween_active() &&
        script_.NowMilliseconds() >= automode_deadline_ms_ &&
        !synchronized_sound_playing) {
      automode_deadline_ms_ = 0;
      if ((script_.WaitingForReason("text_tween") ||
           script_.WaitingForReason("text_clear_tween")) &&
          renderer_.text_tween_wait_active()) {
        renderer_.FinishTextTweenWait();
      } else if (renderer_.FinishInputTextTween()) {
        // Keep status 1 until the automode delay starts after the completed
        // AtMark glyph tween.
      } else {
        FireLuaLifecycle("onClickWaitOut");
        script_.ResumeInput();
        notified_input_wait_exit_generation_ =
            script_.input_wait_exit_generation();
        renderer_.SetInputWaiting(false);
      }
    }
  } else {
    automode_deadline_ms_ = 0;
  }
  const bool stepped = StepScriptFrame();
  // Keep the snapshot aligned with the frame just presented.  The next
  // host-issued command can arrive before another Tick and must freeze this
  // frame when it starts a private asynchronous surface barrier.
  if (pending_runtime_commands_.empty() && !surface_barrier_chain_active_) {
    renderer_.CaptureHostPresentedFrame();
  }
  if (defer_zero_wait_tween_frame && pending_runtime_commands_.empty() &&
      !script_.ZeroDurationWaitPrecedesTween()) {
    defer_zero_wait_tween_frame_ = false;
  }
  const auto tick_finished = std::chrono::steady_clock::now();
  UpdateCostAverage(std::chrono::duration<double, std::milli>(
                        emote_started - tick_started).count(),
                    &tick_pre_emote_cost_ms_);
  UpdateCostAverage(std::chrono::duration<double, std::milli>(
                        renderer_started - emote_started).count(),
                    &tick_emote_cost_ms_);
  UpdateCostAverage(std::chrono::duration<double, std::milli>(
                        renderer_finished - renderer_started).count(),
                    &tick_renderer_cost_ms_);
  UpdateCostAverage(std::chrono::duration<double, std::milli>(
                        tick_finished - renderer_finished).count(),
                    &tick_post_renderer_cost_ms_);
  return stepped;
}

bool ArtemisRuntime::StepScriptFrame() {
  const ScriptRunState previous_state = script_.state();
  const uint64_t previous_input_wait_generation =
      script_.input_wait_generation();
  const uint64_t previous_input_wait_exit_generation =
      script_.input_wait_exit_generation();
  const auto previous_wait_reasons = script_.ScriptWaitReasons();
  ScriptEngineError error;
  const ScriptRunState state = script_.Step(100000, &error);
  if (state == ScriptRunState::kError) {
    last_error_ = error.file + ":" + std::to_string(error.line) + ": " + error.message;
    Log(4, "script", last_error_);
    return false;
  }
  if (rclick_active_ && script_.stack_depth() < rclick_base_depth_) {
    // CArtemis::StackOut clears field 7 when the rclick caret returns at
    // nesting depth zero, then calls CSaveData::Save("", false, false).
    // An empty logical filename persists only dirty global/system variables.
    rclick_active_ = false;
    rclick_base_depth_ = 0;
    std::string persist_error;
    if (!script_.SavePersistentVariables(&persist_error) &&
        !persist_error.empty()) {
      Log(1, "rclick", persist_error);
    }
  }
  if (script_.DrainDebugSkipCompletion()) {
    // Native debug-skip completion performs an in-memory
    // CSaveData::Serialize/Deserialize round-trip before onDebugSkipOut.
    // This discards transient state that is intentionally absent from the
    // native save graph while preserving the current caret and stage.
    Value bytes;
    std::string roundtrip_error;
    if (EngineOperation("saveToMemory", {}, &bytes, &roundtrip_error)) {
      Value ignored;
      if (!EngineOperation("loadFromMemory", {bytes}, &ignored,
                           &roundtrip_error) &&
          !roundtrip_error.empty()) {
        Log(1, "debugSkip", roundtrip_error);
      }
    } else if (!roundtrip_error.empty()) {
      Log(1, "debugSkip", roundtrip_error);
    }
    FireLuaLifecycle("onDebugSkipOut");
  }
  const bool exited_input_wait =
      script_.input_wait_exit_generation() !=
      notified_input_wait_exit_generation_;
  const bool entered_input_wait =
      state == ScriptRunState::kWaitingForInput &&
      (previous_state != ScriptRunState::kWaitingForInput ||
       script_.input_wait_generation() != previous_input_wait_generation);
  // One Step() can expire a click wait and reach the next click wait. The
  // native engine emits Out for the old status before In for the new one.
  if (exited_input_wait) {
    const auto& exit_reasons =
        script_.input_wait_exit_generation() !=
                previous_input_wait_exit_generation
            ? previous_wait_reasons
            : script_.last_input_wait_exit_reasons();
    script_.SetScriptWaitReasonsOverride(exit_reasons);
    FireLuaLifecycle("onClickWaitOut");
    script_.SetScriptWaitReasonsOverride(std::nullopt);
    notified_input_wait_exit_generation_ =
        script_.input_wait_exit_generation();
  }
  if (entered_input_wait) FireLuaLifecycle("onClickWait");
  ApplyVolumeSystemVariables();
  std::string migration_error;
  if (!RestoreLegacyStaleSelectionMessage(&migration_error)) {
    last_error_ = migration_error.empty()
                      ? "unable to migrate a legacy Artemis message layer"
                      : std::move(migration_error);
    Log(4, "save", last_error_);
    return false;
  }
  if (!pending_runtime_commands_.empty()) {
    // Step() reached another uncached surface in the same native script
    // batch. Leave the host-visible frame frozen and continue this exact
    // script frame when the private synchronous-load replacement completes.
    return true;
  }
  // Lua can delete an old E-mote surface, create its replacement and then set
  // scale/coord in one script batch. CArtemis presents only after that batch
  // and CEmoteSurface has rendered the configured player. Publish just those
  // newly created players at this boundary; waiting for the next Tick exposes
  // the intermediate background-only stage for one host frame.
  PublishPendingEmotePlayers();
  renderer_.SetInputWaiting(
      !avoid_active_ && native_ui_mode_ == NativeUiMode::kNormal &&
      script_.CanShowWaitGlyph());
  if (surface_barrier_chain_active_) {
    // A terminal script batch has no later stage-evolution command, so keep
    // the historical terminal-frame publication used by host-issued command
    // sequences. A running scenario wait, however, can deliberately hold the
    // current LayerSet while its decoded successor stays writable until the
    // following trans/flip.
    renderer_.CommitSurfaceBarrierStage(
        state == ScriptRunState::kStopped ||
        state == ScriptRunState::kExited);
    surface_barrier_chain_active_ = false;
  }
  const bool defer_zero_wait_tween_frame =
      script_.ZeroDurationWaitPrecedesTween();
  if (defer_zero_wait_tween_frame) {
    defer_zero_wait_tween_frame_ = true;
  }
  // Native CommandFlip only calls CStage::Evolution. The frame is displayed
  // after CArtemis::Execute has finished the current script batch, so commands
  // following flip (notably wait/@ assigning the incoming text tween) must be
  // reflected before the host can observe the frame. Composite once at the
  // native frame boundary without advancing animations.
  if (!defer_zero_wait_tween_frame) {
    renderer_.Update(0);
  }
  script_.AdvanceFrame();
  return true;
}

void ArtemisRuntime::QueueDeferredSurfaceInput(const RuntimeInput& input) {
  // Pointer motion is state rather than an edge. Consecutive motion reports
  // for the same pointer can be collapsed to their newest coordinates while
  // button/key edges retain strict arrival order. Native Artemis blocks the
  // input thread while a synchronous surface is opened, so a rapid stream of
  // taps cannot be observed until the decoded stage is published. Replay a
  // bounded number of complete primary-pointer taps in order; this preserves
  // normal rapid dialogue input without allowing stale clicks to grow without
  // bound across a long transition.
  if (input.type == RuntimeInputType::kPointerMove &&
      !deferred_surface_inputs_.empty()) {
    RuntimeInput& last = deferred_surface_inputs_.back();
    if (last.type == RuntimeInputType::kPointerMove &&
        last.pointer_id == input.pointer_id) {
      last = input;
      return;
    }
  }
  if (input.type == RuntimeInputType::kPointerDown ||
      input.type == RuntimeInputType::kPointerUp) {
    size_t primary_edges = 0;
    bool primary_down_pending = false;
    for (const RuntimeInput& queued : deferred_surface_inputs_) {
      if (queued.pointer_id != input.pointer_id || queued.button != 0) {
        continue;
      }
      if (queued.type == RuntimeInputType::kPointerDown) {
        ++primary_edges;
        primary_down_pending = true;
      } else if (queued.type == RuntimeInputType::kPointerUp) {
        ++primary_edges;
        primary_down_pending = false;
      }
    }
    constexpr size_t kMaxPrimaryGestures = 8;
    if (input.type == RuntimeInputType::kPointerDown &&
        (primary_down_pending ||
         primary_edges >= kMaxPrimaryGestures * 2u)) {
      return;
    }
    if (input.type == RuntimeInputType::kPointerUp &&
        (!primary_down_pending ||
         primary_edges >= kMaxPrimaryGestures * 2u)) {
      return;
    }
  }
  deferred_surface_inputs_.push_back(input);
}

void ArtemisRuntime::ReplayDeferredSurfaceInput() {
  if (deferred_surface_inputs_.empty()) return;
  if (native_ui_mode_ != NativeUiMode::kNormal ||
      script_.state() == ScriptRunState::kStopped ||
      script_.state() == ScriptRunState::kExited ||
      script_.state() == ScriptRunState::kError) {
    // Taps queued behind a surface barrier belong to the scene that was
    // waiting for that barrier. Once a terminal script or a native UI owns
    // the stage, replaying them would reopen a stopped caret or leak a stale
    // click into a menu/modal.
    deferred_surface_inputs_.clear();
    return;
  }
  RuntimeInput input = deferred_surface_inputs_.front();
  deferred_surface_inputs_.pop_front();
  replaying_deferred_surface_input_ = true;
  SendInput(input);
  replaying_deferred_surface_input_ = false;
}

void ArtemisRuntime::SendInput(const RuntimeInput& input) {
  if (HandleNativeDialogInput(input)) return;
  if (transition_input_blocked_until_tick_) return;
  // The native Artemis input table is sampled once by CArtemis::Execute.
  // Once a primary pointer has already completed a down/up gesture in the
  // current host frame, later pointer edges belong to the next sample. Do
  // not let a same-frame burst enqueue another setonpush caret before its
  // callback has returned. Pointer motion remains state and is always
  // accepted, preserving title hover and drag semantics.
  const bool primary_pointer_report =
      (input.type == RuntimeInputType::kPointerDown && input.button == 0) ||
      (input.type == RuntimeInputType::kPointerUp && input.button == 0);
  if (!replaying_deferred_surface_input_ && primary_pointer_report &&
      pending_runtime_commands_.empty() && !surface_barrier_chain_active_ &&
      deferred_surface_inputs_.empty()) {
    const bool complete_gesture_pending = std::any_of(
        pointer_states_.begin(), pointer_states_.end(),
        [](const auto& item) {
          const PointerState& pointer = item.second;
          return !pointer.reported_down && !pointer.edges.empty();
        });
    if (complete_gesture_pending) return;
  }
  if (!replaying_deferred_surface_input_ &&
      (!pending_runtime_commands_.empty() || surface_barrier_chain_active_ ||
       !deferred_surface_inputs_.empty())) {
    QueueDeferredSurfaceInput(input);
    return;
  }
  // A deferred surface command is a private replacement for the native
  // synchronous image-open call. Input delivered while that call would have
  // occupied the engine thread must not hit a half-constructed layer tree or
  // leak through to the scene revealed when the resource becomes ready.
  if (!avoid_active_ && video_.HasFullscreenVideo() &&
      video_.FullscreenVideoSkippable() &&
      (input.type == RuntimeInputType::kPointerDown ||
       input.type == RuntimeInputType::kKeyDown ||
       input.type == RuntimeInputType::kBack)) {
    video_.SkipFullscreenVideo();
    return;
  }
  if (!avoid_active_ && renderer_.transition_active() &&
      renderer_.transition_skippable() &&
      (input.type == RuntimeInputType::kPointerDown ||
       input.type == RuntimeInputType::kKeyDown ||
       input.type == RuntimeInputType::kBack)) {
    // CArtemis's transition input state calls CTween::Finish; the triggering
    // push is consumed rather than leaking into the newly evolved scene. The
    // native status dispatcher also reports the skip to the scenario before
    // its next script batch.
    renderer_.FinishTransition();
    script_.variables().Set("s.clickskip", Value(int64_t{1}));
    transition_input_blocked_until_tick_ = true;
    return;
  }
  switch (input.type) {
    case RuntimeInputType::kPointerDown: {
      PointerState& pointer = pointer_states_[input.pointer_id];
      pointer.x = input.x;
      pointer.y = input.y;
      const bool primary = input.button == 0;
      if (primary) {
        if (!pointer.reported_down) pointer.edges.push_back(true);
        pointer.reported_down = true;
      }
      script_.SetPointer(input.x, input.y, input.pointer_id,
                         pointer.reported_down, false);
      SetNativeKey(PointerButtonKey(input.button), true);
      break;
    }
    case RuntimeInputType::kPointerMove: {
      PointerState& pointer = pointer_states_[input.pointer_id];
      pointer.x = input.x;
      pointer.y = input.y;
      script_.SetPointer(input.x, input.y, input.pointer_id,
                         pointer.reported_down, false);
      break;
    }
    case RuntimeInputType::kPointerUp: {
      PointerState& pointer = pointer_states_[input.pointer_id];
      pointer.x = input.x;
      pointer.y = input.y;
      const bool primary = input.button == 0;
      if (primary) {
        if (pointer.reported_down) pointer.edges.push_back(false);
        pointer.reported_down = false;
      }
      script_.SetPointer(input.x, input.y, input.pointer_id,
                         pointer.reported_down, false);
      SetNativeKey(PointerButtonKey(input.button), false, true,
                   input.pointer_id);
      break;
    }
    case RuntimeInputType::kPointerScroll: {
      PointerState& pointer = pointer_states_[input.pointer_id];
      pointer.x = input.x;
      pointer.y = input.y;
      script_.SetPointer(input.x, input.y, input.pointer_id,
                         pointer.reported_down, false);
      if (input.delta_y != 0) {
        const int64_t key = input.delta_y > 0 ? 136 : 137;
        SetNativeKey(key, true);
        SetNativeKey(key, false);
      }
      break;
    }
    case RuntimeInputType::kKeyDown:
      SetNativeKey(input.key, true);
      break;
    case RuntimeInputType::kKeyUp:
      SetNativeKey(input.key, false);
      break;
    case RuntimeInputType::kBack:
      SetNativeKey(27, true);
      SetNativeKey(27, false);
      break;
    default:
      break;
  }
  renderer_.SetInputWaiting(
      !avoid_active_ && native_ui_mode_ == NativeUiMode::kNormal &&
      script_.CanShowWaitGlyph());
}

void ArtemisRuntime::SendSurfaceInput(const RuntimeInput& input) {
  RuntimeInput logical = input;
  switch (logical.type) {
    case RuntimeInputType::kPointerDown:
    case RuntimeInputType::kPointerMove:
    case RuntimeInputType::kPointerUp:
    case RuntimeInputType::kPointerScroll: {
      const ArtemisPresentationViewport viewport =
          ComputeArtemisPresentationViewport(
              renderer_.width(), renderer_.height(), surface_width(),
              surface_height());
      MapArtemisSurfacePointToLogical(
          viewport, renderer_.width(), renderer_.height(), &logical.x,
          &logical.y);
      if (logical.type != RuntimeInputType::kPointerScroll) {
        MapArtemisSurfaceDeltaToLogical(
            viewport, renderer_.width(), renderer_.height(),
            &logical.delta_x, &logical.delta_y);
      }
      break;
    }
    default:
      break;
  }
  SendInput(logical);
}

bool ArtemisRuntime::ExecuteSystemVariable(const RuntimeTag& tag,
                                           VariableStore* variables) {
  if (variables == nullptr) return false;
  const std::string name = AttributeString(tag, "name");
  const std::string system = Lower(AttributeString(tag, "system"));
  if (name.empty() || system.empty()) return false;
  const auto local_attribute = tag.attributes.find("local");
  const auto writelocal_attribute = tag.attributes.find("writelocal");
  const bool local =
      (local_attribute != tag.attributes.end() &&
       local_attribute->second.ToBoolean()) ||
      (writelocal_attribute != tag.attributes.end() &&
       writelocal_attribute->second.ToBoolean());
  const auto set = [&](const std::string& variable, Value value) {
    variables->Set(variable, std::move(value), local);
  };
  if (system == "get_exe_parameter") {
    // The desktop engine exposes launch key/value pairs as a variable tree.
    // AetherKiri does not currently pass Artemis-specific process arguments,
    // so the faithful representation is an empty tree rather than a scalar
    // zero (which would make the destination itself appear to exist).
    variables->DeleteTree(name, local);
  } else if (system == "locale") {
    set(name, Value("ja_JP"));
  } else if (system == "language") {
    set(name, Value("ja"));
  } else if (system == "fullscreen" || system == "minimize" ||
             system == "window_active" || system == "ime") {
    set(name, Value(int64_t{0}));
  } else if (system == "date" || system == "time") {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    // Artemis returns date/time as a variable map.  The target's save and
    // backlog scripts consume all six fields even when they request "date".
    set(name + ".year", Value(static_cast<int64_t>(local.tm_year + 1900)));
    set(name + ".month", Value(static_cast<int64_t>(local.tm_mon + 1)));
    set(name + ".day", Value(static_cast<int64_t>(local.tm_mday)));
    set(name + ".hour", Value(static_cast<int64_t>(local.tm_hour)));
    set(name + ".minute", Value(static_cast<int64_t>(local.tm_min)));
    set(name + ".second", Value(static_cast<int64_t>(local.tm_sec)));
  } else if (system == "get_sound_info") {
    const auto id_attribute = tag.attributes.find("id");
    const bool has_id = id_attribute != tag.attributes.end();
    const std::string id =
        has_id ? id_attribute->second.ToString() : std::string();
    const auto write_status = [&](const std::string& prefix,
                                  const ArtemisSoundInfo& sound) {
      set(prefix + ".playing", Value(static_cast<int64_t>(sound.playing)));
      set(prefix + ".gain", Value(static_cast<int64_t>(std::lround(sound.gain))));
      set(prefix + ".pan", Value(static_cast<int64_t>(std::lround(sound.pan))));
    };

    if (has_id) {
      const auto sounds = audio_.GetSoundInfo(id);
      if (sounds.empty()) {
        // The native id-specific branch writes only `.playing` when the
        // requested SE id is unknown.
        set(name + ".playing", Value(int64_t{0}));
      } else {
        write_status(name, sounds.front());
      }
    } else {
      const auto sounds = audio_.GetSoundInfo();
      const auto bgm = std::find_if(
          sounds.begin(), sounds.end(),
          [](const ArtemisSoundInfo& sound) { return sound.id == "bgm"; });
      if (bgm != sounds.end()) {
        write_status(name, *bgm);
      } else {
        set(name + ".playing", Value(int64_t{0}));
        set(name + ".gain", Value(int64_t{1000}));
        set(name + ".pan", Value(int64_t{0}));
      }

      size_t index = 0;
      for (const ArtemisSoundInfo& sound : sounds) {
        if (sound.id == "bgm") continue;
        const std::string prefix = name + "." + std::to_string(index++);
        set(prefix + ".id", Value(sound.id));
        write_status(prefix, sound);
      }
      set(name + ".size", Value(static_cast<int64_t>(index)));
    }
  } else {
    return false;
  }
  return true;
}

bool ArtemisRuntime::CompletePurchase(
    int result, const std::string& title, const std::string& description,
    const std::string& price, const std::string& token, int error_response,
    const std::string& error_message) {
  if (!purchase_pending_) return false;
  const std::string variable = purchase_result_variable_;
  purchase_pending_ = false;
  purchase_result_variable_.clear();
  if (!variable.empty()) {
    VariableStore& variables = script_.variables();
    variables.Set(variable, Value(static_cast<int64_t>(result)));
    variables.Set(variable + ".title", Value(title));
    variables.Set(variable + ".description", Value(description));
    variables.Set(variable + ".price", Value(price));
    variables.Set(variable + ".token", Value(token));
    variables.Set(variable + ".error_response",
                  Value(static_cast<int64_t>(error_response)));
    variables.Set(variable + ".error_message", Value(error_message));
  }
  return ResumeExternalWaitAndDispatchEvents("purchase");
}

bool ArtemisRuntime::CompleteCallNative(const std::string& result) {
  if (!call_native_pending_) return false;
  const std::string variable = call_native_result_variable_;
  call_native_pending_ = false;
  call_native_result_variable_.clear();
  if (!variable.empty()) script_.variables().Set(variable, Value(result));
  return ResumeExternalWaitAndDispatchEvents("callnative");
}

bool ArtemisRuntime::Execute(const RuntimeTag& tag, VariableStore* variables,
                             std::string* error) {
  aetherinternal::translation::SetRuntimeSkipping(
      "artemis", NativeSkipStatusActive());
  const std::string command = Lower(tag.name);
  native_command_coverage_.insert(command);
  if (!restoring_state_ && !completing_renderer_command_ &&
      ShouldJournal(command)) {
    RuntimeTag journal_tag = tag;
    if (StartsWith(command, "seton") &&
        AttributeString(journal_tag, "file").empty() &&
        !AttributeString(journal_tag, "label").empty() &&
        journal_tag.attributes.find("__aether_source_file") ==
            journal_tag.attributes.end()) {
      journal_tag.attributes.emplace("__aether_source_file",
                                     Value(script_.current_file()));
    }
    JournalCommand(journal_tag);
  }
  if (opened_ && !restoring_state_ && !completing_renderer_command_ &&
      !script_.direct_tag_dispatch_active()) {
    std::vector<std::string> surfaces;
    const auto add_surface = [&](const std::string& name) {
      const std::string value = AttributeString(tag, name);
      if (!value.empty() &&
          std::find(surfaces.begin(), surfaces.end(), value) ==
              surfaces.end()) {
        surfaces.push_back(value);
      }
    };
    if (command == "lyc" || command == "anime" ||
        command == "lyedit") {
      add_surface("file");
      add_surface("mask");
    } else if (command == "lyprop") {
      add_surface("intermediate_render_mask");
    }

    const auto is_scenario_surface = [](std::string surface) {
      std::replace(surface.begin(), surface.end(), '\\', '/');
      surface = Lower(std::move(surface));
      while (surface.rfind("./", 0) == 0) surface.erase(0, 2);
      if (surface == ":bg/black" || surface == ":bg/black.png" ||
          surface == "bg/black" || surface == "bg/black.png") {
        return false;
      }
      for (const char* prefix :
           {":bg/", "bg/", ":cg/", "cg/", ":ev/", "ev/", ":fa/",
            "fa/", ":fg/", "fg/"}) {
        if (surface.rfind(prefix, 0) == 0) return true;
      }
      return false;
    };
    const bool barrier_active = !pending_runtime_commands_.empty();
    const bool needs_background_load =
        std::any_of(surfaces.begin(), surfaces.end(),
                    [&](const std::string& surface) {
                      return is_scenario_surface(surface) &&
                             !renderer_.IsSurfaceCached(surface);
                    });
    if (barrier_active || needs_background_load) {
      std::vector<std::string> bound_surfaces;
      bool preload_failed = false;
      std::string preload_error;
      for (const std::string& surface : surfaces) {
        if (!renderer_.BindSurface(surface, true, &preload_error, true)) {
          preload_failed = true;
          break;
        }
        bound_surfaces.push_back(surface);
      }
      if (preload_failed) {
        for (const std::string& surface : bound_surfaces) {
          renderer_.UnbindSurface(surface);
        }
        bound_surfaces.clear();
        // Preserve ordering behind an existing private barrier even when the
        // later command names an invalid image. Its normal dispatcher will
        // report that failure when the queue reaches it.
      }
      if (!preload_failed || barrier_active) {
        const bool begin_barrier = pending_runtime_commands_.empty();
        if (!surface_barrier_chain_active_) {
          // Native CSurfaceManager::Load(file, false) completes within
          // CommandLyc. Our decoder is asynchronous, so freeze presentation
          // across every consecutive miss until the resumed script batch has
          // built all face-difference layers and reaches its frame boundary.
          renderer_.BeginSurfaceBarrierStage();
          surface_barrier_chain_active_ = true;
        }
        pending_runtime_commands_.push_back(
            PendingRuntimeCommand{tag, std::move(bound_surfaces)});
        if (begin_barrier) script_.BeginExternalWait("surface");
        return true;
      }
    }
  }
  if (command == "__aether_restore_runtime_state") {
    return RestoreRuntimeStateTag(tag);
  }
  if (command == "wait") {
    const std::string sound = AttributeString(tag, "se");
    if (tag.attributes.find("se") != tag.attributes.end()) {
      const auto sounds = audio_.GetSoundInfo(sound);
      const auto playing = std::find_if(
          sounds.begin(), sounds.end(), [](const ArtemisSoundInfo& value) {
            return value.playing;
          });
      if (playing == sounds.end()) return true;
      const auto time = tag.attributes.find("time");
      if (time == tag.attributes.end()) {
        script_.BeginExternalWait("sound:" + sound);
      } else if (playing->start_time_ms != 0) {
        const int64_t offset = static_cast<int64_t>(time->second.ToNumber());
        const int64_t deadline =
            static_cast<int64_t>(playing->start_time_ms) + offset;
        const auto input = tag.attributes.find("input");
        const bool input_wait =
            input != tag.attributes.end() && input->second.ToNumber() == 1.0;
        script_.BeginTimeWaitUntil(
            deadline > 0 ? static_cast<uint64_t>(deadline) : 0u,
            input_wait);
      }
      return true;
    }
    const std::string video = AttributeString(tag, "video");
    if (!video.empty()) {
      if (video_.IsPlaying(video)) {
        script_.BeginExternalWait("video:" + video);
      }
      return true;
    }
  }
  if (command == "reset") {
    // CArtemis::CommandReset in all three native runtimes saves the global
    // variable store before reinitializing the engine.  The target title flow
    // relies on this implicit save to retain ending/unlock flags.
    if (!restoring_state_ && !script_.SavePersistentVariables(error)) {
      return false;
    }
    layer_events_.clear();
    disabled_layer_events_.clear();
    sound_events_.clear();
    video_events_.clear();
    key_events_.clear();
    key_repeat_events_.clear();
    ResetKeyRoles();
    native_events_.clear();
    deferred_surface_inputs_.clear();
    replaying_deferred_surface_input_ = false;
    pointer_states_.clear();
    pressed_layers_.clear();
    pressed_text_links_.clear();
    ClearTextLinkHover();
    dragged_layers_.clear();
    hovered_layers_.clear();
    audio_.SetMuted(false);
    audio_.Clear();
    video_.Clear();
    automode_allowed_ = false;
    automode_enabled_ = false;
    automode_stop_by_click_ = false;
    automode_stop_by_stop_ = false;
    automode_sync_sounds_.clear();
    automode_icons_.clear();
    backlog_icons_.clear();
    command_skip_allowed_ = false;
    command_skip_enabled_ = false;
    control_skip_enabled_ = false;
    skip_unread_ = false;
    already_read_mode_ = false;
    hide_allowed_ = false;
    backlog_allowed_ = false;
    hide_windows_.clear();
    backlog_hide_layers_.clear();
    native_ui_mode_ = NativeUiMode::kNormal;
    rclick_allowed_ = false;
    rclick_file_ = "rclick.iet";
    rclick_active_ = false;
    rclick_base_depth_ = 0;
    avoid_file_.clear();
    avoid_window_button_ = 0;
    avoid_active_ = false;
    mouse_autohide_ms_ = 0;
    automode_deadline_ms_ = 0;
    native_dialog_ = NativeDialogState{};
    call_native_pending_ = false;
    call_native_result_variable_.clear();
    renderer_.HideNativeDialog();
    script_.variables().Set("s.status.automode", Value(int64_t{0}));
    script_.variables().Set("s.status.commandskip", Value(int64_t{0}));
    script_.variables().Set("s.status.controlskip", Value(int64_t{0}));
    script_.variables().Set("s.status.avoid", Value(int64_t{0}));
    if (!restoring_state_) runtime_journal_.clear();
  } else if (command == "clear_all_layer") {
    layer_events_.clear();
    disabled_layer_events_.clear();
    pressed_layers_.clear();
    pressed_text_links_.clear();
    ClearTextLinkHover();
    dragged_layers_.clear();
    hovered_layers_.clear();
    video_.Clear();
  } else if (command == "lydel" || command == "lydel2" ||
             command == "animedel") {
    const std::string id = AttributeString(tag, "id");
    pressed_text_links_.clear();
    ClearTextLinkHover();
    video_.StopTree(id);
    // Native CLayer::ExecuteInner recomputes IsRollovered from the live layer
    // tree every frame.  Our top-listener cache therefore must not survive
    // deletion of a visible tree under the pointer: a retained listener below
    // it needs a fresh rollover on the following frame.  Keep unrelated layer
    // deletions from replaying hover effects by invalidating only pointers
    // that currently intersect the deleted tree.
    for (const auto& [pointer_id, pointer] : pointer_states_) {
      const std::vector<std::string> hits =
          renderer_.HitTest(pointer.x, pointer.y);
      if (std::any_of(hits.begin(), hits.end(),
                      [&](const std::string& hit) {
                        return IsDescendantId(hit, id);
                      })) {
        hovered_layers_.erase(pointer_id);
      }
    }
    const auto erase_layer_references = [&](auto* layers) {
      for (auto iterator = layers->begin(); iterator != layers->end();) {
        const std::string& event_id = iterator->second;
        if (event_id == id ||
            (event_id.size() > id.size() && event_id.rfind(id + ".", 0) == 0)) {
          iterator = layers->erase(iterator);
        } else {
          ++iterator;
        }
      }
    };
    erase_layer_references(&pressed_layers_);
    erase_layer_references(&hovered_layers_);
    for (auto iterator = dragged_layers_.begin();
         iterator != dragged_layers_.end();) {
      const std::string& event_id = iterator->second.id;
      if (event_id == id ||
          (event_id.size() > id.size() && event_id.rfind(id + ".", 0) == 0)) {
        iterator = dragged_layers_.erase(iterator);
      } else {
        ++iterator;
      }
    }
    for (auto iterator = layer_events_.begin(); iterator != layer_events_.end();) {
      const std::string event_id = AttributeString(iterator->second, "id");
      if (event_id == id ||
          (event_id.size() > id.size() && event_id.rfind(id + ".", 0) == 0)) {
        disabled_layer_events_.erase(iterator->first);
        iterator = layer_events_.erase(iterator);
      } else {
        ++iterator;
      }
    }
  } else if (command == "lyrename") {
    const std::string id = AttributeString(tag, "id");
    const std::string to = AttributeString(tag, "to").empty()
                               ? AttributeString(tag, "name")
                               : AttributeString(tag, "to");
    if (!renderer_.RenameLayerTree(id, to)) {
      Log(1, "layer", "Artemis layer was not found: " + id);
      return true;
    }
    video_.RenameTree(id, to);

    std::unordered_map<std::string, RuntimeTag> renamed_events;
    std::unordered_set<std::string> renamed_disabled;
    for (auto& item : layer_events_) {
      RuntimeTag event = std::move(item.second);
      std::string event_id = AttributeString(event, "id");
      event_id = RenameDescendantId(event_id, id, to);
      event.attributes["id"] = Value(event_id);
      const std::string key = EventKey(AttributeString(event, "type"), event_id);
      if (disabled_layer_events_.find(item.first) !=
          disabled_layer_events_.end()) {
        renamed_disabled.insert(key);
      }
      renamed_events.insert_or_assign(key, std::move(event));
    }
    layer_events_ = std::move(renamed_events);
    disabled_layer_events_ = std::move(renamed_disabled);

    const auto rename_pointer_ids = [&](auto* pointers) {
      for (auto& item : *pointers) {
        item.second = RenameDescendantId(item.second, id, to);
      }
    };
    rename_pointer_ids(&pressed_layers_);
    rename_pointer_ids(&hovered_layers_);
    for (auto& item : dragged_layers_) {
      item.second.id = RenameDescendantId(item.second.id, id, to);
    }
    for (PendingLayerEvent& pending : pending_layer_events_) {
      const std::string pending_id = AttributeString(pending.event, "id");
      pending.event.attributes["id"] =
          Value(RenameDescendantId(pending_id, id, to));
    }

    std::unordered_map<std::string, RuntimeTag> renamed_video_events;
    for (auto& item : video_events_) {
      std::string event_id = RenameDescendantId(item.first, id, to);
      RuntimeTag event = std::move(item.second);
      event.attributes["id"] = Value(event_id);
      renamed_video_events.insert_or_assign(std::move(event_id),
                                            std::move(event));
    }
    video_events_ = std::move(renamed_video_events);
    const auto rename_set = [&](std::unordered_set<std::string>* values) {
      std::unordered_set<std::string> renamed_values;
      for (const std::string& value : *values) {
        renamed_values.insert(RenameDescendantId(value, id, to));
      }
      *values = std::move(renamed_values);
    };
    rename_set(&hide_windows_);
    rename_set(&backlog_hide_layers_);
    for (auto& [message, icon] : automode_icons_) {
      (void)message;
      icon.layer = RenameDescendantId(icon.layer, id, to);
    }
    for (auto& [message, icon] : backlog_icons_) {
      (void)message;
      icon.layer = RenameDescendantId(icon.layer, id, to);
    }
    return true;
  }
  if (command == "lyevent") return ConfigureLayerEvent(tag);
  if (command == "lydrag") {
    const auto point = script_.MousePoint();
    PointerState& pointer = pointer_states_[point.id];
    pointer.x = point.x;
    pointer.y = point.y;
    return BeginLayerDrag(point.id, AttributeString(tag, "id"), point.x,
                          point.y);
  }
  const auto layer_event_type = [&]() -> std::string {
    if (command == "setonclick" || command == "delonclick") return "click";
    if (command == "setonrollover" || command == "delonrollover") return "rollover";
    if (command == "setonrollout" || command == "delonrollout") return "rollout";
    if (command == "setondragin" || command == "delondragin") return "dragin";
    if (command == "setondrag" || command == "delondrag") return "drag";
    if (command == "setondragout" || command == "delondragout") return "dragout";
    return {};
  }();
  if (!layer_event_type.empty()) {
    RuntimeTag event = tag;
    event.attributes["type"] = Value(layer_event_type);
    if (StartsWith(command, "delon")) event.attributes["mode"] = Value("delete");
    return ConfigureLayerEvent(event);
  }
  if (command == "setonsoundfinish") {
    sound_events_[AttributeString(tag, "id").empty()
                      ? "bgm"
                      : AttributeString(tag, "id")] = tag;
    return true;
  }
  if (command == "delonsoundfinish") {
    sound_events_.erase(AttributeString(tag, "id").empty()
                            ? "bgm"
                            : AttributeString(tag, "id"));
    return true;
  }
  if (command == "setonvideofinish") {
    video_events_[AttributeString(tag, "id")] = tag;
    return true;
  }
  if (command == "delonvideofinish") {
    video_events_.erase(AttributeString(tag, "id"));
    return true;
  }
  if (command == "setonpush" || command == "delonpush") {
    return ConfigureKeyEvent(tag);
  }
  if (command == "keyconfig") return ConfigureKeyRole(tag);
  if ((StartsWith(command, "seton") || StartsWith(command, "delon")) &&
      ConfigureNativeEvent(tag)) {
    return true;
  }
  if (command == "automode") {
    NativeIconInfo& icon = automode_icons_[renderer_.current_message()];
    if (const auto layer = tag.attributes.find("layer");
        layer != tag.attributes.end()) {
      icon.enabled = true;
      icon.layer = layer->second.ToString();
    } else {
      icon.enabled = false;
    }
    if (const auto enabled = tag.attributes.find("__aether_icon_enabled");
        enabled != tag.attributes.end()) {
      icon.enabled = enabled->second.ToBoolean();
    }
    if (const auto found = tag.attributes.find("stopbyclick");
        found != tag.attributes.end()) {
      automode_stop_by_click_ = found->second.ToBoolean();
    }
    if (const auto found = tag.attributes.find("stopbystop");
        found != tag.attributes.end()) {
      automode_stop_by_stop_ = found->second.ToBoolean();
    }
    if (const auto found = tag.attributes.find("syncse");
        found != tag.attributes.end()) {
      automode_sync_sounds_ = SplitComma(found->second.ToString());
    }
    const auto allow = tag.attributes.find("allow");
    const bool enabled = allow == tag.attributes.end() ||
                         allow->second.ToString() != "0";
    if (!enabled && !SetAutoMode(false, false)) return false;
    automode_allowed_ = enabled;
    return true;
  }
  if (command == "skip") {
    const auto allow = tag.attributes.find("allow");
    const bool enabled = allow == tag.attributes.end() ||
                         allow->second.ToString() != "0";
    if (!enabled) {
      if (!SetCommandSkip(false, false) || !SetControlSkip(false, false)) {
        return false;
      }
    }
    command_skip_allowed_ = enabled;
    if (const auto unread = tag.attributes.find("unread");
        unread != tag.attributes.end()) {
      skip_unread_ = unread->second.ToString() != "0";
    }
    return true;
  }
  if (command == "alreadyread") {
    already_read_mode_ = AttributeString(tag, "mode") != "0";
    return true;
  }
  if (command == "hide") {
    const auto allow = tag.attributes.find("allow");
    hide_allowed_ = allow == tag.attributes.end() ||
                    allow->second.ToString() != "0";
    if (const auto window = tag.attributes.find("window");
        window != tag.attributes.end()) {
      hide_windows_.clear();
      for (const std::string& id : SplitComma(window->second.ToString())) {
        hide_windows_.insert(id);
      }
    }
    return true;
  }
  if (command == "backlog") {
    NativeIconInfo& icon = backlog_icons_[renderer_.current_message()];
    if (const auto layer = tag.attributes.find("layer");
        layer != tag.attributes.end()) {
      icon.enabled = true;
      icon.layer = layer->second.ToString();
    } else {
      icon.enabled = false;
    }
    if (const auto enabled = tag.attributes.find("__aether_icon_enabled");
        enabled != tag.attributes.end()) {
      icon.enabled = enabled->second.ToBoolean();
    }
    const auto allow = tag.attributes.find("allow");
    backlog_allowed_ = allow == tag.attributes.end() ||
                       allow->second.ToString() != "0";
    if (const auto hide = tag.attributes.find("hide");
        hide != tag.attributes.end()) {
      backlog_hide_layers_.clear();
      for (const std::string& id : SplitComma(hide->second.ToString())) {
        backlog_hide_layers_.insert(id);
      }
    }
    // Backlog data/configuration is owned by the text renderer.
  }
  if (command == "rclick") {
    const auto allow = tag.attributes.find("allow");
    rclick_allowed_ = allow == tag.attributes.end() ||
                      allow->second.ToString() != "0";
    const auto file = tag.attributes.find("file");
    if (file != tag.attributes.end()) rclick_file_ = file->second.ToString();
    return true;
  }
  if (command == "avoid") {
    // CommandAvoid uses map::operator[] for both attributes: omitting them
    // actively clears the configured file and restores windowbutton to zero.
    if (avoid_active_) SetAvoid(false);
    avoid_file_ = AttributeString(tag, "file");
    avoid_window_button_ = std::atoi(
        AttributeString(tag, "windowbutton").c_str());
    return true;
  }
  if (command == "mouse") {
    const auto autohide = tag.attributes.find("autohide");
    if (autohide != tag.attributes.end()) {
      mouse_autohide_ms_ = static_cast<int64_t>(
          std::strtoll(autohide->second.ToString().c_str(), nullptr, 10));
    }
    return true;
  }
  if (command == "dialog") {
    BeginNativeDialog(tag);
    return true;
  }
  if (command == "debug") {
    // CommandDebug in main, compatible and compatible-v2 updates mode and
    // level only when their attributes are present. A valid server port also
    // records the optional server_root used by the native remote debugger.
    if (const auto mode = tag.attributes.find("mode");
        mode != tag.attributes.end()) {
      debug_mode_ = std::atoi(mode->second.ToString().c_str());
    }
    if (const auto level = tag.attributes.find("level");
        level != tag.attributes.end()) {
      debug_level_ = std::atoi(level->second.ToString().c_str());
    }
    if (const auto server = tag.attributes.find("server");
        server != tag.attributes.end()) {
      const int port = std::atoi(server->second.ToString().c_str());
      if (port >= 1024 && port <= 49151) {
        debug_server_port_ = static_cast<uint16_t>(port);
        debug_server_root_ = AttributeString(tag, "server_root");
      }
    }
    return true;
  }
  if (command == "debugprint") {
    // CommandDebugprint in all three SOs defaults level to zero and prefixes
    // the message with the current script file and source line.
    std::string file;
    const auto frames = script_.GetScriptStack();
    if (!frames.empty()) {
      const auto found = frames.back().fields.find("file");
      if (found != frames.back().fields.end()) file = found->second.ToString();
    }
    const int level = static_cast<int>(
        tag.attributes.count("level") != 0
            ? tag.attributes.at("level").ToNumber()
            : 0);
    Log(level, "script",
        file + "(" + std::to_string(tag.line) + "): " +
            AttributeString(tag, "data"));
    return true;
  }
  if (command == "debugreload") {
    // Native CommandDebugreload clears the script callback registry and calls
    // LoadScript for every live caret. Preserve caret/local-frame state while
    // recreating Lua and reparsing those documents.
    ScriptEngineError reload_error;
    if (!script_.ReloadScripts(&reload_error)) {
      if (error != nullptr) {
        *error = reload_error.file + ":" +
                 std::to_string(reload_error.line) + ": " +
                 reload_error.message;
      }
      return false;
    }
    return true;
  }
  if (command == "callnative") {
    // All three native implementations use map::operator[] for result,
    // module, method and param, then assign CPlatform::CallNativeMethod's
    // returned string to the requested script variable.
    const std::string result_variable = AttributeString(tag, "result");
    const std::string argument =
        "module=" + FormEncode(AttributeString(tag, "module")) +
        "&method=" + FormEncode(AttributeString(tag, "method")) +
        "&param=" + FormEncode(AttributeString(tag, "param"));
    if (logger_ == nullptr ||
        !logger_->PlatformRequest("call_native", argument)) {
      if (!result_variable.empty()) {
        script_.variables().Set(result_variable, Value(""));
      }
      return true;
    }
    call_native_pending_ = true;
    call_native_result_variable_ = result_variable;
    script_.BeginExternalWait("callnative");
    return true;
  }
  if (command == "statusbar") {
    const auto visible = tag.attributes.find("visible");
    const bool enabled =
        visible != tag.attributes.end() && visible->second.ToString() != "0";
    script_.variables().Set("s.status.statusbar",
                            Value(static_cast<int64_t>(enabled ? 1 : 0)));
    if (logger_ != nullptr) {
      logger_->PlatformRequest("status_bar", enabled ? "1" : "0");
    }
    return true;
  }
  if (command == "openbrowser") {
    if (logger_ != nullptr) {
      logger_->PlatformRequest("open_browser", AttributeString(tag, "url"));
    }
    return true;
  }
  if (command == "caption" || command == "ime" || command == "vibrate" ||
      command == "trophy") {
    // These handlers are literal four-byte returns in libartemis.so,
    // libartemis-compatible.so and libartemis-compatible-v2.so.  They are
    // registered built-ins, so they must win over same-named script macros,
    // but intentionally have no runtime side effect on these builds.
    return true;
  }
  if (command == "exec") {
    const std::string requested = Lower(AttributeString(tag, "command"));
    const auto mode = tag.attributes.find("mode");
    if (requested == "automode") {
      return SetAutoMode(mode == tag.attributes.end()
                             ? !automode_enabled_
                             : mode->second.ToString() != "0",
                         true);
    }
    if (requested == "skip") {
      return SetCommandSkip(mode == tag.attributes.end()
                                ? !command_skip_enabled_
                                : mode->second.ToString() != "0",
                            true);
    }
    if (requested == "rclick") return DispatchRclick();
    if (requested == "hide") {
      return native_ui_mode_ == NativeUiMode::kHide ? LeaveHide()
                                                    : EnterHide();
    }
    if (requested == "backlog") {
      return native_ui_mode_ == NativeUiMode::kBacklog ? LeaveBacklog()
                                                       : EnterBacklog();
    }
    // CommandExec silently returns for an empty or unknown command in all
    // inspected native Artemis variants. Older menu scripts use a bare
    // [exec] after platform-specific branches, so treating it as an error
    // leaves an otherwise complete settings page frozen in STATUS_ERROR.
    return true;
  }
  if (command == "stop" && automode_enabled_ && automode_stop_by_stop_) {
    if (!SetAutoMode(false, true)) return false;
  }
  if (command == "save") {
    const std::string file = AttributeString(tag, "file");
    return file.empty() ? script_.SavePersistentVariables(error)
                        : SaveStateFile(file, error);
  }
  if (command == "load") {
    std::string load_error;
    if (!LoadStateFile(AttributeString(tag, "file"), &load_error)) {
      // CSaveData::Load returns an error flag when the file cannot be opened
      // or decoded, but CommandLoad is void and leaves the live caret in
      // place. Shipped menus rely on the command after [load] to jump to
      // their own error dialog; promoting this result to a script error makes
      // an empty save slot freeze the entire game instead.
      Log(1, "load", load_error);
    }
    if (error != nullptr) error->clear();
    return true;
  }
  if (command == "file") return ExecuteFileCommand(tag, error);
  if (command == "takess") {
    renderer_.TakeScreenshot();
    return true;
  }
  if (command == "savess") return SaveScreenshot(tag, false, error);
  if (command == "lysave") return SaveScreenshot(tag, true, error);
  if (command == "autosave") {
    const std::string allow = AttributeString(tag, "allow");
    if (allow == "0" || allow == "1" || allow == "2") {
      autosave_mode_ = allow[0] - '0';
    }
    return true;
  }
  if (command == "slider") return CreateNativeSlider(tag);
  if (command == "uidel") {
    DeleteNativeSlider(AttributeString(tag, "id"));
    return true;
  }
  if (command == "unison") {
    // CSaveData::Unison is a synchronous info/upload/download transaction.
    // CommandUnison only writes s.result and logs when the returned error
    // string is non-empty.
    const std::string unison_error = http_.Unison(tag);
    if (!unison_error.empty()) {
      script_.variables().Set("s.result", Value(unison_error));
      Log(1, "unison", unison_error);
    }
    return true;
  }
  if (command == "purchase") {
    // CommandPurchase ignores a second request while billing is pending.
    if (purchase_pending_) return true;
    purchase_pending_ = true;
    purchase_result_variable_ = AttributeString(tag, "varname");
    const auto purchase_attribute = tag.attributes.find("purchase");
    const auto consume_attribute = tag.attributes.find("consume");
    const bool purchase =
        purchase_attribute == tag.attributes.end() ||
        purchase_attribute->second.ToString() != "0";
    const bool consume =
        consume_attribute != tag.attributes.end() &&
        consume_attribute->second.ToString() != "0";
    const std::string argument =
        "key=" + FormEncode(AttributeString(tag, "key")) +
        "&sku=" + FormEncode(AttributeString(tag, "sku")) +
        "&purchase=" + (purchase ? "1" : "0") +
        "&consume=" + (consume ? "1" : "0");
    script_.BeginExternalWait("purchase");
    if (logger_ == nullptr ||
        !logger_->PlatformRequest("purchase", argument)) {
      CompletePurchase(-1, "", "", "", "", -1,
                       "In App Billing is unavailable");
    }
    return true;
  }
  if (command == "httpget" || command == "httppost") {
    // CArtemisHttp owns one request. A second command while it is active is
    // ignored and leaves the current HTTP wait untouched.
    if (http_.active()) return true;
    script_.variables().Set("s.http.cancel", Value(int64_t{0}));
    std::string http_error;
    if (!http_.Start(tag, &http_error)) {
      const std::string code = AttributeString(tag, "varname_code");
      const std::string data = AttributeString(tag, "varname_data");
      if (!code.empty()) script_.variables().Set(code, Value(int64_t{-1}));
      if (!data.empty()) script_.variables().Set(data, Value(""));
      Log(1, "http", http_error);
      return true;
    }
    script_.BeginExternalWait("http");
    return true;
  }
  if (command == "video") {
    std::string video_error;
    if (!video_.Play(tag, &video_error)) {
      // CommandVideo logs CArtemisPackFile/open-decoder failures and returns
      // without entering STATUS_VIDEO.
      Log(1, "video", video_error);
      if (error != nullptr) error->clear();
      return true;
    }
    // The three native Artemis variants append only the id-bearing branch of
    // CommandVideo to CSaveData's layer-command map, and only after the media
    // was opened successfully. Fullscreen videos have no id and must not be
    // resurrected by Continue.
    if (!restoring_state_ && !completing_renderer_command_ &&
        tag.attributes.find("id") != tag.attributes.end()) {
      JournalCommand(tag);
    }
    if (tag.attributes.find("id") == tag.attributes.end()) {
      script_.BeginExternalWait("video");
    }
    return true;
  }
  if (command == "var") {
    if (renderer_.Execute(tag, variables, error)) return true;
    return ExecuteSystemVariable(tag, variables);
  }
  if (audio_.Handles(command)) {
    if (command == "voice" || command == "/voice") {
      // CommandVoice has two independent effects in the native dispatcher:
      // sound playback and preserving the paired tags in the current
      // message CScriptBlock list for backlog reconstruction.
      std::string text_error;
      if (!renderer_.Execute(tag, variables, &text_error) &&
          !text_error.empty()) {
        Log(1, "voice", text_error);
      }
    }
    std::string audio_error;
    const bool audio_executed = audio_.Execute(tag, &audio_error);
    if (!audio_executed) {
      // CommandSeplay/CommandBgmplay log CSoundManager::Open failures and
      // return to the script dispatcher; missing or unsupported audio never
      // changes the Artemis script status to an error.
      Log(1, "audio", audio_error);
    } else if (!restoring_state_ && !completing_renderer_command_) {
      UpdatePersistentBgmJournal(tag);
    }
    if (error != nullptr) error->clear();
    return true;
  }
  std::string render_error;
  const bool rendered = renderer_.Execute(tag, variables, &render_error);
  JournalTweenLayerDeletions();
  if (!rendered) {
    if (render_error.rfind("unsupported Artemis renderer command:", 0) == 0 ||
        render_error.empty()) {
      // CArtemis::Command falls through to CommandMacro after its built-in
      // dispatch table. CommandMacro logs a level-1 diagnostic when no macro
      // matches, then returns without changing the script status. Runtime
      // journal replay must use the same non-fatal path as normal script
      // dispatch; otherwise a historical compatibility command makes Continue
      // fail after the save has already restored its script stack.
      Log(1, "command",
          render_error.empty() ? "unsupported Artemis command: " + tag.name
                               : render_error);
      if (error != nullptr) error->clear();
      return true;
    }
    // Native layer/image/transition commands report load and parameter
    // failures through CArtemis::Log; their void dispatchers do not abort the
    // current caret.
    Log(1, "renderer", render_error);
    if (error != nullptr) error->clear();
    return true;
  }
  if (NativeSkipStatusActive()) {
    if (command == "@" || command == "wait") {
      if (renderer_.text_tween_wait_active()) {
        renderer_.FinishTextTweenWait();
      } else {
        renderer_.FinishInputTextTween();
      }
    }
    if (command == "trans" && renderer_.transition_active()) {
      // CommandTrans enters STATUS_TRANSITION before Execute evaluates skip.
      // Native completes it within the same Execute call, so do not expose a
      // one-frame transition or install an external wait in this case.
      renderer_.FinishTransition();
      renderer_.DrainTransitionCompletion();
      script_.variables().Set("s.clickskip", Value(int64_t{1}));
    }
  }
  // DisableLink removes the three per-character listeners immediately; it
  // must not emit a synthetic rollout on the following host frame.
  if (command == "linkdisable") ClearTextLinkHover();
  if (command == "lytween") {
    const auto sync = tag.attributes.find("sync");
    if (sync != tag.attributes.end() && sync->second.ToBoolean()) {
      script_.BeginExternalWait("tween");
    }
  }
  if (command == "trans" && renderer_.transition_active()) {
    script_.BeginExternalWait("transition");
  }
  // Native CommandScein/CommandSceout only assign the show/hide tween and
  // record their script block (libartemis 0x57f37c/0x57f458). They never call
  // SetStatus. An implicit wait here is captured by a nested menu call and
  // can restore STATUS_TRANSITION after the animation has already completed.
  // Only an explicit scenario wait below suspends the caller for text tweens.
  if (command == "wait" && renderer_.text_tween_wait_active()) {
    const auto scenario_attribute = tag.attributes.find("scenario");
    const int scenario =
        scenario_attribute == tag.attributes.end()
            ? 0
            : static_cast<int>(scenario_attribute->second.ToNumber());
    if (scenario == 1 || scenario == 2) {
      const auto input_attribute = tag.attributes.find("input");
      const bool input =
          input_attribute != tag.attributes.end() &&
          static_cast<int>(input_attribute->second.ToNumber()) == 1;
      script_.BeginScenarioTextWait(
          scenario == 1 ? "text_tween" : "text_clear_tween", input);
    }
  }
  return true;
}

bool ArtemisRuntime::MaterializeEmoteFiles(
    const std::vector<std::string>& logical_files,
    std::vector<std::string>* physical_files, std::string* error) {
  if (physical_files == nullptr) return false;
  physical_files->clear();
  std::filesystem::path cache_root = cache_root_;
  if (cache_root.empty()) {
    std::error_code temporary_error;
    cache_root = std::filesystem::temp_directory_path(temporary_error);
    if (temporary_error) {
      if (error != nullptr) {
        *error = "unable to resolve the Artemis E-mote cache directory: " +
                 temporary_error.message();
      }
      return false;
    }
    cache_root /= "aetherkiri-artemis-emote-cache";
  } else {
    cache_root /= "artemis-emote";
  }
  std::error_code filesystem_error;
  std::filesystem::create_directories(cache_root, filesystem_error);
  if (filesystem_error) {
    if (error != nullptr) {
      *error = "unable to create the Artemis E-mote cache: " +
               filesystem_error.message();
    }
    return false;
  }

  for (const std::string& logical : logical_files) {
    {
      std::lock_guard<std::mutex> lock(emote_materialize_mutex_);
      const auto cached = emote_materialized_files_.find(logical);
      if (cached != emote_materialized_files_.end()) {
        std::error_code cached_error;
        if (std::filesystem::is_regular_file(cached->second, cached_error) &&
            !cached_error) {
          physical_files->push_back(cached->second);
          continue;
        }
        emote_materialized_files_.erase(cached);
      }
    }

    std::vector<uint8_t> bytes;
    storage::PfError storage_error;
    if (!vfs_.ReadAll(logical, &bytes, &storage_error)) {
      if (error != nullptr) {
        *error = "unable to load E-mote resource " + logical + ": " +
                 storage_error.message;
      }
      physical_files->clear();
      return false;
    }
    const bool decrypted = DecryptArtemisEncryptedPsb(&bytes);
    if (decrypted) {
      spdlog::debug("Decrypted protected Artemis E-mote PSB: {}",
                    logical);
    }
    const std::string digest =
        HexDigest(storage::ComputeSha1(bytes.data(), bytes.size()));
    std::string extension =
        std::filesystem::u8path(logical).extension().u8string();
    if (extension.size() > 16u ||
        !std::all_of(extension.begin(), extension.end(),
                     [](unsigned char value) {
                       return value == '.' || value == '_' || value == '-' ||
                              std::isalnum(value);
                     })) {
      extension = ".psb";
    }
    const std::filesystem::path destination =
        cache_root / std::filesystem::u8path(digest + extension);
    const uintmax_t existing_size =
        std::filesystem::file_size(destination, filesystem_error);
    if (filesystem_error || existing_size != bytes.size()) {
      filesystem_error.clear();
      const std::filesystem::path temporary =
          destination.string() + ".tmp-" + std::to_string(next_emote_handle_);
      {
        std::ofstream stream(temporary,
                             std::ios::binary | std::ios::trunc);
        if (!stream) {
          if (error != nullptr) {
            *error = "unable to create cached E-mote resource";
          }
          physical_files->clear();
          return false;
        }
        if (!bytes.empty()) {
          stream.write(reinterpret_cast<const char*>(bytes.data()),
                       static_cast<std::streamsize>(bytes.size()));
        }
        stream.flush();
        if (!stream) {
          stream.close();
          std::filesystem::remove(temporary, filesystem_error);
          if (error != nullptr) {
            *error = "unable to write complete cached E-mote resource";
          }
          physical_files->clear();
          return false;
        }
      }
      std::filesystem::rename(temporary, destination, filesystem_error);
      if (filesystem_error) {
        std::error_code exists_error;
        if (!std::filesystem::is_regular_file(destination, exists_error)) {
          std::filesystem::remove(temporary, exists_error);
          if (error != nullptr) {
            *error = "unable to publish cached E-mote resource: " +
                     filesystem_error.message();
          }
          physical_files->clear();
          return false;
        }
        std::filesystem::remove(temporary, exists_error);
      }
    }
    const std::string physical = destination.u8string();
    {
      std::lock_guard<std::mutex> lock(emote_materialize_mutex_);
      emote_materialized_files_[logical] = physical;
    }
    physical_files->push_back(physical);
  }
  return true;
}

void ArtemisRuntime::PrewarmEmoteTemplates() {
#if defined(AETHERARTEMIS_EMOTE_BRIDGE) && \
    defined(__APPLE__) && TARGET_OS_IPHONE
  if (emote_templates_prewarm_attempted_ || emote_players_.empty()) return;
  const char* setting = std::getenv("AETHERKIRI_EMOTE_PREWARM");
  if (setting != nullptr && *setting != '\0' &&
      std::strcmp(setting, "0") == 0) {
    return;
  }

  uint32_t width = 0;
  uint32_t height = 0;
  bool automatic_progress = true;
  for (const auto& [handle, state] : emote_players_) {
    (void)handle;
    if (!state.bridge) continue;
    width = state.width;
    height = state.height;
    automatic_progress = state.automatic_progress;
    break;
  }
  if (width == 0 || height == 0) return;
  emote_templates_prewarm_attempted_ = true;

  struct Candidate {
    std::string logical;
    uint64_t size = 0;
  };
  std::vector<Candidate> candidates;
  for (const auto& archive : vfs_.archives()) {
    if (!archive) continue;
    for (const storage::PfEntry& entry : archive->entries()) {
      const std::string lower = Lower(entry.path);
      if (lower.size() < 4 ||
          lower.compare(lower.size() - 4, 4, ".psb") != 0 ||
          entry.size == 0) {
        continue;
      }
      candidates.push_back({entry.path, entry.size});
    }
  }
  if (candidates.empty()) return;
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& left, const Candidate& right) {
              if (left.size != right.size) return left.size > right.size;
              return left.logical < right.logical;
            });
  candidates.erase(
      std::unique(candidates.begin(), candidates.end(),
                  [](const Candidate& left, const Candidate& right) {
                    return left.logical == right.logical;
                  }),
      candidates.end());

  // A title can ship many costume PSBs. Keep startup bounded while covering
  // the large character resources that dominate the iOS CreatePlayer cost.
  constexpr size_t kMaximumPrewarmedTemplates = 10u;
  const size_t limit = std::min(candidates.size(), kMaximumPrewarmedTemplates);
  for (size_t index = 0; index < limit; ++index) {
    const std::string key = EmoteTemplateKey(
        {candidates[index].logical}, width, height, automatic_progress);
    if (emote_player_templates_.find(key) != emote_player_templates_.end()) {
      continue;
    }
    std::vector<std::string> physical_files;
    std::string prewarm_error;
    if (!MaterializeEmoteFiles({candidates[index].logical}, &physical_files,
                                &prewarm_error)) {
      continue;
    }
    ArtemisEmoteCreateOptions options;
    options.files = std::move(physical_files);
    options.width = width;
    options.height = height;
    options.automatic_progress = automatic_progress;
    options.sdk_stage_camera = true;
    auto bridge = CreateArtemisEmotePlayerBridge(options, &prewarm_error);
    if (!bridge) continue;
    auto template_bridge = bridge->Clone(&prewarm_error);
    if (!template_bridge) continue;
    emote_player_templates_.insert_or_assign(key, std::move(template_bridge));
    emote_player_template_order_.erase(
        std::remove(emote_player_template_order_.begin(),
                    emote_player_template_order_.end(), key),
        emote_player_template_order_.end());
    emote_player_template_order_.push_back(key);
    constexpr size_t kMaximumCachedTemplates = 12u;
    while (emote_player_template_order_.size() > kMaximumCachedTemplates) {
      const std::string oldest = emote_player_template_order_.front();
      emote_player_template_order_.pop_front();
      emote_player_templates_.erase(oldest);
    }
  }
#endif
}

bool ArtemisRuntime::CollectLive2dAssets(
    const script::EmoteLayerOptions& options,
    std::vector<ArtemisLive2dAsset>* assets, std::string* error) {
  if (assets == nullptr) return false;
  assets->clear();
  if (options.live2d_file.empty()) {
    if (error != nullptr) *error = "createLive2dLayer requires a model file";
    return false;
  }

  auto normalize = [](std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    while (path.rfind("./", 0) == 0) path.erase(0, 2);
    return Lower(std::move(path));
  };
  const std::string model_path = normalize(options.live2d_file);
  const size_t model_slash = model_path.find_last_of('/');
  const std::string model_prefix =
      model_slash == std::string::npos
          ? std::string()
          : model_path.substr(0, model_slash + 1u);
  std::string resolved_model_path;
  if (!vfs_.ResolvePath(options.live2d_file, &resolved_model_path)) {
    if (error != nullptr) {
      *error = "unable to resolve Live2D model path: " +
               options.live2d_file;
    }
    return false;
  }
  resolved_model_path = normalize(std::move(resolved_model_path));
  const size_t resolved_slash = resolved_model_path.find_last_of('/');
  const std::string resolved_prefix =
      resolved_slash == std::string::npos
          ? std::string()
          : resolved_model_path.substr(0, resolved_slash + 1u);
  const auto is_live2d_asset = [](const std::string& path) {
    const auto has_suffix = [&path](const char* suffix) {
      const size_t length = std::strlen(suffix);
      return path.size() >= length &&
             path.compare(path.size() - length, length, suffix) == 0;
    };
    return has_suffix(".json") || has_suffix(".moc3") ||
           has_suffix(".png") || has_suffix(".ktx");
  };
  std::unordered_set<std::string> added;
  const auto add_asset = [&](const std::string& logical_path,
                             const std::vector<uint8_t>& bytes) {
    const std::string path = normalize(logical_path);
    if (path.empty() || bytes.empty() || !added.insert(path).second) return;
    assets->push_back(ArtemisLive2dAsset{path, bytes});
  };

  std::vector<uint8_t> model_bytes;
  storage::PfError storage_error;
  if (!vfs_.ReadAll(options.live2d_file, &model_bytes, &storage_error)) {
    if (error != nullptr) {
      *error = "unable to load Live2D model " + options.live2d_file + ": " +
               storage_error.message;
    }
    return false;
  }
  add_asset(model_path, model_bytes);

  // PFS archives already expose normalized relative paths. Restrict the scan
  // to the model's directory so a character does not materialize the whole
  // game archive (some Artemis titles contain tens of thousands of PNGs).
  // The script-facing model path may use a magic alias such as :fg/. Archive
  // entries contain the expanded path, so compare against that prefix and
  // map matching resources back into the model's logical namespace.
  for (const auto& archive : vfs_.archives()) {
    if (!archive) continue;
    for (const storage::PfEntry& entry : archive->entries()) {
      const std::string path = normalize(entry.path);
      if (path.rfind(resolved_prefix, 0) != 0 || !is_live2d_asset(path)) {
        continue;
      }
      std::vector<uint8_t> bytes;
      if (!vfs_.ReadAll(path, &bytes, nullptr)) continue;
      const std::string logical_path =
          model_prefix + path.substr(resolved_prefix.size());
      add_asset(logical_path, bytes);
    }
  }

  // Loose model folders are common on development builds and on iOS bundles;
  // include their sibling resources with the same relative-path contract.
  if (!vfs_.root().empty()) {
    std::error_code filesystem_error;
    const std::filesystem::path root = vfs_.root() /
        std::filesystem::u8path(resolved_prefix);
    if (!resolved_prefix.empty() &&
        std::filesystem::is_directory(root, filesystem_error)) {
      for (std::filesystem::recursive_directory_iterator iterator(
               root, std::filesystem::directory_options::skip_permission_denied,
               filesystem_error),
           end;
           !filesystem_error && iterator != end;
           iterator.increment(filesystem_error)) {
        if (!iterator->is_regular_file(filesystem_error)) continue;
        const auto relative = std::filesystem::relative(iterator->path(),
                                                        vfs_.root(),
                                                        filesystem_error);
        if (filesystem_error) continue;
        const std::string path = normalize(relative.generic_u8string());
        if (!is_live2d_asset(path)) continue;
        std::vector<uint8_t> bytes;
        if (!vfs_.ReadAll(path, &bytes, nullptr)) continue;
        const std::string logical_path =
            model_prefix + path.substr(resolved_prefix.size());
        add_asset(logical_path, bytes);
      }
    }
  }

  bool model_found = false;
  for (const ArtemisLive2dAsset& asset : *assets) {
    if (asset.path == model_path) {
      model_found = true;
      break;
    }
  }
  if (!model_found) {
    if (error != nullptr) *error = "Live2D model asset is empty: " + model_path;
    assets->clear();
    return false;
  }
  if (assets->size() == 1u) {
    if (error != nullptr) {
      *error = "Live2D model has no sibling resources: " + model_path;
    }
    assets->clear();
    return false;
  }
  return true;
}

bool ArtemisRuntime::BeginEmotePlayerRender(uint64_t handle,
                                            std::string* error) {
  const auto found = emote_players_.find(handle);
  if (found == emote_players_.end() || !found->second.bridge) {
    if (error != nullptr) *error = "invalid Artemis IEmotePlayer";
    return false;
  }
  EmotePlayerState& state = found->second;
  if (!state.attached || state.layer_id.empty()) return true;
  if (state.render_pending) {
    if (error != nullptr) *error = "Artemis E-mote render is already pending";
    return false;
  }
  const uint32_t frame_left =
      state.render_region_known ? state.render_left : 0u;
  const uint32_t frame_top =
      state.render_region_known ? state.render_top : 0u;
  const uint32_t frame_width =
      state.render_region_known ? state.render_width : state.width;
  const uint32_t frame_height =
      state.render_region_known ? state.render_height : state.height;
  // Shared-texture output renders in full-stage coordinates and normally does
  // not need the CPU alpha scan that establishes render_region_known. On iOS,
  // a newly loaded scene still receives one compatibility seed while the host
  // is inside a synchronous surface-load barrier. Once a character has
  // published a frame, later actors retain that scene frame and enter the
  // asynchronous zero-copy GPU path; seeding every actor makes multi-character
  // saves collapse to single-digit FPS.
  const bool cpu_seed_pending =
      RequiresArtemisCpuSeedFrame() && state.first_frame_pending &&
      state.cpu_seed_required;
  state.gpu_output_pending =
      !cpu_seed_pending && state.gpu_import_retry_ms == 0 &&
      SupportsArtemisGpuOutput(state.bridge.get()) &&
      renderer_.CanPresentGpuEmote(state.layer_id);
  state.bridge->SetGpuOutputEnabled(state.gpu_output_pending);
  uint32_t target_width = frame_width;
  uint32_t target_height = frame_height;
  if (state.gpu_output_pending) {
    if (state.gpu_target_width == 0 || state.gpu_target_height == 0) {
      renderer_.ComputeEmoteGpuTargetSize(
          state.layer_id, frame_width, frame_height,
          &state.gpu_target_width, &state.gpu_target_height);
    }
    target_width = state.gpu_target_width != 0
        ? state.gpu_target_width : frame_width;
    target_height = state.gpu_target_height != 0
        ? state.gpu_target_height : frame_height;
  }
  state.render_pending = state.bridge->BeginRender(
      state.width, state.height, frame_left, frame_top,
      frame_width, frame_height, target_width, target_height, error);
  if (!state.render_pending && state.gpu_output_pending) {
    // Capability discovery can succeed even if allocating/importing this
    // particular shared texture fails. Do not leave a newly created actor
    // invisible: discard the partial GPU target and retry the same frame via
    // the established CPU path. Successful shared-texture frames never enter
    // this branch and therefore never issue glReadPixels.
    const std::string gpu_error = error != nullptr ? *error : std::string();
    state.bridge->DiscardPendingFrames();
    state.gpu_output_pending = false;
    // Keep the working CPU target while an external image cannot be imported.
    // Recreating it every tick also throws away its measured alpha bounds.
    state.gpu_import_retry_ms = kEmoteGpuImportRetryMs;
    state.bridge->SetGpuOutputEnabled(false);
    if (error != nullptr) error->clear();
    state.render_pending = state.bridge->BeginRender(
        state.width, state.height, frame_left, frame_top,
        frame_width, frame_height, frame_width, frame_height, error);
    if (!state.render_pending && error != nullptr && !gpu_error.empty()) {
      if (!error->empty()) *error = gpu_error + "; CPU fallback: " + *error;
      else *error = gpu_error;
    }
  }
  if (state.render_pending) ++emote_render_submitted_count_;
  if (state.render_pending && !cpu_seed_pending) {
    state.last_render_used_gpu = state.gpu_output_pending;
  }
  return state.render_pending;
}

void ArtemisRuntime::DiscardPendingEmoteFrames(uint64_t handle) {
  const auto found = emote_players_.find(handle);
  if (found == emote_players_.end()) return;
  EmotePlayerState& state = found->second;
  if (state.bridge) state.bridge->DiscardPendingFrames();
  state.render_pending = false;
  state.readback_pending = false;
  state.gpu_output_pending = false;
}

void ArtemisRuntime::DetachEmotePlayer(uint64_t handle) {
  const auto found = emote_players_.find(handle);
  if (found == emote_players_.end()) return;
  DiscardPendingEmoteFrames(handle);
  EmotePlayerState& state = found->second;
  const auto layer = emote_layers_.find(state.layer_id);
  if (layer != emote_layers_.end() && layer->second == handle) {
    emote_layers_.erase(layer);
  }
  state.attached = false;
  state.layer_id.clear();

  // A stage delete can race the next emote.vsync callback while Lua still
  // holds the old proxy. Keep a bounded tombstone so that proxy can finish
  // its cleanup without turning an expected transition into a script error.
  if (retired_emote_handles_.insert(handle).second) {
    retired_emote_handle_order_.push_back(handle);
    while (retired_emote_handle_order_.size() > 64u) {
      retired_emote_handles_.erase(retired_emote_handle_order_.front());
      retired_emote_handle_order_.pop_front();
    }
  }

  // CEmoteSurface::~CEmoteSurface in the main and compatible-v2 runtimes
  // forwards one Release() to its IEmotePlayer. CEmotePlayerProxy itself is
  // weak: destroying the Lua proxy does not release the player. Mirror that
  // split ownership so a deleted/replaced surface frees its bridge, PSB tree,
  // and frame buffers unless Lua explicitly retained another reference.
  if (state.surface_reference_owned) {
    state.surface_reference_owned = false;
    if (state.reference_count != 0) --state.reference_count;
  }
  if (state.reference_count == 0) emote_players_.erase(found);
}

bool ArtemisRuntime::FlushPendingEmoteProgress(EmotePlayerState* state,
                                               std::string* error) {
  if (state == nullptr || !state->bridge) {
    if (error != nullptr) *error = "invalid Artemis IEmotePlayer";
    return false;
  }
  if (state->pending_progress_frames == 0.0) return true;
  const double frames = state->pending_progress_frames;
  state->pending_progress_frames = 0.0;
  std::vector<ArtemisEmoteValue> ignored;
  if (!state->bridge->Invoke(
          "progress", {ArtemisEmoteValue::Number(frames)},
          &ignored, error)) {
    state->pending_progress_frames = frames;
    return false;
  }
  return true;
}

bool ArtemisRuntime::RenderEmotePlayer(uint64_t handle, std::string* error,
                                       bool allow_async_gpu) {
  const auto found = emote_players_.find(handle);
  if (found != emote_players_.end() &&
      !FlushPendingEmoteProgress(&found->second, error)) {
    return false;
  }
  if (found != emote_players_.end() && found->second.render_requested) {
    std::vector<ArtemisEmoteValue> ignored;
    if (!found->second.bridge->Invoke("render", {}, &ignored, error)) {
      return false;
    }
    found->second.render_requested = false;
    found->second.pending_progress_modified = false;
  }
  if (found != emote_players_.end() &&
      (found->second.render_pending || found->second.readback_pending)) {
    if (!FinishEmotePlayerRender(handle, error)) return false;
    if (found->second.readback_pending) return true;
    // A host-created replacement has now published its first complete GPU
    // frame. Do not immediately submit a second synchronous render from the
    // same script boundary; UpdateEmotePlayers will resume normal cadence.
    if (allow_async_gpu && !found->second.first_frame_pending) return true;
  }
  if (!BeginEmotePlayerRender(handle, error)) return false;
  if (found != emote_players_.end() && found->second.gpu_output_pending &&
      !found->second.bridge->FinishGpuSubmissionBatch(error)) {
    return false;
  }
  if (allow_async_gpu && found != emote_players_.end() &&
      found->second.gpu_output_pending) {
    // Queue completion on the next runtime tick.  RequestEmotePlayerReadback
    // is also the GPU path's pending-fence handoff; it does not read pixels.
    // Keeping first_frame_pending set retains the prior layer while the new
    // player's shared texture is still being produced.
    if (!RequestEmotePlayerReadback(handle, error)) return false;
    return true;
  }
  return FinishEmotePlayerRender(handle, error);
}

bool ArtemisRuntime::RequestEmotePlayerReadback(uint64_t handle,
                                                std::string* error) {
  const auto found = emote_players_.find(handle);
  if (found == emote_players_.end() || !found->second.bridge) {
    if (error != nullptr) *error = "invalid Artemis IEmotePlayer";
    return false;
  }
  EmotePlayerState& state = found->second;
  if (!state.render_pending) {
    if (error != nullptr) *error = "Artemis E-mote render is not pending";
    return false;
  }
  if (!state.bridge->RequestReadback(error)) return false;
  state.render_pending = false;
  state.readback_pending = true;
  return true;
}

bool ArtemisRuntime::FinishEmotePlayerRender(uint64_t handle,
                                             std::string* error) {
  const auto found = emote_players_.find(handle);
  if (found == emote_players_.end() || !found->second.bridge) {
    if (error != nullptr) *error = "invalid Artemis IEmotePlayer";
    return false;
  }
  EmotePlayerState& state = found->second;
  if (!state.attached || state.layer_id.empty()) return true;
  if (!state.render_pending && !state.readback_pending) {
    if (error != nullptr) *error = "Artemis E-mote render is not pending";
    return false;
  }
  const uint32_t frame_left =
      state.render_region_known ? state.render_left : 0u;
  const uint32_t frame_top =
      state.render_region_known ? state.render_top : 0u;
  const uint32_t frame_width =
      state.render_region_known ? state.render_width : state.width;
  const uint32_t frame_height =
      state.render_region_known ? state.render_height : state.height;
  if (!state.frame || state.frame->width != frame_width ||
      state.frame->height != frame_height) {
    state.frame = std::make_shared<RgbaImage>();
    state.frame->width = frame_width;
    state.frame->height = frame_height;
  }
  ArtemisEmoteFrameMetadata metadata;
  if (state.gpu_output_pending) {
    ArtemisEmoteGpuFrame gpu_frame;
    bool ready = false;
    if (!state.bridge->FinishGpuRender(
            &gpu_frame, &ready, !state.readback_pending, error)) {
      state.render_pending = false;
      state.readback_pending = false;
      state.gpu_output_pending = false;
      return false;
    }
    if (!ready) return true;
    state.render_pending = false;
    state.readback_pending = false;
    state.gpu_output_pending = false;
    metadata = gpu_frame.metadata;
    renderer_.SetEmoteGpuFrame(state.layer_id, std::move(gpu_frame),
                               state.handle);
  } else {
  if (state.readback_pending) {
    bool ready = false;
    if (!state.bridge->PollReadback(
            &state.frame->pixels, &metadata, &ready, error)) {
      state.readback_pending = state.bridge->HasPendingReadback();
      return false;
    }
    if (!ready) return true;
    state.readback_pending = state.bridge->HasPendingReadback();
  } else {
    state.render_pending = false;
    if (!state.bridge->FinishRender(
            &state.frame->pixels, &metadata, error)) {
      return false;
    }
  }
  state.frame->canvas_width = state.width;
  state.frame->canvas_height = state.height;
  state.frame->width = metadata.frame_width != 0
                           ? metadata.frame_width
                           : frame_width;
  state.frame->height = metadata.frame_height != 0
                            ? metadata.frame_height
                            : frame_height;
  state.frame->origin_x = metadata.frame_left;
  state.frame->origin_y = metadata.frame_top;
  // E-mote textures use a stage-sized transparent canvas.  Native Artemis
  // composites that texture on the GPU; our software compositor must retain
  // its visible rectangle or it scans every transparent stage pixel again.
  state.frame->alpha_bounds_known = metadata.alpha_bounds_known;
  state.frame->alpha_opaque = metadata.alpha_opaque;
  state.frame->alpha_premultiplied = metadata.alpha_premultiplied;
  state.frame->alpha_left = metadata.alpha_left;
  state.frame->alpha_top = metadata.alpha_top;
  state.frame->alpha_right = metadata.alpha_right;
  state.frame->alpha_bottom = metadata.alpha_bottom;
  renderer_.SetEmoteFrame(state.layer_id, state.frame);
  }
  const ArtemisEmotePerformanceStats performance =
      state.bridge->PerformanceStats();
  UpdateCostAverage(performance.setup_ms, &emote_setup_cost_ms_);
  UpdateCostAverage(performance.sdk_draw_ms, &emote_sdk_draw_cost_ms_);
  UpdateCostAverage(performance.read_pixels_ms,
                    &emote_read_pixels_cost_ms_);
  UpdateCostAverage(performance.fence_ms, &emote_fence_cost_ms_);
  UpdateCostAverage(performance.flush_ms, &emote_flush_cost_ms_);
  UpdateCostAverage(performance.read_pixels_submit_ms,
                    &emote_read_submit_cost_ms_);
  UpdateCostAverage(performance.readback_wait_ms,
                    &emote_read_wait_cost_ms_);
  UpdateCostAverage(performance.readback_copy_ms,
                    &emote_read_copy_cost_ms_);
  emote_render_width_ = performance.render_width;
  emote_render_height_ = performance.render_height;
  ++emote_render_completed_count_;
  if (state.render_cost_started_us != 0u) {
    const double sample_ms = static_cast<double>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() -
        state.render_cost_started_us) / 1000.0;
    state.render_cost_started_us = 0;
    emote_render_cost_ms_ = emote_render_cost_ms_ == 0.0
        ? sample_ms
        : emote_render_cost_ms_ * 0.875 + sample_ms * 0.125;
  }

  // Native CEmoteSurface keeps E-mote pixels in a GPU surface. The portable
  // bridge must read those pixels back for the Artemis compositor, so retain
  // only the alpha-bearing portion after the first complete frame. A broad
  // guard band absorbs authored breathing, hair, hand, and pose movement;
  // nearing an interior edge expands the region but never shrinks it during
  // the player's lifetime, preventing crop oscillation and one-frame flashes.
  if (metadata.alpha_bounds_known &&
      metadata.alpha_right > metadata.alpha_left &&
      metadata.alpha_bottom > metadata.alpha_top) {
    constexpr uint32_t kEmoteRegionPadding = 192u;
    constexpr uint32_t kEmoteRegionExpandThreshold = 96u;
    const uint32_t alpha_left = metadata.frame_left + metadata.alpha_left;
    const uint32_t alpha_top = metadata.frame_top + metadata.alpha_top;
    const uint32_t alpha_right = metadata.frame_left + metadata.alpha_right;
    const uint32_t alpha_bottom = metadata.frame_top + metadata.alpha_bottom;
    uint32_t next_left = frame_left;
    uint32_t next_top = frame_top;
    uint32_t next_right = frame_left + frame_width;
    uint32_t next_bottom = frame_top + frame_height;
    if (!state.render_region_known) {
      next_left = alpha_left > kEmoteRegionPadding
                      ? alpha_left - kEmoteRegionPadding
                      : 0u;
      next_top = alpha_top > kEmoteRegionPadding
                     ? alpha_top - kEmoteRegionPadding
                     : 0u;
      next_right = std::min(state.width,
                            alpha_right + kEmoteRegionPadding);
      next_bottom = std::min(state.height,
                             alpha_bottom + kEmoteRegionPadding);
    } else {
      if (alpha_left < frame_left + kEmoteRegionExpandThreshold) {
        next_left = alpha_left > kEmoteRegionPadding
                        ? alpha_left - kEmoteRegionPadding
                        : 0u;
      }
      if (alpha_top < frame_top + kEmoteRegionExpandThreshold) {
        next_top = alpha_top > kEmoteRegionPadding
                       ? alpha_top - kEmoteRegionPadding
                       : 0u;
      }
      if (alpha_right + kEmoteRegionExpandThreshold >
          frame_left + frame_width) {
        next_right = std::min(state.width,
                              alpha_right + kEmoteRegionPadding);
      }
      if (alpha_bottom + kEmoteRegionExpandThreshold >
          frame_top + frame_height) {
        next_bottom = std::min(state.height,
                               alpha_bottom + kEmoteRegionPadding);
      }
    }
    if (next_right > next_left && next_bottom > next_top) {
      state.render_region_known = true;
      state.render_left = next_left;
      state.render_top = next_top;
      state.render_width = next_right - next_left;
      state.render_height = next_bottom - next_top;
    }
  }
  state.first_frame_pending = false;
  return true;
}

void ArtemisRuntime::PublishPendingEmotePlayers() {
  for (auto iterator = emote_players_.begin();
       iterator != emote_players_.end();) {
    const uint64_t handle = iterator->first;
    EmotePlayerState& state = iterator->second;
    ++iterator;
    if (!state.attached || !state.bridge || !state.first_frame_pending) {
      continue;
    }
    // A Lua batch may create a cache/probe surface and delete it again before
    // presentation. Native CStage never renders that detached surface.
    if (!renderer_.HasEmoteLayer(state.layer_id)) {
      DetachEmotePlayer(handle);
      continue;
    }
    std::string emote_error;
    // The official player defers zero-duration presentation setters until a
    // progression boundary. Commit setScale/setCoord before its first draw;
    // otherwise rapid dialogue replacement publishes the cloned player's
    // default 1.0-scale pose for the few host frames occupied by CPU readback.
    if (!state.bridge->Progress(0.0, &emote_error)) {
      Log(1, "emote", emote_error);
      continue;
    }
    if (!RenderEmotePlayer(handle, &emote_error, true)) {
      Log(1, "emote", emote_error);
    }
  }
}

void ArtemisRuntime::UpdateEmotePlayers(uint32_t delta_ms) {
  const bool profile_enabled = EmoteUpdateProfileEnabled();
  static uint64_t profile_sequence = 0;
  const uint64_t profile_frame = profile_enabled ? ++profile_sequence : 0;
  const auto profile_started = std::chrono::steady_clock::now();
  size_t attached_players = 0;
  size_t progressed_players = 0;
  size_t finished_readbacks = 0;
  double progress_loop_ms = 0.0;
  std::vector<uint64_t> render_candidates;
  double progress_cost_ms = 0.0;
  render_candidates.reserve(emote_players_.size());
  size_t attached_player_estimate = 0;
  size_t gpu_output_player_estimate = 0;
  for (auto& item : emote_players_) {
    EmotePlayerState& state = item.second;
    if (!state.attached || !state.bridge) continue;
    state.gpu_import_retry_ms -= std::min(state.gpu_import_retry_ms, delta_ms);
    ++attached_player_estimate;
    if (state.last_render_used_gpu &&
        SupportsArtemisGpuOutput(state.bridge.get())) {
      ++gpu_output_player_estimate;
    }
  }
  const double cpu_fallback_cost_threshold =
      emote_scene_render_interval_ms_ == kEmoteCpuFallbackRenderIntervalMs
          ? kEmoteCpuFallbackReleaseCostMs
          : kEmoteCpuFallbackThrottleCostMs;
  const bool throttle_cpu_fallback =
      attached_player_estimate != 0 &&
      gpu_output_player_estimate < attached_player_estimate &&
      emote_render_cost_ms_ >= cpu_fallback_cost_threshold;
  const uint32_t desired_render_interval = throttle_cpu_fallback
      ? kEmoteCpuFallbackRenderIntervalMs
      : kEmoteRenderIntervalMs;
  if (emote_scene_render_interval_ms_ != desired_render_interval) {
    emote_scene_render_interval_ms_ = desired_render_interval;
    emote_scene_render_accumulator_ms_ = std::min<uint32_t>(
        emote_scene_render_accumulator_ms_,
        emote_scene_render_interval_ms_ * 2u);
  }
  const uint32_t render_interval_ms = emote_scene_render_interval_ms_;
  const auto profile_log = [&](const char* exit_reason,
                               double render_phase_ms) {
    if (!profile_enabled) return;
    const double total_ms = EmoteUpdateProfileElapsedMs(profile_started);
    if (!EmoteUpdateProfileVerbose() &&
        total_ms < EmoteUpdateProfileSlowMs() &&
        (profile_frame % 60u) != 0u) {
      return;
    }
    if (const auto logger = spdlog::get("plugin")) {
      logger->info(
          "emote update profile: frame={} delta_ms={} players={} attached={} "
          "progressed={} finished_readbacks={} progress_cost_ms={:.3f} "
          "progress_loop_ms={:.3f} candidates={} render_phase_ms={:.3f} "
          "total_ms={:.3f} exit={}",
          profile_frame, delta_ms, emote_players_.size(), attached_players,
          progressed_players, finished_readbacks, progress_cost_ms,
          progress_loop_ms, render_candidates.size(), render_phase_ms, total_ms,
          exit_reason);
    }
  };
  // Progress every visible model independently and publish every model whose
  // current cadence has elapsed. The former scene-wide single-player slot
  // made face_talk monopolize three updates before one idle player was
  // considered; in a four-character scene that reduced breathing, blink, hair
  // and body motion on non-speaking actors to visibly uneven single-digit
  // frame rates. When CPU readback is the bottleneck, the current frame stays
  // visible for one extra host tick instead of forcing a partial or stale
  // presentation.
  emote_scene_render_accumulator_ms_ = std::min<uint32_t>(
      render_interval_ms * 2u,
      emote_scene_render_accumulator_ms_ + std::min(delta_ms, 100u));
  for (auto iterator = emote_players_.begin();
       iterator != emote_players_.end();) {
    const uint64_t handle = iterator->first;
    EmotePlayerState& state = iterator->second;
    ++iterator;
    if (!state.attached || !state.bridge) continue;
    ++attached_players;
    if (!renderer_.HasEmoteLayer(state.layer_id)) {
      DetachEmotePlayer(handle);
      continue;
    }
    std::string emote_error;
    // CEmoteSurface presents a persistent GPU surface. Queue the provider's
    // GPU readback and publish it on a later tick instead of synchronously
    // stalling Artemis after every player.
    const bool had_pending_readback = state.readback_pending;
    if (had_pending_readback &&
        !FinishEmotePlayerRender(state.handle, &emote_error)) {
      Log(1, "emote", emote_error);
      continue;
    }
    if (had_pending_readback) ++finished_readbacks;
    if (state.automatic_progress &&
        !state.bridge->Progress(delta_ms, &emote_error)) {
      Log(1, "emote", emote_error);
      continue;
    }
    if (state.automatic_progress) {
      ++progressed_players;
      progress_cost_ms += state.bridge->PerformanceStats().progress_ms;
    }
    state.render_accumulator_ms = std::min<uint32_t>(
        render_interval_ms * 2u,
        state.render_accumulator_ms + std::min(delta_ms, 100u));
    // Script-driven players set automatic_progress=false and advance through
    // explicit Lua calls, but their changed GPU surface still needs a regular
    // raster/readback just like automatically progressed players. Some
    // Artemis games intentionally omit an explicit render call here.
    if (!state.first_frame_pending && !state.render_pending &&
        !state.readback_pending &&
        (state.render_requested ||
         state.render_accumulator_ms >= render_interval_ms)) {
      render_candidates.push_back(handle);
    }
  }

  UpdateCostAverage(progress_cost_ms, &emote_progress_cost_ms_);
  progress_loop_ms = EmoteUpdateProfileElapsedMs(profile_started);

  if (render_candidates.empty()) {
    profile_log("no_candidates", 0.0);
    return;
  }
  if (emote_scene_render_accumulator_ms_ < render_interval_ms) {
    profile_log("scene_interval", 0.0);
    return;
  }
  std::sort(render_candidates.begin(), render_candidates.end());
  emote_scene_render_accumulator_ms_ -= render_interval_ms;

  // The SDK bridge owns one pending target per player, so submissions can be
  // pipelined as a scene batch and completed on the next host tick. This keeps
  // animation cadence uniform without serial CPU readback stalls.
  ArtemisEmotePlayerBridge* gpu_batch_bridge = nullptr;
  for (const uint64_t scheduled : render_candidates) {
    std::string emote_error;
    const auto scheduled_state = emote_players_.find(scheduled);
    if (scheduled_state == emote_players_.end() ||
        !FlushPendingEmoteProgress(&scheduled_state->second, &emote_error)) {
      Log(1, "emote", emote_error);
      continue;
    }
    EmotePlayerState& state = scheduled_state->second;
    if (state.render_requested) {
      std::vector<ArtemisEmoteValue> ignored;
      if (!state.bridge->Invoke("render", {}, &ignored, &emote_error)) {
        Log(1, "emote", emote_error);
        continue;
      }
      state.render_requested = false;
      state.pending_progress_modified = false;
    }
    if (!BeginEmotePlayerRender(scheduled, &emote_error)) {
      Log(1, "emote", emote_error);
      continue;
    }
    state.render_cost_started_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    if (!RequestEmotePlayerReadback(scheduled, &emote_error)) {
      // Non-Godot hosts do not expose asynchronous texture reads. Preserve
      // the portable synchronous fallback for those backends.
      if (!FinishEmotePlayerRender(scheduled, &emote_error)) {
        Log(1, "emote", emote_error);
        continue;
      }
    }
    if (state.gpu_output_pending && gpu_batch_bridge == nullptr) {
      gpu_batch_bridge = state.bridge.get();
    }
    state.render_accumulator_ms =
        state.render_accumulator_ms >= render_interval_ms
            ? state.render_accumulator_ms - render_interval_ms
            : 0u;
  }
  if (gpu_batch_bridge != nullptr) {
    std::string emote_error;
    const auto batch_started = std::chrono::steady_clock::now();
    const bool finished =
        gpu_batch_bridge->FinishGpuSubmissionBatch(&emote_error);
    UpdateCostAverage(
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - batch_started).count(),
        &emote_gpu_batch_cost_ms_);
    if (!finished) Log(1, "emote", emote_error);
  }
  profile_log("complete", EmoteUpdateProfileElapsedMs(profile_started) -
                               progress_loop_ms);
}

std::optional<uint64_t> ArtemisRuntime::CreateEmoteLayer(
    const script::EmoteLayerOptions& options, std::string* error) {
  if (error != nullptr) error->clear();
#if !defined(AETHERARTEMIS_EMOTE_BRIDGE) && \
    !defined(AETHERARTEMIS_LIVE2D)
  if (error != nullptr) {
    *error = "Artemis E-mote support was not linked into this runtime";
  }
  return std::nullopt;
#else
  const bool live2d = options.live2d;
  if ((!live2d && options.files.empty()) ||
      (live2d && options.live2d_file.empty())) {
    if (error != nullptr) {
      *error = live2d ? "createLive2dLayer requires a model file"
                      : "createEmoteLayer requires at least one resource";
    }
    return std::nullopt;
  }
  const uint32_t width = options.width != 0 ? options.width : renderer_.width();
  const uint32_t height =
      options.height != 0 ? options.height : renderer_.height();
  const auto create_started = std::chrono::steady_clock::now();
  const bool create_profile_enabled = EmoteUpdateProfileEnabled();
  const auto log_create_profile = [&](const char* phase) {
    if (!create_profile_enabled) return;
    if (const auto logger = spdlog::get("plugin")) {
      logger->info(
          "emote create profile: layer={} phase={} elapsed_ms={:.3f}",
          options.id, phase,
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - create_started)
              .count());
    }
  };
  log_create_profile("begin");
  std::vector<std::string> template_files = options.files;
  if (live2d) {
    template_files.clear();
    template_files.push_back("live2d:" + options.live2d_file + ":" +
                             options.live2d_texture_suffix);
  }
  if (create_profile_enabled) {
    if (const auto logger = spdlog::get("plugin")) {
      for (const std::string& file : template_files) {
        logger->info("emote create input: layer={} file={}", options.id,
                     file);
      }
    }
  }
  const std::string template_key = EmoteTemplateKey(
      template_files, width, height, options.automatic_progress);
  std::unique_ptr<ArtemisEmotePlayerBridge> bridge;
  std::string resolved_template_key = template_key;
  auto cached = emote_player_templates_.find(template_key);
  if (cached == emote_player_templates_.end() && !live2d) {
    // automatic_progress controls who advances a player; it does not change
    // the SDK resource tree. Reuse a template built for the other mode so a
    // script flag cannot turn a prepared character back into a 45 ms parse.
    resolved_template_key = EmoteTemplateKey(
        template_files, width, height, !options.automatic_progress);
    cached = emote_player_templates_.find(resolved_template_key);
  }
  if (cached != emote_player_templates_.end() && cached->second) {
    const auto clone_started = std::chrono::steady_clock::now();
    bridge = cached->second->Clone(error);
    UpdateCostAverage(
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - clone_started).count(),
        &emote_cache_clone_cost_ms_);
    if (bridge) {
      ++emote_template_hit_count_;
      log_create_profile("template-clone");
      emote_player_template_order_.erase(
          std::remove(emote_player_template_order_.begin(),
                      emote_player_template_order_.end(),
                      resolved_template_key),
          emote_player_template_order_.end());
      emote_player_template_order_.push_back(resolved_template_key);
    } else {
      // A failed SDK clone must not poison later scene transitions. Rebuild
      // the immutable template from the source PSBs below.
      emote_player_templates_.erase(cached);
      emote_player_template_order_.erase(
          std::remove(emote_player_template_order_.begin(),
                      emote_player_template_order_.end(),
                      resolved_template_key),
          emote_player_template_order_.end());
    }
  }
  if (!bridge) {
    ++emote_template_miss_count_;
    log_create_profile("template-miss");
    if (live2d) {
#if defined(AETHERARTEMIS_LIVE2D)
      ArtemisLive2dCreateOptions live2d_options;
      live2d_options.model_file = options.live2d_file;
      live2d_options.texture_suffix = options.live2d_texture_suffix;
      live2d_options.width = width;
      live2d_options.height = height;
      live2d_options.automatic_progress = options.automatic_progress;
      const auto live2d_assets_started = std::chrono::steady_clock::now();
      if (!CollectLive2dAssets(options, &live2d_options.assets, error)) {
        const double create_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - create_started).count();
        UpdateCostAverage(create_ms, &emote_create_cost_ms_);
        emote_create_max_cost_ms_ =
            std::max(emote_create_max_cost_ms_, create_ms);
        return std::nullopt;
      }
      UpdateCostAverage(
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - live2d_assets_started)
              .count(),
          &emote_materialize_cost_ms_);
      const auto sdk_create_started = std::chrono::steady_clock::now();
      bridge = CreateArtemisLive2dPlayerBridge(live2d_options, error);
      UpdateCostAverage(
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - sdk_create_started).count(),
          &emote_sdk_create_cost_ms_);
#else
      if (error != nullptr) {
        *error = "Artemis Live2D support was not linked into this runtime";
      }
      return std::nullopt;
#endif
    } else {
#if defined(AETHERARTEMIS_EMOTE_BRIDGE)
    std::vector<std::string> physical_files;
    const auto materialize_started = std::chrono::steady_clock::now();
    if (!MaterializeEmoteFiles(options.files, &physical_files, error)) {
      const double create_ms = std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - create_started).count();
      UpdateCostAverage(create_ms, &emote_create_cost_ms_);
      emote_create_max_cost_ms_ =
          std::max(emote_create_max_cost_ms_, create_ms);
      return std::nullopt;
    }
    UpdateCostAverage(
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - materialize_started).count(),
        &emote_materialize_cost_ms_);
    log_create_profile("materialize");
    ArtemisEmoteCreateOptions bridge_options;
    bridge_options.files = std::move(physical_files);
    bridge_options.width = width;
    bridge_options.height = height;
    bridge_options.automatic_progress = options.automatic_progress;
    // Artemis' native engine renders E-mote surfaces with the official SDK
    // stage camera. The MotionPlayer pixel camera inherited from the Kiri
    // adapters shifts these authored canvases by half their size.
    bridge_options.sdk_stage_camera = true;
    const auto sdk_create_started = std::chrono::steady_clock::now();
    bridge = CreateArtemisEmotePlayerBridge(bridge_options, error);
    UpdateCostAverage(
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - sdk_create_started).count(),
        &emote_sdk_create_cost_ms_);
    log_create_profile("sdk-create");
    if (bridge) {
      std::string clone_error;
      const auto seed_started = std::chrono::steady_clock::now();
      auto template_bridge = bridge->Clone(&clone_error);
      UpdateCostAverage(
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - seed_started).count(),
          &emote_template_seed_cost_ms_);
      if (template_bridge) {
        emote_player_templates_.insert_or_assign(
            template_key, std::move(template_bridge));
        log_create_profile("template-seed");
        emote_player_template_order_.erase(
            std::remove(emote_player_template_order_.begin(),
                        emote_player_template_order_.end(), template_key),
            emote_player_template_order_.end());
        emote_player_template_order_.push_back(template_key);
        // A native CEmoteSurface owns only the cloned player attached to its
        // layer; it has no process-wide, unbounded archive of every PSB ever
        // visited. Retain a small hot set for dialogue churn without letting
        // Skip across many costumes/routes permanently pin cloned SDK trees.
        constexpr size_t kMaximumEmotePlayerTemplates = 12u;
        while (emote_player_template_order_.size() >
               kMaximumEmotePlayerTemplates) {
          const std::string oldest = emote_player_template_order_.front();
          emote_player_template_order_.pop_front();
          emote_player_templates_.erase(oldest);
        }
      } else {
        Log(2, "emote", "could not cache SDK player template: " +
                            clone_error);
      }
    }
#else
    if (error != nullptr) {
      *error = "Artemis E-mote support was not linked into this runtime";
    }
    return std::nullopt;
#endif
    }
    if (live2d && bridge) {
      std::string clone_error;
      const auto seed_started = std::chrono::steady_clock::now();
      auto template_bridge = bridge->Clone(&clone_error);
      UpdateCostAverage(
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - seed_started).count(),
          &emote_template_seed_cost_ms_);
      if (template_bridge) {
        emote_player_templates_.insert_or_assign(
            template_key, std::move(template_bridge));
        emote_player_template_order_.erase(
            std::remove(emote_player_template_order_.begin(),
                        emote_player_template_order_.end(), template_key),
            emote_player_template_order_.end());
        emote_player_template_order_.push_back(template_key);
        constexpr size_t kMaximumEmotePlayerTemplates = 12u;
        while (emote_player_template_order_.size() >
               kMaximumEmotePlayerTemplates) {
          const std::string oldest = emote_player_template_order_.front();
          emote_player_template_order_.pop_front();
          emote_player_templates_.erase(oldest);
        }
      } else {
        Log(2, "live2d", "could not cache Live2D model template: " +
                            clone_error);
      }
    }
  }
  const double create_ms = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - create_started).count();
  UpdateCostAverage(create_ms, &emote_create_cost_ms_);
  emote_create_max_cost_ms_ = std::max(emote_create_max_cost_ms_, create_ms);
  if (!bridge) return std::nullopt;

  const auto existing = emote_layers_.find(options.id);
  if (existing != emote_layers_.end()) {
    const uint64_t old_handle = existing->second;
    DetachEmotePlayer(old_handle);
    // Keep the old surface visible until the replacement player has accepted
    // all of the Lua-side scale/coord setters and publishes its first frame.
    // Removing it here exposes the background for one engine frame, while
    // rendering the new player here exposes its unconfigured 1.0-scale frame.
  }
  uint64_t handle = next_emote_handle_++;
  if (handle == 0) handle = next_emote_handle_++;
  EmotePlayerState state;
  state.handle = handle;
  state.layer_id = options.id;
  state.width = width;
  state.height = height;
  state.automatic_progress = options.automatic_progress;
  state.attached = true;
  state.surface_reference_owned = true;
  state.first_frame_pending = true;
  state.cpu_seed_required = std::none_of(
      emote_players_.begin(), emote_players_.end(),
      [](const auto& item) { return item.second.attached; });
  state.bridge = std::move(bridge);
  emote_players_.emplace(handle, std::move(state));
  emote_layers_[options.id] = handle;
  // CArtemisLayer owns the new CEmoteSurface immediately, but its texture is
  // not published until the frame update after the Lua constructor returns.
  // Games intentionally call setScale/setCoord on that returned proxy before
  // the first frame. Rendering synchronously here exposed the model's default
  // 1.0 transform for one frame before those setters took effect. Install
  // only the surface identity now (or retain the prior frame when replacing
  // the same id); UpdateEmotePlayers atomically publishes the first fully
  // configured replacement frame later in this runtime tick.
  renderer_.EnsureEmoteLayer(options.id);
  PrewarmEmoteTemplates();
  log_create_profile("complete");
  return handle;
#endif
}

std::optional<uint64_t> ArtemisRuntime::GetEmoteLayer(
    const std::string& id, bool next, std::string* error) {
  if (error != nullptr) error->clear();
  const auto found = emote_layers_.find(id);
  if (found == emote_layers_.end()) {
    if (error != nullptr) {
      *error = (next ? "next E-mote layer was not found: "
                     : "E-mote layer was not found: ") + id;
    }
    return std::nullopt;
  }
  // Renderer stage deletion can precede the Lua lifecycle callback. Do not
  // return a handle whose surface is already gone; the caller will clear its
  // stale Lua-side entry and continue with the successor stage.
  const auto player = emote_players_.find(found->second);
  if (player != emote_players_.end() && player->second.attached &&
      player->second.layer_id == id && !renderer_.HasEmoteLayer(id)) {
    if (retired_emote_handles_.insert(found->second).second) {
      retired_emote_handle_order_.push_back(found->second);
      while (retired_emote_handle_order_.size() > 64u) {
        retired_emote_handles_.erase(retired_emote_handle_order_.front());
        retired_emote_handle_order_.pop_front();
      }
    }
    emote_layers_.erase(found);
    return std::nullopt;
  }
  // Native CArtemisLayer::GetNext addresses the E-mote surface installed in
  // the successor stage before Evolution promotes it. The portable renderer
  // promotes that stage immediately, and emote_layers_ already tracks the
  // promoted successor player. Return that handle for a next-stage lookup so
  // post-transition Lua code can retain its live proxy and continue calling
  // progress/render on every frame.
  return found->second;
}

std::optional<uint64_t> ArtemisRuntime::CloneEmotePlayer(
    uint64_t handle, std::string* error) {
  if (error != nullptr) error->clear();
  const auto found = emote_players_.find(handle);
  if (found == emote_players_.end() || !found->second.bridge) {
    if (error != nullptr) *error = "invalid Artemis IEmotePlayer";
    return std::nullopt;
  }
  if (!FlushPendingEmoteProgress(&found->second, error)) {
    return std::nullopt;
  }
  auto clone = found->second.bridge->Clone(error);
  if (!clone) return std::nullopt;
  uint64_t clone_handle = next_emote_handle_++;
  if (clone_handle == 0) clone_handle = next_emote_handle_++;
  EmotePlayerState state;
  state.handle = clone_handle;
  state.width = found->second.width;
  state.height = found->second.height;
  state.automatic_progress = false;
  state.bridge = std::move(clone);
  emote_players_.emplace(clone_handle, std::move(state));
  return clone_handle;
}

bool ArtemisRuntime::AssignEmoteState(uint64_t destination, uint64_t source,
                                      std::string* error) {
  if (error != nullptr) error->clear();
  const auto target = emote_players_.find(destination);
  const auto other = emote_players_.find(source);
  if (target == emote_players_.end() || other == emote_players_.end() ||
      !target->second.bridge || !other->second.bridge) {
    if (error != nullptr) *error = "invalid Artemis IEmotePlayer";
    return false;
  }
  if (!FlushPendingEmoteProgress(&target->second, error) ||
      !FlushPendingEmoteProgress(&other->second, error)) {
    return false;
  }
  if (!target->second.bridge->AssignState(*other->second.bridge, error)) {
    return false;
  }
  return RenderEmotePlayer(destination, error);
}

bool ArtemisRuntime::InvokeEmotePlayer(
    const std::string& method, uint64_t handle,
    const std::vector<Value>& arguments, std::vector<Value>* results,
    std::string* error) {
  if (error != nullptr) error->clear();
  if (results != nullptr) results->clear();
  const std::string normalized = Lower(method);
  const auto found = emote_players_.find(handle);
  if (found == emote_players_.end() || !found->second.bridge) {
    if (retired_emote_handles_.find(handle) != retired_emote_handles_.end()) {
      // Detached Lua proxies are expected during stage transitions. Mutators
      // are no-ops; scalar reads return a neutral value instead of nil.
      if (results != nullptr &&
          (normalized == "refcount" || normalized.rfind("get", 0) == 0 ||
           normalized.rfind("is", 0) == 0 ||
           normalized.rfind("count", 0) == 0)) {
        results->push_back(Value(int64_t{0}));
      }
      return true;
    }
    if (error != nullptr) *error = "invalid Artemis IEmotePlayer";
    return false;
  }
  EmotePlayerState& state = found->second;
  if (normalized == "progress") {
    // Coalesce progression into the pending render. A render request records
    // intent rather than a snapshot, so it must survive later progress calls;
    // clearing it here freezes script-driven lip sync when the game advances
    // the mouth after requesting the next E-mote surface update.
    state.pending_progress_frames +=
        arguments.empty() ? 0.0 : arguments.front().ToNumber();
    state.pending_progress_modified = true;
    return true;
  }
  if (normalized == "ismodified" && state.pending_progress_modified) {
    if (results != nullptr) results->push_back(Value(true));
    return true;
  }
  if (normalized == "render") {
    state.render_requested = true;
    state.pending_progress_modified = false;
    return true;
  }
  if (!FlushPendingEmoteProgress(&state, error)) return false;
  if (normalized == "addref" || normalized == "release" ||
      normalized == "refcount") {
    if (normalized == "addref" &&
        state.reference_count != std::numeric_limits<uint32_t>::max()) {
      ++state.reference_count;
    } else if (normalized == "release" && state.reference_count != 0) {
      --state.reference_count;
    }
    const uint32_t reference_count = state.reference_count;
    if (results != nullptr) {
      results->push_back(Value(static_cast<int64_t>(reference_count)));
    }
    if (normalized == "release" && reference_count == 0) {
      const std::string layer_id = state.layer_id;
      DiscardPendingEmoteFrames(handle);
      const auto layer = emote_layers_.find(layer_id);
      if (layer != emote_layers_.end() && layer->second == handle) {
        emote_layers_.erase(layer);
      }
      emote_players_.erase(found);
    }
    return true;
  }

  if (!IsReadOnlyEmoteMethod(normalized)) {
    // Discrete pose/timeline changes supersede an in-flight frame completely;
    // publishing that frame later exposes an expression from the preceding
    // scenario state. Continuous controls such as face_talk, variable diffs,
    // transforms and outer forces must keep their readback alive: games drive
    // them every host frame, so cancelling here would permanently starve lip
    // sync and physics animation.
    if (InvalidatesPendingEmoteFrame(normalized)) {
      DiscardPendingEmoteFrames(handle);
      state.render_accumulator_ms = emote_scene_render_interval_ms_;
      // A discrete pose change should be visible on the next host tick even
      // while the CPU fallback is in its 30 FPS cadence. Keep the last
      // completed frame until that replacement is ready; never publish the
      // provider's initial pose as an intermediate flash.
      emote_scene_render_accumulator_ms_ = emote_scene_render_interval_ms_;
    }
    // Every appearance mutation describes a newer surface state. Keep an
    // earlier authored request and cover games that omit an explicit render
    // after driving a continuous variable.
    state.render_requested = true;
  }

  std::vector<ArtemisEmoteValue> bridge_arguments;
  bridge_arguments.reserve(arguments.size());
  for (const Value& argument : arguments) {
    if (argument.is_number()) {
      bridge_arguments.push_back(
          ArtemisEmoteValue::Number(argument.ToNumber()));
    } else if (argument.is_bool()) {
      bridge_arguments.push_back(
          ArtemisEmoteValue::Boolean(argument.ToBoolean()));
    } else if (argument.is_string()) {
      bridge_arguments.push_back(
          ArtemisEmoteValue::String(argument.ToString()));
    } else {
      bridge_arguments.emplace_back();
    }
  }
  std::vector<ArtemisEmoteValue> bridge_results;
  if (!state.bridge->Invoke(method, bridge_arguments, &bridge_results, error)) {
    return false;
  }
  if (results != nullptr) {
    for (const ArtemisEmoteValue& value : bridge_results) {
      switch (value.type) {
        case ArtemisEmoteValue::Type::kNumber:
          results->push_back(Value(value.number));
          break;
        case ArtemisEmoteValue::Type::kBoolean:
          results->push_back(Value(value.boolean));
          break;
        case ArtemisEmoteValue::Type::kString:
          results->push_back(Value(value.string));
          break;
        case ArtemisEmoteValue::Type::kNull:
          results->emplace_back();
          break;
      }
    }
  }
  if (normalized == "render") return RenderEmotePlayer(handle, error);
  return true;
}

std::string ArtemisRuntime::GetEmoteVersion() const {
  if (native_variant_ == script::ArtemisNativeVariant::kMain) {
    return "3.9.8\n2021/05/06-16:10:31";
  }
  if (native_variant_ == script::ArtemisNativeVariant::kCompatibleV2) {
    return "3.9.8\n2022/12/28-13:02:35";
  }
  return {};
}

bool ArtemisRuntime::EngineOperation(
    const std::string& operation, const std::vector<Value>& arguments,
    Value* result, std::string* error) {
  if (error != nullptr) error->clear();
  if (result != nullptr) *result = Value();
  const std::string normalized = Lower(operation);
  if (normalized == "bindsurface" || normalized == "bindsurfaceasync") {
    const std::string file =
        !arguments.empty() && arguments.front().is_string()
            ? arguments.front().ToString()
            : std::string();
    // All three CLua implementations discard the surface manager's result and
    // have no error/log branch here.  Cache scripts intentionally probe many
    // optional image names, so a miss must remain silent at this boundary.
    renderer_.BindSurface(file, normalized == "bindsurfaceasync", nullptr);
    return true;
  }
  if (normalized == "unbindsurface") {
    if (!arguments.empty() && arguments.front().is_string()) {
      renderer_.UnbindSurface(arguments.front().ToString());
    }
    return true;
  }
  if (normalized == "clearsurfaceloadqueue") {
    renderer_.ClearSurfaceLoadQueue();
    return true;
  }
  if (normalized == "isloadingsurface") {
    std::optional<std::string> file;
    if (!arguments.empty() && arguments.front().is_string()) {
      file = arguments.front().ToString();
    }
    if (result != nullptr) *result = Value(renderer_.IsLoadingSurface(file));
    return true;
  }
  if (normalized == "savetomemory") {
    ArtemisStateSnapshot snapshot;
    if (!script_.CaptureState(&snapshot, error)) return false;
    snapshot.runtime_journal = runtime_journal_;
    snapshot.runtime_journal.push_back(CaptureRuntimeStateTag());
    renderer_.CaptureNativeBacklog(&snapshot);
    std::vector<uint8_t> bytes;
    if (!ArtemisStateCodec::Encode(snapshot, &bytes, error)) return false;
    if (result != nullptr) {
      *result = Value(std::string(
          reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    }
    return true;
  }
  if (normalized == "loadfrommemory") {
    if (arguments.empty() || !arguments.front().is_string()) {
      if (error != nullptr) *error = "loadFromMemory requires save bytes";
      return false;
    }
    const std::string bytes = arguments.front().ToString();
    ArtemisStateSnapshot snapshot;
    if (!ArtemisStateCodec::Decode(
            reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
            &snapshot, error)) {
      return false;
    }
    if (!script_.RestoreState(snapshot, error)) return false;
    return RestoreRuntimeJournal(snapshot, error);
  }
  if (normalized == "restorefontcache") {
    if (arguments.empty() || !arguments.front().is_string()) return false;
    return renderer_.RestoreFontCache(arguments.front().ToString(), error);
  }
  if (normalized == "setusemultitouch") {
    use_multi_touch_ =
        !arguments.empty() ? static_cast<int>(arguments.front().ToNumber()) : 0;
    return true;
  }
  if (normalized == "setusetouchhold") {
    use_touch_hold_ =
        !arguments.empty() && arguments.front().ToBoolean();
    return true;
  }
  if (normalized == "setflicksensitivity") {
    flick_sensitivity_ =
        !arguments.empty() ? arguments.front().ToNumber() : 0;
    return true;
  }
  return false;
}

}  // namespace aetherinternal::artemis::runtime
