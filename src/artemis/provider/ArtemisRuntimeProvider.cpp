#include "engine_runtime_provider.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(__ANDROID__)
#include <android/log.h>
#define AETHER_PROVIDER_DIAG_LOG(message) \
  __android_log_print(ANDROID_LOG_INFO, "AetherArtemisDiag", "%s", message)
#else
#define AETHER_PROVIDER_DIAG_LOG(message) ((void)0)
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach/mach.h>
#include <mach/task_info.h>
#endif

#include "ArtemisPresentation.h"
#include "ArtemisFrameOutput.h"
#include "ArtemisConfig.h"
#include "ArtemisRuntime.h"
#include "ArtemisVfs.h"
#include "engine_options.h"

#if __has_include("GodotGpuBridge.h") && __has_include("ComplexRect.h")
#include "ComplexRect.h"
#include "GodotGpuBridge.h"
#define AETHERARTEMIS_GODOT_PRESENTATION 1
#else
#define AETHERARTEMIS_GODOT_PRESENTATION 0
#endif

namespace {

using aetherinternal::artemis::runtime::ArtemisRuntime;
using aetherinternal::artemis::runtime::ArtemisConfig;
using aetherinternal::artemis::runtime::ArtemisGpuCompositionPlan;
using aetherinternal::artemis::runtime::ArtemisGpuPresentationAlphaMode;
using aetherinternal::artemis::runtime::ArtemisFragmentShaderExecutor;
using aetherinternal::artemis::runtime::ArtemisFragmentShaderRequest;
using aetherinternal::artemis::runtime::ArtemisPresentationViewport;
using aetherinternal::artemis::runtime::RgbaImage;
using aetherinternal::artemis::runtime::RuntimeInput;
using aetherinternal::artemis::runtime::RuntimeInputType;
using aetherinternal::artemis::runtime::RuntimeLogger;
using aetherinternal::artemis::runtime::ScriptRunState;
using aetherinternal::artemis::runtime::SelectArtemisGpuPresentationAlphaMode;
using aetherinternal::artemis::script::ArtemisNativeVariant;
using aetherinternal::artemis::storage::ArtemisVfs;
using aetherinternal::artemis::provider::ArtemisFrameOutputMode;
using aetherinternal::artemis::provider::ArtemisFrameOutputModeName;
using aetherinternal::artemis::provider::ParseArtemisFrameOutputMode;
using aetherinternal::artemis::provider::SelectArtemisFrameOutputGeometry;

class HostFragmentShaderExecutor final : public ArtemisFragmentShaderExecutor {
 public:
  explicit HostFragmentShaderExecutor(engine_runtime_host_v1_t* host)
      : host_(host) {}

  bool Execute(const ArtemisFragmentShaderRequest& request,
               RgbaImage* output, std::string* error) override {
    if (output == nullptr || request.foreground == nullptr ||
        !request.foreground->valid() || host_ == nullptr ||
        host_->reserved_ptr[0] == nullptr) {
      if (error != nullptr) *error = "Artemis fragment shader host is unavailable";
      return false;
    }
    const auto* shader_host =
        static_cast<const engine_runtime_fragment_shader_host_v1_t*>(
            host_->reserved_ptr[0]);
    if (shader_host->struct_size <
            sizeof(engine_runtime_fragment_shader_host_v1_t) ||
        shader_host->api_version !=
            ENGINE_RUNTIME_FRAGMENT_SHADER_API_VERSION ||
        shader_host->execute == nullptr) {
      if (error != nullptr) *error = "Artemis fragment shader host ABI mismatch";
      return false;
    }
    const auto image = [](const RgbaImage* source) {
      engine_runtime_shader_image_v1_t result{};
      if (source == nullptr || !source->valid()) return result;
      result.width = source->width;
      result.height = source->height;
      result.stride_bytes = source->width * 4u;
      result.pixels_rgba = source->pixels.data();
      result.pixels_size = source->pixels.size();
      return result;
    };

    std::vector<engine_runtime_shader_texture_v1_t> textures;
    if (request.textures != nullptr) {
      textures.reserve(request.textures->size());
      for (const auto& item : *request.textures) {
        engine_runtime_shader_texture_v1_t texture{};
        texture.name_utf8 = item.first.c_str();
        texture.image = image(item.second.get());
        textures.push_back(texture);
      }
    }
    std::vector<engine_runtime_shader_constant_v1_t> constants;
    if (request.constants != nullptr) {
      constants.reserve(request.constants->size());
      for (const auto& item : *request.constants) {
        engine_runtime_shader_constant_v1_t constant{};
        constant.name_utf8 = item.first.c_str();
        constant.values = item.second.data();
        constant.value_count = static_cast<uint32_t>(item.second.size());
        constants.push_back(constant);
      }
    }

    output->width = request.foreground->width;
    output->height = request.foreground->height;
    output->pixels.assign(request.foreground->pixels.size(), 0u);
    engine_runtime_fragment_shader_request_v1_t native{};
    native.struct_size = sizeof(native);
    native.api_version = ENGINE_RUNTIME_FRAGMENT_SHADER_API_VERSION;
    native.shader_id_utf8 = request.id.c_str();
    native.fragment_source_utf8 = request.source.c_str();
    native.foreground = image(request.foreground);
    native.mask = image(request.mask);
    native.mask_uses_alpha = request.mask_uses_alpha ? 1u : 0u;
    native.alpha = static_cast<float>(request.alpha);
    native.color_multiply = request.color_multiply;
    native.textures = textures.data();
    native.texture_count = static_cast<uint32_t>(textures.size());
    native.constants = constants.data();
    native.constant_count = static_cast<uint32_t>(constants.size());
    native.output_pixels_rgba = output->pixels.data();
    native.output_pixels_size = output->pixels.size();
    std::array<char, 1024> callback_error{};
    const engine_result_t result = shader_host->execute(
        shader_host->user_data, &native, callback_error.data(),
        static_cast<uint32_t>(callback_error.size()));
    if (result != ENGINE_RESULT_OK) {
      if (error != nullptr) {
        *error = callback_error[0] != '\0'
                     ? callback_error.data()
                     : "Artemis fragment shader execution failed";
      }
      *output = {};
      return false;
    }
    return true;
  }

 private:
  engine_runtime_host_v1_t* host_ = nullptr;
};

struct ProviderRuntime final : RuntimeLogger {
  explicit ProviderRuntime(const engine_runtime_host_v1_t* host_value,
                           const engine_create_desc_t* desc)
      : host(host_value != nullptr ? *host_value : engine_runtime_host_v1_t{}),
        writable_path(desc != nullptr && desc->writable_path_utf8 != nullptr
                          ? desc->writable_path_utf8
                          : ""),
        cache_path(desc != nullptr && desc->cache_path_utf8 != nullptr
                       ? desc->cache_path_utf8
                       : ""),
        fragment_shader(&host),
        runtime(this) {
    runtime.SetWritablePath(std::filesystem::u8path(writable_path));
    runtime.SetCachePath(std::filesystem::u8path(cache_path));
    runtime.SetSaveInGameDirectory(true);
    runtime.SetFragmentShaderExecutor(&fragment_shader);
  }

  void Log(int level, const std::string& subsystem,
           const std::string& message) override {
    if (host.log != nullptr) {
      host.log(host.user_data, static_cast<uint32_t>(std::clamp(level, 0, 4)),
               subsystem.c_str(), message.c_str());
    }
  }

  bool PlatformRequest(const std::string& operation,
                       const std::string& argument) override {
    if (host.platform_request == nullptr) return false;
    host.platform_request(host.user_data, operation.c_str(), argument.c_str());
    return true;
  }

  engine_runtime_host_v1_t host{};
  std::string writable_path;
  std::string cache_path;
  std::string platform = "WINDOWS";
  ArtemisNativeVariant native_variant = ArtemisNativeVariant::kCompatibleV2;
  std::string error;
  HostFragmentShaderExecutor fragment_shader;
  ArtemisRuntime runtime;
  bool opened = false;
  bool paused = false;
  ArtemisFrameOutputMode frame_output_mode =
      ArtemisFrameOutputMode::kSurface;
  uint64_t delivered_frame_serial = 0;
#if AETHERARTEMIS_GODOT_PRESENTATION
  struct GodotCompositionTexture {
    uint64_t texture = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t content_revision = 0;
    uint64_t generation = 0;
  };
  // Metal can keep more than three direct-presented frames in flight while
  // Godot drains the asynchronous composition queue. Reusing an output RID
  // too early exposes a partially cleared/drawn frame (compressed or missing
  // characters) even though the following frame is correct.
  std::array<uint64_t, 6> godot_source_textures{};
  size_t godot_source_slot = 0;
  uint64_t godot_surface_texture = 0;
  std::unordered_map<uint64_t, GodotCompositionTexture>
      godot_composition_textures;
  uint64_t godot_composition_generation = 0;
  uint32_t godot_source_width = 0;
  uint32_t godot_source_height = 0;
  uint32_t godot_surface_width = 0;
  uint32_t godot_surface_height = 0;
  uint64_t godot_frame_serial = std::numeric_limits<uint64_t>::max();
  bool godot_gpu_plan_state_known = false;
  bool godot_last_used_gpu_plan = false;
  bool godot_presentation_reset_pending = false;
  double godot_plan_ms = 0.0;
  double godot_total_ms = 0.0;
  double godot_submit_ms = 0.0;
  double godot_flush_ms = 0.0;
  double godot_upload_ms = 0.0;
  uint32_t godot_cpu_entries = 0;
  uint32_t godot_gpu_entries = 0;
  uint32_t godot_textures_created_frame = 0;
  uint32_t godot_textures_updated_frame = 0;
  std::vector<uint8_t> godot_opaque_frame;
#endif
};

ProviderRuntime* Cast(void* runtime) {
  return static_cast<ProviderRuntime*>(runtime);
}

#if AETHERARTEMIS_GODOT_PRESENTATION
void ReleaseGodotTexture(const TVPGodotGpuBridgeCallbacks* bridge,
                         uint64_t* texture) {
  if (texture == nullptr || *texture == 0) return;
  if (bridge != nullptr && bridge->release_texture != nullptr) {
    bridge->release_texture(*texture);
  }
  *texture = 0;
}

void ReleaseGodotPresentation(ProviderRuntime* runtime,
                              bool release_source) {
  if (runtime == nullptr) return;
  const TVPGodotGpuBridgeCallbacks* bridge = TVPGodotGpuBridgeGet();
  ReleaseGodotTexture(bridge, &runtime->godot_surface_texture);
  runtime->godot_surface_width = 0;
  runtime->godot_surface_height = 0;
  for (auto& item : runtime->godot_composition_textures) {
    ReleaseGodotTexture(bridge, &item.second.texture);
  }
  runtime->godot_composition_textures.clear();
  if (release_source) {
    for (uint64_t& texture : runtime->godot_source_textures) {
      ReleaseGodotTexture(bridge, &texture);
    }
    runtime->godot_source_slot = 0;
    runtime->godot_source_width = 0;
    runtime->godot_source_height = 0;
  }
  runtime->godot_frame_serial = std::numeric_limits<uint64_t>::max();
  runtime->godot_gpu_plan_state_known = false;
  runtime->godot_presentation_reset_pending = false;
}
#endif

engine_result_t Fail(ProviderRuntime* runtime, engine_result_t result,
                     std::string message) {
  if (runtime != nullptr) runtime->error = std::move(message);
  return result;
}

engine_result_t CopyString(const std::string& value, char* output,
                           uint32_t output_size, uint32_t* bytes_written) {
  if (output == nullptr || output_size == 0) return ENGINE_RESULT_INVALID_ARGUMENT;
  const size_t copy_size = std::min<size_t>(value.size(), output_size - 1u);
  std::memcpy(output, value.data(), copy_size);
  output[copy_size] = '\0';
  if (bytes_written != nullptr) *bytes_written = static_cast<uint32_t>(copy_size);
  return copy_size == value.size() ? ENGINE_RESULT_OK : ENGINE_RESULT_INVALID_ARGUMENT;
}

int HexValue(char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

std::string FormDecode(const std::string& value) {
  std::string output;
  output.reserve(value.size());
  for (size_t index = 0; index < value.size(); ++index) {
    if (value[index] == '+') {
      output.push_back(' ');
      continue;
    }
    if (value[index] == '%' && index + 2u < value.size()) {
      const int high = HexValue(value[index + 1u]);
      const int low = HexValue(value[index + 2u]);
      if (high >= 0 && low >= 0) {
        output.push_back(static_cast<char>((high << 4) | low));
        index += 2u;
        continue;
      }
    }
    output.push_back(value[index]);
  }
  return output;
}

std::unordered_map<std::string, std::string> ParseForm(
    const std::string& form) {
  std::unordered_map<std::string, std::string> values;
  size_t begin = 0;
  while (begin <= form.size()) {
    const size_t end = form.find('&', begin);
    const std::string field =
        form.substr(begin, end == std::string::npos ? std::string::npos
                                                   : end - begin);
    const size_t separator = field.find('=');
    values[FormDecode(field.substr(0, separator))] =
        separator == std::string::npos
            ? std::string()
            : FormDecode(field.substr(separator + 1u));
    if (end == std::string::npos) break;
    begin = end + 1u;
  }
  return values;
}

bool ParseInt(const std::unordered_map<std::string, std::string>& values,
              const char* name, int* output) {
  const auto found = values.find(name);
  if (found == values.end() || output == nullptr) return false;
  int parsed = 0;
  const char* begin = found->second.data();
  const char* end = begin + found->second.size();
  const auto result = std::from_chars(begin, end, parsed);
  if (result.ec != std::errc{} || result.ptr != end) return false;
  *output = parsed;
  return true;
}

std::string JsonString(const std::string& value) {
  std::string result;
  result.reserve(value.size() + 2);
  result.push_back('"');
  for (const unsigned char character : value) {
    switch (character) {
      case '"': result += "\\\""; break;
      case '\\': result += "\\\\"; break;
      case '\b': result += "\\b"; break;
      case '\f': result += "\\f"; break;
      case '\n': result += "\\n"; break;
      case '\r': result += "\\r"; break;
      case '\t': result += "\\t"; break;
      default:
        if (character >= 0x20) result.push_back(static_cast<char>(character));
        break;
    }
  }
  result.push_back('"');
  return result;
}

bool IsPfArchiveCandidate(const std::filesystem::path& path) {
  std::string name = path.filename().string();
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  const size_t marker = name.find(".pfs");
  if (marker == std::string::npos) return false;
  const size_t suffix = marker + 4u;
  if (suffix == name.size()) return true;
  if (name[suffix] != '.') return false;
  return std::all_of(
      name.begin() + static_cast<std::ptrdiff_t>(suffix + 1u), name.end(),
      [](unsigned char c) { return std::isalnum(c) != 0 || c == '-' || c == '_'; });
}

bool HasPfArchiveSignature(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  std::array<char, 3> magic{};
  if (!input.read(magic.data(), static_cast<std::streamsize>(magic.size()))) {
    return false;
  }
  return magic == std::array<char, 3>{'p', 'f', '6'} ||
         magic == std::array<char, 3>{'p', 'f', '8'};
}

bool HasArtemisPfContainer(const std::filesystem::path& root) {
  std::error_code filesystem_error;
  if (std::filesystem::is_regular_file(root, filesystem_error)) {
    return IsPfArchiveCandidate(root) && HasPfArchiveSignature(root);
  }
  if (!std::filesystem::is_directory(root, filesystem_error)) return false;
  for (std::filesystem::directory_iterator iterator(root, filesystem_error), end;
       !filesystem_error && iterator != end; iterator.increment(filesystem_error)) {
    if (iterator->is_regular_file(filesystem_error) &&
        IsPfArchiveCandidate(iterator->path()) &&
        HasPfArchiveSignature(iterator->path())) {
      return true;
    }
  }
  return false;
}

int32_t Probe(void*, const char* game_root_path) {
  if (game_root_path == nullptr || game_root_path[0] == '\0') return 0;
  try {
    const std::filesystem::path game_root =
        std::filesystem::u8path(game_root_path);
    ArtemisVfs vfs;
    if (!vfs.Mount(game_root)) {
      // Keep a PF6/PF8 root attached to Artemis even when its index or tail is
      // damaged.  Returning zero here sends the directory to the legacy
      // KiriKiri host, which then reports a misleading missing startup.tjs.
      // OpenGame will still reject the incomplete archive with the storage
      // error, but the user receives the real Artemis failure and can repair
      // or re-import the package.
      return HasArtemisPfContainer(game_root) ? 10 : 0;
    }
    std::vector<uint8_t> config_bytes;
    if (!vfs.ReadAll("system.ini", &config_bytes)) {
      return HasArtemisPfContainer(game_root) ? 10 : 0;
    }
    const std::string config_source(
        reinterpret_cast<const char*>(config_bytes.data()),
        config_bytes.size());
    ArtemisConfig config;
    if (!ArtemisConfig::Parse(config_source, "WINDOWS", &config)) {
      return HasArtemisPfContainer(game_root) ? 10 : 0;
    }
    // Older Artemis packages keep the BOOT script at the archive root
    // (for example, `main.iet`) instead of the newer `system/first.iet`.
    // Resolve the configured entry so probing follows the same contract as
    // ArtemisScriptEngine::Boot rather than assuming one layout.
    if (!config.boot.empty() && vfs.Exists(config.boot)) return 100;
    if (HasArtemisPfContainer(game_root)) return 10;
  } catch (...) {
  }
  return 0;
}

engine_result_t Create(void*, const engine_runtime_host_v1_t* host,
                       const engine_create_desc_t* desc, void** out_runtime) {
  if (host == nullptr || desc == nullptr || out_runtime == nullptr) {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  *out_runtime = nullptr;
  if (host->api_version != ENGINE_RUNTIME_PROVIDER_API_VERSION) {
    return ENGINE_RESULT_NOT_SUPPORTED;
  }
  AETHER_PROVIDER_DIAG_LOG("Provider Create before constructor");
  auto runtime = std::unique_ptr<ProviderRuntime>(
      new (std::nothrow) ProviderRuntime(host, desc));
  AETHER_PROVIDER_DIAG_LOG("Provider Create after constructor");
  if (!runtime) return ENGINE_RESULT_INTERNAL_ERROR;
  *out_runtime = runtime.release();
  return ENGINE_RESULT_OK;
}

void Destroy(void* runtime) {
  ProviderRuntime* provider_runtime = Cast(runtime);
#if AETHERARTEMIS_GODOT_PRESENTATION
  ReleaseGodotPresentation(provider_runtime, true);
#endif
  delete provider_runtime;
}

engine_result_t OpenGame(void* opaque, const char* game_root,
                         const char* startup_script) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || game_root == nullptr || game_root[0] == '\0') {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  AETHER_PROVIDER_DIAG_LOG("Provider OpenGame entry");
  runtime->error.clear();
  if (!runtime->runtime.Open(std::filesystem::u8path(game_root),
                             startup_script != nullptr ? startup_script : "",
                             runtime->platform)) {
    return Fail(runtime, ENGINE_RESULT_IO_ERROR, runtime->runtime.last_error());
  }
  runtime->opened = true;
  runtime->paused = false;
  return ENGINE_RESULT_OK;
}

engine_result_t Tick(void* opaque, uint32_t delta_ms) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr) return ENGINE_RESULT_INVALID_ARGUMENT;
  if (!runtime->opened) return Fail(runtime, ENGINE_RESULT_INVALID_STATE,
                                    "Artemis game has not been opened");
  if (runtime->runtime.script_state() == ScriptRunState::kExited) {
    return Fail(runtime, ENGINE_RESULT_INVALID_STATE,
                "runtime requested termination");
  }
  if (runtime->paused) return ENGINE_RESULT_OK;
  if (!runtime->runtime.Tick(delta_ms)) {
    return Fail(runtime, ENGINE_RESULT_INTERNAL_ERROR,
                runtime->runtime.last_error());
  }
  if (runtime->runtime.script_state() == ScriptRunState::kExited) {
    return Fail(runtime, ENGINE_RESULT_INVALID_STATE,
                "runtime requested termination");
  }
  return ENGINE_RESULT_OK;
}

engine_result_t Pause(void* opaque) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr) return ENGINE_RESULT_INVALID_ARGUMENT;
  runtime->paused = true;
  runtime->runtime.Pause();
  return ENGINE_RESULT_OK;
}

engine_result_t Resume(void* opaque) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr) return ENGINE_RESULT_INVALID_ARGUMENT;
  runtime->paused = false;
  runtime->runtime.Resume();
  return ENGINE_RESULT_OK;
}

engine_result_t SetOption(void* opaque, const engine_option_t* option) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || option == nullptr || option->key_utf8 == nullptr) {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  const std::string key = option->key_utf8;
  const std::string value = option->value_utf8 != nullptr ? option->value_utf8 : "";
  if (key == ENGINE_OPTION_FRAME_OUTPUT) {
    ArtemisFrameOutputMode mode = ArtemisFrameOutputMode::kSurface;
    if (!ParseArtemisFrameOutputMode(value, &mode)) {
      return Fail(runtime, ENGINE_RESULT_INVALID_ARGUMENT,
                  "frame_output must be 'surface' or 'raw_source'");
    }
    if (mode == runtime->frame_output_mode) {
      runtime->error.clear();
      return ENGINE_RESULT_OK;
    }
    runtime->frame_output_mode = mode;
    runtime->delivered_frame_serial = std::numeric_limits<uint64_t>::max();
    if (mode == ArtemisFrameOutputMode::kRawSource) {
      // The enhancement host consumes the logical stage directly. Drop the
      // CPU-sized presentation copy so enabling enhancement also reduces
      // mobile memory instead of retaining both source and output surfaces.
      runtime->runtime.DiscardSurfaceFrameCache();
    }
#if AETHERARTEMIS_GODOT_PRESENTATION
    // A surface texture is not needed in raw mode. Releasing it on either
    // transition also forces a fresh presentation when enhancement is later
    // disabled without requiring a new Artemis frame.
    ReleaseGodotPresentation(runtime, false);
#endif
    runtime->error.clear();
    return ENGINE_RESULT_OK;
  }
  if (key == ENGINE_OPTION_ARTEMIS_MAX_VISUAL_DELTA_MS) {
    uint32_t milliseconds = 0;
    const char* begin = value.data();
    const char* end = begin + value.size();
    const auto parsed = std::from_chars(begin, end, milliseconds);
    if (value.empty() || parsed.ec != std::errc() || parsed.ptr != end ||
        milliseconds > 1000u) {
      return Fail(runtime, ENGINE_RESULT_INVALID_ARGUMENT,
                  "artemis.max_visual_delta_ms must be between 0 and 1000");
    }
    runtime->runtime.SetMaxVisualDeltaMs(milliseconds);
    runtime->error.clear();
    return ENGINE_RESULT_OK;
  }
  if (key == "artemis.platform") {
    runtime->platform = value.empty() ? "WINDOWS" : value;
    return ENGINE_RESULT_OK;
  }
  if (key == "artemis.variant") {
    if (value == "main") {
      runtime->native_variant = ArtemisNativeVariant::kMain;
    } else if (value == "compatible") {
      runtime->native_variant = ArtemisNativeVariant::kCompatible;
    } else if (value.empty() || value == "compatible-v2" ||
               value == "compatible_v2" || value == "v2" ||
               value == "auto") {
      runtime->native_variant = ArtemisNativeVariant::kCompatibleV2;
    } else {
      return Fail(runtime, ENGINE_RESULT_INVALID_ARGUMENT,
                  "unknown Artemis native variant: " + value);
    }
    runtime->runtime.SetNativeVariant(runtime->native_variant);
    return ENGINE_RESULT_OK;
  }
  return ENGINE_RESULT_OK;
}

engine_result_t SetSurfaceSize(void* opaque, uint32_t width, uint32_t height) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || width == 0 || height == 0) {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  runtime->runtime.SetSurfaceSize(width, height);
#if AETHERARTEMIS_GODOT_PRESENTATION
  if (runtime->godot_surface_width != width ||
      runtime->godot_surface_height != height) {
    ReleaseGodotPresentation(runtime, false);
  }
#endif
  return ENGINE_RESULT_OK;
}

engine_result_t GetFrameDesc(void* opaque, engine_frame_desc_t* output) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || output == nullptr ||
      output->struct_size < sizeof(engine_frame_desc_t)) {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  const bool raw_source = runtime->frame_output_mode ==
                          ArtemisFrameOutputMode::kRawSource;
  const auto geometry = SelectArtemisFrameOutputGeometry(
      runtime->frame_output_mode, runtime->runtime.width(),
      runtime->runtime.height(), runtime->runtime.surface_width(),
      runtime->runtime.surface_height());
  output->width = geometry.width;
  output->height = geometry.height;
  output->stride_bytes = geometry.stride_bytes;
  output->pixel_format = ENGINE_PIXEL_FORMAT_RGBA8888;
  output->frame_serial = raw_source ? runtime->runtime.frame_serial()
                                    : runtime->runtime.surface_frame_serial();
  return ENGINE_RESULT_OK;
}

engine_result_t ReadFrame(void* opaque, void* output, size_t output_size) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || output == nullptr) return ENGINE_RESULT_INVALID_ARGUMENT;
  const bool raw_source = runtime->frame_output_mode ==
                          ArtemisFrameOutputMode::kRawSource;
  const auto& frame = raw_source ? runtime->runtime.frame()
                                 : runtime->runtime.surface_frame();
  if (output_size < frame.size()) {
    return Fail(runtime, ENGINE_RESULT_INVALID_ARGUMENT,
                "RGBA frame output buffer is too small");
  }
  std::memcpy(output, frame.data(), frame.size());
  runtime->delivered_frame_serial = raw_source
      ? runtime->runtime.frame_serial()
      : runtime->runtime.surface_frame_serial();
  return ENGINE_RESULT_OK;
}

#if AETHERARTEMIS_GODOT_PRESENTATION
engine_result_t GetGodotNativeFrameTexture(
    void* opaque, uint64_t* output_texture, uint32_t* output_width,
    uint32_t* output_height, uint64_t* output_frame_serial) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || output_texture == nullptr ||
      output_width == nullptr || output_height == nullptr ||
      output_frame_serial == nullptr) {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  const auto total_started = std::chrono::steady_clock::now();

  const TVPGodotGpuBridgeCallbacks* bridge = TVPGodotGpuBridgeGet();
  if (bridge == nullptr || bridge->create_rgba == nullptr ||
      bridge->release_texture == nullptr || bridge->update_rgba == nullptr ||
      bridge->clear_rgba == nullptr || bridge->copy_triangles == nullptr ||
      bridge->draw_triangles == nullptr) {
    return ENGINE_RESULT_NOT_SUPPORTED;
  }

  const uint32_t logical_width = runtime->runtime.width();
  const uint32_t logical_height = runtime->runtime.height();
  const uint32_t surface_width = runtime->runtime.surface_width();
  const uint32_t surface_height = runtime->runtime.surface_height();
  const std::vector<uint8_t>& logical_frame = runtime->runtime.frame();
  const uint64_t source_serial = runtime->runtime.frame_serial();
  ArtemisGpuCompositionPlan gpu_plan;
  const auto plan_started = std::chrono::steady_clock::now();
  const bool use_gpu_plan = runtime->runtime.BuildGpuCompositionPlan(&gpu_plan);
  if (logical_width == 0 || logical_height == 0 || surface_width == 0 ||
      surface_height == 0 ||
      logical_frame.size() !=
          static_cast<size_t>(logical_width) * logical_height * 4u) {
    return ENGINE_RESULT_INVALID_STATE;
  }

  runtime->godot_plan_ms = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - plan_started).count();
  runtime->godot_cpu_entries = 0;
  runtime->godot_gpu_entries = 0;
  runtime->godot_textures_created_frame = 0;
  runtime->godot_textures_updated_frame = 0;
  runtime->godot_upload_ms = 0.0;
  for (const auto& entry : gpu_plan.entries) {
    if (entry.cpu_image && entry.cpu_image->valid()) {
      ++runtime->godot_cpu_entries;
    } else if (entry.gpu_frame.valid()) {
      ++runtime->godot_gpu_entries;
    }
  }
  if (!use_gpu_plan && !runtime->godot_composition_textures.empty()) {
    for (auto& item : runtime->godot_composition_textures) {
      ReleaseGodotTexture(bridge, &item.second.texture);
    }
    runtime->godot_composition_textures.clear();
  }
  const bool recreate_source =
      runtime->godot_source_textures[0] == 0 ||
      runtime->godot_source_width != logical_width ||
      runtime->godot_source_height != logical_height;
  const bool gpu_plan_mode_changed =
      runtime->godot_gpu_plan_state_known &&
      runtime->godot_last_used_gpu_plan != use_gpu_plan;
  const bool source_needs_update =
      recreate_source || runtime->godot_frame_serial != source_serial ||
      gpu_plan_mode_changed;
  const std::vector<uint8_t>* cpu_presentation_frame = &logical_frame;
  if (!use_gpu_plan && source_needs_update) {
    cpu_presentation_frame =
        &aetherinternal::artemis::runtime::
            PrepareArtemisOpaquePresentationFrame(
                logical_frame, &runtime->godot_opaque_frame);
  }
  if (recreate_source) {
    ReleaseGodotPresentation(runtime, true);
    for (uint64_t& texture : runtime->godot_source_textures) {
      texture = bridge->create_rgba(
          logical_width, logical_height,
          use_gpu_plan ? nullptr : cpu_presentation_frame->data(),
          use_gpu_plan ? 0u : logical_width * 4u);
      if (texture == 0) {
        ReleaseGodotPresentation(runtime, true);
        return ENGINE_RESULT_NOT_SUPPORTED;
      }
    }
    runtime->godot_source_width = logical_width;
    runtime->godot_source_height = logical_height;
  }
  if (source_needs_update && !recreate_source) {
    runtime->godot_source_slot =
        (runtime->godot_source_slot + 1u) %
        runtime->godot_source_textures.size();
  }
  const uint64_t source_output_texture =
      runtime->godot_source_textures[runtime->godot_source_slot];
  if (!recreate_source && !use_gpu_plan && source_needs_update) {
    const tTVPRect logical_rect(0, 0, static_cast<tjs_int>(logical_width),
                                static_cast<tjs_int>(logical_height));
    if (!bridge->update_rgba(source_output_texture,
                             cpu_presentation_frame->data(),
                             logical_width * 4u,
                             &logical_rect)) {
      ReleaseGodotPresentation(runtime, true);
      return ENGINE_RESULT_NOT_SUPPORTED;
    }
  }

  if (use_gpu_plan && source_needs_update) {
    constexpr uint32_t kCompositionClearArgb = 0x00000000u;
    const ArtemisGpuPresentationAlphaMode composition_alpha_mode =
        SelectArtemisGpuPresentationAlphaMode(kCompositionClearArgb);
    const auto submit_started = std::chrono::steady_clock::now();
    const uint64_t composition_generation =
        ++runtime->godot_composition_generation;
    const tTVPRect logical_rect(0, 0, static_cast<tjs_int>(logical_width),
                                static_cast<tjs_int>(logical_height));
    if (!bridge->clear_rgba(source_output_texture, kCompositionClearArgb,
                            &logical_rect)) {
      return ENGINE_RESULT_NOT_SUPPORTED;
    }
    for (const auto& entry : gpu_plan.entries) {
      uint64_t source_texture = 0;
      const tTVPPointD* destination = nullptr;
      const tTVPPointD* source = nullptr;
      tTVPPointD destination_points[6];
      tTVPPointD source_points[6];
      tTVPRect clip = logical_rect;
      float opacity = entry.opacity;
      uint32_t blend_mode = TVP_GODOT_GPU_TRIANGLE_TVP_BLEND |
          (composition_alpha_mode ==
                   ArtemisGpuPresentationAlphaMode::kAccumulateDestination
               ? TVP_GODOT_GPU_BLEND_ALPHA_D
               : TVP_GODOT_GPU_BLEND_ALPHA);
      if (entry.cpu_image && entry.cpu_image->valid()) {
        const uint64_t texture_key = entry.cpu_texture_key != 0
            ? entry.cpu_texture_key : entry.cpu_cache_key;
        auto cached = runtime->godot_composition_textures.find(
            texture_key);
        if (cached == runtime->godot_composition_textures.end() ||
            cached->second.width != entry.cpu_image->width ||
            cached->second.height != entry.cpu_image->height) {
          if (cached != runtime->godot_composition_textures.end()) {
            ReleaseGodotTexture(bridge, &cached->second.texture);
            runtime->godot_composition_textures.erase(cached);
          }
          ProviderRuntime::GodotCompositionTexture created;
          created.texture = bridge->create_rgba(
              entry.cpu_image->width, entry.cpu_image->height,
              entry.cpu_image->pixels.data(), entry.cpu_image->width * 4u);
          if (created.texture == 0) return ENGINE_RESULT_NOT_SUPPORTED;
          ++runtime->godot_textures_created_frame;
          created.width = entry.cpu_image->width;
          created.height = entry.cpu_image->height;
          created.content_revision = entry.cpu_texture_revision;
          cached = runtime->godot_composition_textures.emplace(
              texture_key, created).first;
        } else if (cached->second.content_revision !=
                   entry.cpu_texture_revision) {
          const auto upload_started = std::chrono::steady_clock::now();
          const tTVPRect update_rect(
              0, 0, static_cast<tjs_int>(entry.cpu_image->width),
              static_cast<tjs_int>(entry.cpu_image->height));
          if (!bridge->update_rgba(
                  cached->second.texture, entry.cpu_image->pixels.data(),
                  entry.cpu_image->width * 4u, &update_rect)) {
            return ENGINE_RESULT_NOT_SUPPORTED;
          }
          cached->second.content_revision = entry.cpu_texture_revision;
          runtime->godot_upload_ms +=
              std::chrono::duration<double, std::milli>(
                  std::chrono::steady_clock::now() - upload_started).count();
          ++runtime->godot_textures_updated_frame;
        }
        cached->second.generation = composition_generation;
        source_texture = cached->second.texture;
        for (size_t point = 0; point < 6u; ++point) {
          destination_points[point] = {
              entry.destination[point].x, entry.destination[point].y};
          source_points[point] = {
              entry.source[point].x, entry.source[point].y};
        }
        destination = destination_points;
        source = source_points;
        clip = tTVPRect(entry.clip_left, entry.clip_top,
                        entry.clip_right, entry.clip_bottom);
        opacity = 1.0f;
      } else if (entry.gpu_frame.valid()) {
        source_texture = entry.gpu_frame.texture;
        for (size_t point = 0; point < 6u; ++point) {
          destination_points[point] = {
              entry.destination[point].x, entry.destination[point].y};
          source_points[point] = {
              entry.source[point].x, entry.source[point].y};
        }
        destination = destination_points;
        source = source_points;
        clip = tTVPRect(entry.clip_left, entry.clip_top,
                        entry.clip_right, entry.clip_bottom);
        blend_mode |= TVP_GODOT_GPU_TRIANGLE_SOURCE_PREMULTIPLIED;
      } else {
        continue;
      }
      if (!bridge->draw_triangles(
              source_output_texture, source_texture, 2u, &clip,
              destination, source, opacity, blend_mode)) {
        return ENGINE_RESULT_NOT_SUPPORTED;
      }
    }
    for (auto iterator = runtime->godot_composition_textures.begin();
         iterator != runtime->godot_composition_textures.end();) {
      if (iterator->second.generation == composition_generation) {
        ++iterator;
        continue;
      }
      ReleaseGodotTexture(bridge, &iterator->second.texture);
      iterator = runtime->godot_composition_textures.erase(iterator);
    }
    runtime->godot_submit_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - submit_started).count();
  }

  const bool raw_source = runtime->frame_output_mode ==
                          ArtemisFrameOutputMode::kRawSource;
  uint64_t presented_texture = source_output_texture;
  if (!raw_source &&
      (surface_width != logical_width || surface_height != logical_height)) {
    const bool recreate_surface =
        runtime->godot_surface_texture == 0 ||
        runtime->godot_surface_width != surface_width ||
        runtime->godot_surface_height != surface_height;
    if (recreate_surface) {
      ReleaseGodotTexture(bridge, &runtime->godot_surface_texture);
      runtime->godot_surface_texture =
          bridge->create_rgba(surface_width, surface_height, nullptr, 0);
      if (runtime->godot_surface_texture == 0) {
        return ENGINE_RESULT_NOT_SUPPORTED;
      }
      runtime->godot_surface_width = surface_width;
      runtime->godot_surface_height = surface_height;
    }

    if (recreate_surface || source_needs_update) {
      const tTVPRect surface_rect(0, 0, static_cast<tjs_int>(surface_width),
                                  static_cast<tjs_int>(surface_height));
      if (!bridge->clear_rgba(runtime->godot_surface_texture, 0xff000000u,
                              &surface_rect)) {
        return ENGINE_RESULT_NOT_SUPPORTED;
      }
      const ArtemisPresentationViewport viewport =
          aetherinternal::artemis::runtime::
              ComputeArtemisPresentationViewport(
                  logical_width, logical_height, surface_width,
                  surface_height);
      const tTVPRect clip(
          static_cast<tjs_int>(viewport.left),
          static_cast<tjs_int>(viewport.top),
          static_cast<tjs_int>(viewport.left + viewport.width),
          static_cast<tjs_int>(viewport.top + viewport.height));
      const tTVPPointD destination[6] = {
          {static_cast<double>(viewport.left),
           static_cast<double>(viewport.top)},
          {static_cast<double>(viewport.left + viewport.width),
           static_cast<double>(viewport.top)},
          {static_cast<double>(viewport.left),
           static_cast<double>(viewport.top + viewport.height)},
          {static_cast<double>(viewport.left + viewport.width),
           static_cast<double>(viewport.top)},
          {static_cast<double>(viewport.left),
           static_cast<double>(viewport.top + viewport.height)},
          {static_cast<double>(viewport.left + viewport.width),
           static_cast<double>(viewport.top + viewport.height)},
      };
      const tTVPPointD source[6] = {
          {0.0, 0.0},
          {static_cast<double>(logical_width), 0.0},
          {0.0, static_cast<double>(logical_height)},
          {static_cast<double>(logical_width), 0.0},
          {0.0, static_cast<double>(logical_height)},
          {static_cast<double>(logical_width),
           static_cast<double>(logical_height)},
      };
      if (!bridge->copy_triangles(runtime->godot_surface_texture,
                                  source_output_texture, 2u, &clip,
                                  destination, source)) {
        return ENGINE_RESULT_NOT_SUPPORTED;
      }
    }
    presented_texture = runtime->godot_surface_texture;
  }
  const auto flush_started = std::chrono::steady_clock::now();
  if (bridge->flush != nullptr) bridge->flush();
  runtime->godot_flush_ms = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - flush_started).count();

  runtime->godot_frame_serial = source_serial;
  runtime->godot_gpu_plan_state_known = true;
  runtime->godot_last_used_gpu_plan = use_gpu_plan;
  runtime->godot_presentation_reset_pending = gpu_plan_mode_changed;
  *output_texture = presented_texture;
  *output_width = raw_source ? logical_width : surface_width;
  *output_height = raw_source ? logical_height : surface_height;
  *output_frame_serial = source_serial;
  runtime->godot_total_ms = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - total_started).count();
  return ENGINE_RESULT_OK;
}
#endif

engine_result_t SendInput(void* opaque, const engine_input_event_t* event) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || event == nullptr ||
      event->struct_size < sizeof(engine_input_event_t)) {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  RuntimeInput input;
  input.x = event->x;
  input.y = event->y;
  input.delta_x = event->delta_x;
  input.delta_y = event->delta_y;
  input.pointer_id = event->pointer_id;
  input.button = event->button;
  input.key = event->key_code;
  input.modifiers = event->modifiers;
  input.codepoint = event->unicode_codepoint;
  switch (event->type) {
    case ENGINE_INPUT_EVENT_POINTER_DOWN: input.type = RuntimeInputType::kPointerDown; break;
    case ENGINE_INPUT_EVENT_POINTER_MOVE: input.type = RuntimeInputType::kPointerMove; break;
    case ENGINE_INPUT_EVENT_POINTER_UP: input.type = RuntimeInputType::kPointerUp; break;
    case ENGINE_INPUT_EVENT_POINTER_SCROLL: input.type = RuntimeInputType::kPointerScroll; break;
    case ENGINE_INPUT_EVENT_KEY_DOWN: input.type = RuntimeInputType::kKeyDown; break;
    case ENGINE_INPUT_EVENT_KEY_UP: input.type = RuntimeInputType::kKeyUp; break;
    case ENGINE_INPUT_EVENT_TEXT_INPUT: input.type = RuntimeInputType::kText; break;
    case ENGINE_INPUT_EVENT_BACK: input.type = RuntimeInputType::kBack; break;
    default: return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  runtime->runtime.SendSurfaceInput(input);
  return ENGINE_RESULT_OK;
}

engine_result_t GetMenu(void*, char* output, uint32_t output_size,
                        uint32_t* bytes_written) {
  return CopyString("[]", output, output_size, bytes_written);
}

engine_result_t ActivateMenu(void*, const char*) {
  return ENGINE_RESULT_NOT_SUPPORTED;
}

engine_result_t GetFrameRenderedFlag(void* opaque, uint32_t* rendered) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || rendered == nullptr) return ENGINE_RESULT_INVALID_ARGUMENT;
  const uint64_t current_serial =
      runtime->frame_output_mode == ArtemisFrameOutputMode::kRawSource
          ? runtime->runtime.frame_serial()
          : runtime->runtime.surface_frame_serial();
  *rendered = current_serial != runtime->delivered_frame_serial ? 1u : 0u;
  return ENGINE_RESULT_OK;
}

engine_result_t GetRendererInfo(void* opaque, char* output,
                                uint32_t output_size) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr) return ENGINE_RESULT_INVALID_ARGUMENT;
  std::string renderer = "Artemis CPU RGBA compositor (PNG/JPEG)";
#if AETHERARTEMIS_GODOT_PRESENTATION
  if (TVPGodotGpuBridgeGet() != nullptr) {
    renderer += " + Godot GPU surface presentation";
  }
#endif
  renderer += " emote_completed=" +
              std::to_string(runtime->runtime.emote_render_completed_count());
  renderer += " emote_active=" + std::to_string(
      runtime->runtime.emote_render_active_completed_count());
  renderer += " emote_active_players=" + std::to_string(
      runtime->runtime.emote_active_player_count());
  renderer += " emote_gpu_capable=" + std::to_string(
      runtime->runtime.emote_gpu_output_capable_count());
  renderer += " emote_gpu_frames=" + std::to_string(
      runtime->runtime.emote_gpu_frame_count());
  renderer += " emote_gpu_reject=" +
              runtime->runtime.emote_gpu_reject_summary();
  renderer += " gpu_plan_reject=" +
              (runtime->runtime.gpu_plan_reject_reason().empty()
                   ? std::string("none")
                   : runtime->runtime.gpu_plan_reject_reason());
  renderer += " emote_interval_ms=" + std::to_string(
      runtime->runtime.emote_scene_render_interval_ms());
  renderer += " emote_cost_ms=" + std::to_string(
      runtime->runtime.emote_render_cost_ms());
  renderer += " emote_create_ms=" + std::to_string(
      runtime->runtime.emote_create_cost_ms());
  renderer += " emote_create_max_ms=" + std::to_string(
      runtime->runtime.emote_create_max_cost_ms());
  renderer += " emote_cache_clone_ms=" + std::to_string(
      runtime->runtime.emote_cache_clone_cost_ms());
  renderer += " emote_materialize_ms=" + std::to_string(
      runtime->runtime.emote_materialize_cost_ms());
  renderer += " emote_sdk_create_ms=" + std::to_string(
      runtime->runtime.emote_sdk_create_cost_ms());
  renderer += " emote_template_seed_ms=" + std::to_string(
      runtime->runtime.emote_template_seed_cost_ms());
  renderer += " emote_template_hits=" + std::to_string(
      runtime->runtime.emote_template_hit_count());
  renderer += " emote_template_misses=" + std::to_string(
      runtime->runtime.emote_template_miss_count());
  renderer += " emote_progress_ms=" + std::to_string(
      runtime->runtime.emote_progress_cost_ms());
  renderer += " emote_setup_ms=" + std::to_string(
      runtime->runtime.emote_setup_cost_ms());
  renderer += " emote_draw_ms=" + std::to_string(
      runtime->runtime.emote_sdk_draw_cost_ms());
  renderer += " emote_read_pixels_ms=" + std::to_string(
      runtime->runtime.emote_read_pixels_cost_ms());
  renderer += " emote_gpu_batch_ms=" + std::to_string(
      runtime->runtime.emote_gpu_batch_cost_ms());
  renderer += " emote_fence_ms=" + std::to_string(
      runtime->runtime.emote_fence_cost_ms());
  renderer += " emote_flush_ms=" + std::to_string(
      runtime->runtime.emote_flush_cost_ms());
  renderer += " emote_read_submit_ms=" + std::to_string(
      runtime->runtime.emote_read_submit_cost_ms());
  renderer += " emote_read_wait_ms=" + std::to_string(
      runtime->runtime.emote_read_wait_cost_ms());
  renderer += " emote_read_copy_ms=" + std::to_string(
      runtime->runtime.emote_read_copy_cost_ms());
  renderer += " tick_pre_emote_ms=" + std::to_string(
      runtime->runtime.tick_pre_emote_cost_ms());
  renderer += " tick_emote_ms=" + std::to_string(
      runtime->runtime.tick_emote_cost_ms());
  renderer += " tick_renderer_ms=" + std::to_string(
      runtime->runtime.tick_renderer_cost_ms());
  renderer += " tick_post_renderer_ms=" + std::to_string(
      runtime->runtime.tick_post_renderer_cost_ms());
  renderer += " emote_render_size=" +
      std::to_string(runtime->runtime.emote_render_width()) + "x" +
      std::to_string(runtime->runtime.emote_render_height());
  renderer += " composite_ms=" + std::to_string(
      runtime->runtime.composite_cost_ms());
  renderer += " presentation_ms=" + std::to_string(
      runtime->runtime.presentation_cost_ms());
#if AETHERARTEMIS_GODOT_PRESENTATION
  renderer += " gpu_plan_ms=" + std::to_string(runtime->godot_plan_ms);
  renderer += " gpu_total_ms=" + std::to_string(runtime->godot_total_ms);
  renderer += " gpu_submit_ms=" + std::to_string(runtime->godot_submit_ms);
  renderer += " gpu_flush_ms=" + std::to_string(runtime->godot_flush_ms);
  renderer += " gpu_upload_ms=" + std::to_string(runtime->godot_upload_ms);
  renderer += " gpu_cpu_entries=" +
              std::to_string(runtime->godot_cpu_entries);
  renderer += " gpu_sdk_entries=" +
              std::to_string(runtime->godot_gpu_entries);
  renderer += " gpu_created_frame=" +
              std::to_string(runtime->godot_textures_created_frame);
  renderer += " gpu_updated_frame=" +
              std::to_string(runtime->godot_textures_updated_frame);
#endif
  return CopyString(renderer, output, output_size, nullptr);
}

engine_result_t GetMemoryStats(void* opaque, engine_memory_stats_t* stats) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || stats == nullptr ||
      stats->struct_size < sizeof(engine_memory_stats_t)) {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  stats->graphic_cache_bytes = runtime->runtime.cached_surface_bytes();
  stats->graphic_cache_limit_bytes = 0;
  stats->archive_cache_entries = 0;
#if defined(__APPLE__)
  task_vm_info_data_t vm_info{};
  mach_msg_type_number_t vm_info_count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO,
                reinterpret_cast<task_info_t>(&vm_info),
                &vm_info_count) == KERN_SUCCESS) {
    stats->process_resident_bytes = vm_info.resident_size;
    stats->process_physical_footprint_bytes = vm_info.phys_footprint;
    stats->process_peak_physical_footprint_bytes =
        vm_info.ledger_phys_footprint_peak > 0
            ? static_cast<uint64_t>(vm_info.ledger_phys_footprint_peak)
            : stats->process_physical_footprint_bytes;
#if TARGET_OS_IPHONE
    stats->process_available_bytes = vm_info.limit_bytes_remaining;
#endif
  }
#endif
  stats->process_peak_physical_footprint_bytes = std::max(
      stats->process_peak_physical_footprint_bytes,
      stats->process_physical_footprint_bytes);
  return ENGINE_RESULT_OK;
}

engine_result_t GetDebugInfo(void* opaque, char* output, uint32_t output_size,
                             uint32_t* bytes_written) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr) return ENGINE_RESULT_INVALID_ARGUMENT;
  std::string json =
      "{\"runtime\":\"artemis\",\"scriptState\":" +
      std::to_string(static_cast<int>(runtime->runtime.script_state())) +
      ",\"frameOutput\":" +
      JsonString(ArtemisFrameOutputModeName(runtime->frame_output_mode)) +
      ",\"frameOutputWidth\":" +
      std::to_string(runtime->frame_output_mode ==
                             ArtemisFrameOutputMode::kRawSource
                         ? runtime->runtime.width()
                         : runtime->runtime.surface_width()) +
      ",\"frameOutputHeight\":" +
      std::to_string(runtime->frame_output_mode ==
                             ArtemisFrameOutputMode::kRawSource
                         ? runtime->runtime.height()
                         : runtime->runtime.surface_height()) +
      ",\"scriptWaitReason\":" +
      JsonString(runtime->runtime.script_wait_reason()) +
      ",\"transitionActive\":" +
      (runtime->runtime.transition_active() ? "true" : "false") +
      ",\"transitionElapsedMs\":" +
      std::to_string(runtime->runtime.transition_elapsed_ms()) +
      ",\"transitionDurationMs\":" +
      std::to_string(runtime->runtime.transition_duration_ms()) +
      ",\"transitionCompletionPending\":" +
      (runtime->runtime.transition_completion_pending() ? "true" : "false") +
      ",\"layers\":" + std::to_string(runtime->runtime.layer_count()) +
      ",\"emotePlayers\":" +
      std::to_string(runtime->runtime.emote_player_count()) +
      ",\"emoteLayers\":" +
      std::to_string(runtime->runtime.emote_layer_count()) +
      ",\"emotePlayerTemplates\":" +
      std::to_string(runtime->runtime.emote_player_template_count()) +
      ",\"emoteRenderSubmitted\":" +
      std::to_string(runtime->runtime.emote_render_submitted_count()) +
      ",\"emoteRenderCompleted\":" +
      std::to_string(runtime->runtime.emote_render_completed_count()) +
      ",\"emoteRenderActiveCompleted\":" +
      std::to_string(
          runtime->runtime.emote_render_active_completed_count()) +
      ",\"emoteReadbacksPending\":" +
      std::to_string(runtime->runtime.emote_pending_readback_count()) +
      ",\"emoteRenderIntervalMs\":" +
      std::to_string(runtime->runtime.emote_scene_render_interval_ms()) +
      ",\"emoteRenderCostMs\":" +
      std::to_string(runtime->runtime.emote_render_cost_ms()) +
      ",\"runtimeJournalEntries\":" +
      std::to_string(runtime->runtime.runtime_journal_size()) +
      ",\"cachedSurfaceBytes\":" +
      std::to_string(runtime->runtime.cached_surface_bytes()) +
      ",\"surfaceCacheEntries\":" +
      std::to_string(runtime->runtime.surface_cache_entry_count()) +
      ",\"surfaceCacheBindings\":" +
      std::to_string(runtime->runtime.surface_cache_binding_count()) +
      ",\"surfaceCacheHistory\":" +
      std::to_string(runtime->runtime.surface_cache_history_count()) +
      ",\"surfaceCachePinnedBytes\":" +
      std::to_string(runtime->runtime.surface_cache_pinned_bytes()) +
      ",\"intermediateCacheHits\":" +
      std::to_string(runtime->runtime.intermediate_cache_hits()) +
      ",\"intermediateCacheMisses\":" +
      std::to_string(runtime->runtime.intermediate_cache_misses()) +
      ",\"uiEvents\":" + std::to_string(runtime->runtime.ui_event_count()) +
      ",\"uiList\":" +
      JsonString(runtime->runtime.debug_variable("ui.list.all.btn")) +
      ",\"buttonName\":" +
      JsonString(runtime->runtime.debug_lua_variable("btn.name")) +
      ",\"buttonGroup\":" +
      JsonString(runtime->runtime.debug_lua_variable("btn.group")) +
      ",\"buttonCursor\":" +
      JsonString(runtime->runtime.debug_lua_variable("btn.cursor")) +
      ",\"buttonClick\":" +
      JsonString(runtime->runtime.debug_lua_variable("flg.btnclick")) +
      ",\"buttonEntry\":" +
      JsonString(runtime->runtime.debug_lua_variable(
          "btn.ttl1.p.bt_start.name")) +
      ",\"buttonDisabled\":" +
      JsonString(runtime->runtime.debug_lua_variable(
          "btn.ttl1.dis.bt_start")) +
      ",\"buttonStop\":" +
      JsonString(runtime->runtime.debug_lua_variable("flg.btnstop")) +
      ",\"cgSet\":" +
      JsonString(runtime->runtime.debug_lua_variable("flg.excgbuff.set")) +
      ",\"cgCount\":" +
      JsonString(runtime->runtime.debug_lua_variable("flg.excgbuff.count")) +
      ",\"cgMax\":" +
      JsonString(runtime->runtime.debug_lua_variable("flg.excgbuff.max")) +
      ",\"cgUi\":" +
      JsonString(runtime->runtime.debug_lua_variable("flg.cgcg")) +
      ",\"cgCheck\":" +
      JsonString(runtime->runtime.debug_variable("t.check")) +
      ",\"waitFlag\":" +
      JsonString(runtime->runtime.debug_lua_variable("flg.waitflag")) +
      ",\"delayFlag\":" +
      JsonString(runtime->runtime.debug_lua_variable("flg.delay")) +
      ",\"textClickFlag\":" +
      JsonString(runtime->runtime.debug_lua_variable("flg.txclick")) +
      ",\"uiFlag\":" +
      JsonString(runtime->runtime.debug_lua_variable("flg.ui")) +
      ",\"lastScriptDebug\":" +
      JsonString(runtime->runtime.last_script_debug_message()) +
      ",\"lastInputDebug\":" +
      JsonString(runtime->runtime.last_input_debug()) +
      ",\"language\":" +
      JsonString(runtime->runtime.debug_variable("g.language")) +
      ",\"languageCount\":" +
      JsonString(runtime->runtime.debug_variable("g.language_all.size")) +
      ",\"language0\":" +
      JsonString(runtime->runtime.debug_variable("g.language_all.0")) +
      ",\"languageFile\":" +
      JsonString(runtime->runtime.debug_variable("t.language.file")) +
      ",\"languageExists\":" +
      JsonString(runtime->runtime.debug_variable("t.exist")) +
      ",\"osNamePath\":" +
      JsonString(runtime->runtime.debug_variable("os_name_path")) +
      ",\"eventFilter\":" +
      JsonString(runtime->runtime.debug_variable("t.eventfilter")) +
      ",\"sceneSkip\":" +
      JsonString(runtime->runtime.debug_variable("t.sceneskip")) +
      ",\"localTime\":" +
      JsonString(runtime->runtime.debug_variable("t.time")) +
      ",\"localMfade\":" +
      JsonString(runtime->runtime.debug_variable("t.mfade")) +
      ",\"localInput2\":" +
      JsonString(runtime->runtime.debug_variable("t.input2")) +
      ",\"localExistSt\":" +
      JsonString(runtime->runtime.debug_variable("t.exist_st")) +
      ",\"dialogActive\":" +
      (runtime->runtime.dialog_active() ? "true" : "false") +
      ",\"dialogTitle\":" + JsonString(runtime->runtime.dialog_title()) +
      ",\"dialogMessage\":" +
      JsonString(runtime->runtime.dialog_message()) +
      ",\"dialogText\":" + JsonString(runtime->runtime.dialog_text()) +
      ",\"dialogYesNo\":" +
      (runtime->runtime.dialog_yes_no() ? "true" : "false") +
      ",\"dialogTextField\":" +
      (runtime->runtime.dialog_text_field() ? "true" : "false") +
      ",\"frameSerial\":" + std::to_string(runtime->runtime.frame_serial()) +
      ",\"logicalWidth\":" + std::to_string(runtime->runtime.width()) +
      ",\"logicalHeight\":" + std::to_string(runtime->runtime.height()) +
      ",\"surfaceWidth\":" +
      std::to_string(runtime->runtime.surface_width()) +
      ",\"surfaceHeight\":" +
      std::to_string(runtime->runtime.surface_height()) +
      ",\"scriptStack\":[";
  const auto stack = runtime->runtime.script_stack();
  for (size_t index = 0; index < stack.size(); ++index) {
    if (index != 0) json.push_back(',');
    const auto& fields = stack[index].fields;
    const auto get = [&fields](const char* name) {
      const auto found = fields.find(name);
      return found != fields.end() ? found->second.ToString() : std::string();
    };
    json += "{\"file\":" + JsonString(get("file")) +
            ",\"index\":" + JsonString(get("index")) +
            ",\"line\":" + JsonString(get("line")) +
            ",\"command\":" + JsonString(get("command")) +
            ",\"label\":" + JsonString(get("label")) + "}";
  }
  json += "],\"commandTrace\":[";
  const auto command_trace = runtime->runtime.command_trace();
  for (size_t index = 0; index < command_trace.size(); ++index) {
    if (index != 0) json.push_back(',');
    json += JsonString(command_trace[index]);
  }
  json += "],\"nativeCommandCoverage\":[";
  const auto native_command_coverage =
      runtime->runtime.native_command_coverage();
  for (size_t index = 0; index < native_command_coverage.size(); ++index) {
    if (index != 0) json.push_back(',');
    json += JsonString(native_command_coverage[index]);
  }
  json += "],\"layerIds\":[";
  const auto layer_ids = runtime->runtime.layer_ids();
  for (size_t index = 0; index < layer_ids.size(); ++index) {
    if (index != 0) json.push_back(',');
    json += JsonString(layer_ids[index]);
  }
  json += "],\"clickTargets\":[";
  const auto click_targets = runtime->runtime.click_targets();
  for (size_t index = 0; index < click_targets.size(); ++index) {
    if (index != 0) json.push_back(',');
    const auto& target = click_targets[index];
    json += "{\"id\":" + JsonString(target.id) +
            ",\"left\":" + std::to_string(target.left) +
            ",\"top\":" + std::to_string(target.top) +
            ",\"width\":" + std::to_string(target.width) +
            ",\"height\":" + std::to_string(target.height) +
            ",\"hitX\":" + std::to_string(target.hit_x) +
            ",\"hitY\":" + std::to_string(target.hit_y) +
            ",\"hasHitPoint\":" +
            (target.has_hit_point ? "true" : "false") +
            ",\"centerHit\":" + (target.center_hit ? "true" : "false") +
            "}";
  }
  json += "]}";
  return CopyString(json, output, output_size, bytes_written);
}

const char* GetLastError(void* opaque) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr) return "Artemis runtime handle is null";
  if (!runtime->error.empty()) return runtime->error.c_str();
  return runtime->runtime.last_error().c_str();
}

engine_result_t SubmitPlatformResponse(void* opaque, const char* operation,
                                       const char* argument) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || operation == nullptr) {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  if (std::strcmp(operation, "call_native") == 0) {
    const auto values = ParseForm(argument != nullptr ? argument : "");
    const auto found = values.find("result");
    const std::string result =
        found != values.end()
            ? found->second
            : std::string(argument != nullptr ? argument : "");
    if (!runtime->runtime.CompleteCallNative(result)) {
      return Fail(runtime, ENGINE_RESULT_INVALID_STATE,
                  "No Artemis callnative request is pending");
    }
    runtime->error.clear();
    return ENGINE_RESULT_OK;
  }
  if (std::strcmp(operation, "dialog") == 0) {
    const auto values = ParseForm(argument != nullptr ? argument : "");
    int result = 0;
    if (!ParseInt(values, "result", &result)) {
      return Fail(runtime, ENGINE_RESULT_INVALID_ARGUMENT,
                  "Dialog response is missing a numeric result");
    }
    const auto text = values.find("text");
    if (!runtime->runtime.CompleteDialog(
            result, text == values.end() ? std::string() : text->second)) {
      return Fail(runtime, ENGINE_RESULT_INVALID_STATE,
                  "No Artemis dialog request is pending");
    }
    runtime->error.clear();
    return ENGINE_RESULT_OK;
  }
  if (std::strcmp(operation, "purchase") != 0) {
    return Fail(runtime, ENGINE_RESULT_NOT_SUPPORTED,
                "Unsupported Artemis platform response");
  }
  const auto values = ParseForm(argument != nullptr ? argument : "");
  int result = 0;
  int error_response = 0;
  if (!ParseInt(values, "result", &result) ||
      !ParseInt(values, "error_response", &error_response)) {
    return Fail(runtime, ENGINE_RESULT_INVALID_ARGUMENT,
                "Purchase response is missing a numeric result");
  }
  const auto value = [&](const char* name) -> std::string {
    const auto found = values.find(name);
    return found == values.end() ? std::string() : found->second;
  };
  if (!runtime->runtime.CompletePurchase(
          result, value("title"), value("description"), value("price"),
          value("token"), error_response, value("error_message"))) {
    return Fail(runtime, ENGINE_RESULT_INVALID_STATE,
                "No Artemis purchase request is pending");
  }
  runtime->error.clear();
  return ENGINE_RESULT_OK;
}

engine_result_t GetTextInputState(void* opaque, uint32_t* out_state_flags) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || out_state_flags == nullptr) {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  *out_state_flags =
      runtime->runtime.dialog_active() && runtime->runtime.dialog_text_field()
          ? ENGINE_TEXT_INPUT_STATE_ACTIVE
          : ENGINE_TEXT_INPUT_STATE_NONE;
  runtime->error.clear();
  return ENGINE_RESULT_OK;
}

engine_result_t GetGodotPresentationState(void* opaque,
                                          uint32_t* out_state_flags) {
  ProviderRuntime* runtime = Cast(opaque);
  if (runtime == nullptr || out_state_flags == nullptr) {
    return ENGINE_RESULT_INVALID_ARGUMENT;
  }
  *out_state_flags = runtime->godot_presentation_reset_pending
      ? ENGINE_GODOT_PRESENTATION_STATE_RESET_HISTORY
      : ENGINE_GODOT_PRESENTATION_STATE_NONE;
  runtime->error.clear();
  return ENGINE_RESULT_OK;
}

engine_runtime_provider_v1_t g_provider = {
    sizeof(engine_runtime_provider_v1_t),
    ENGINE_RUNTIME_PROVIDER_API_VERSION,
    "artemis",
    "Artemis Engine",
    100,
    nullptr,
    Probe,
    Create,
    Destroy,
    OpenGame,
    Tick,
    Pause,
    Resume,
    SetOption,
    SetSurfaceSize,
    GetFrameDesc,
    ReadFrame,
#if AETHERARTEMIS_GODOT_PRESENTATION
    GetGodotNativeFrameTexture,
#else
    nullptr,
#endif
    nullptr,
    nullptr,
    SendInput,
    GetMenu,
    ActivateMenu,
    nullptr,
    nullptr,
    GetFrameRenderedFlag,
    GetRendererInfo,
    GetMemoryStats,
    GetDebugInfo,
    GetLastError,
    {},
    SubmitPlatformResponse,
    GetTextInputState,
    GetGodotPresentationState,
    {}};

}  // namespace

extern "C" void AetherRegisterArtemisRuntime(void) {
  static std::once_flag once;
  std::call_once(once, [] { (void)engine_register_runtime_provider(&g_provider); });
}
