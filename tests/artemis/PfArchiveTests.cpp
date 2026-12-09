#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "PfArchive.h"
#include "ArtemisVfs.h"
#include "IetParser.h"
#include "Expression.h"
#include "LuaRuntime.h"
#include "ArtemisAudioEngine.h"
#include "ArtemisConfig.h"
#include "ArtemisHttpClient.h"
#include "ArtemisFrameOutput.h"
#include "ArtemisPresentation.h"
#include "ArtemisRenderer.h"
#include "ArtemisRuntime.h"
#include "ImageDecoder.h"
#include "ArtemisScriptEngine.h"
#include "ArtemisStateCodec.h"
#include "ArtemisTextRaster.h"
#include "ArtemisVideoEngine.h"
#include "Sha1.h"
#include "zlib.h"

namespace aetherinternal::artemis::runtime {

class ArtemisRuntimeTestAccessor {
 public:
  static void SetEmoteLayer(ArtemisRuntime* runtime, std::string id,
                            uint64_t handle) {
    runtime->emote_layers_.insert_or_assign(std::move(id), handle);
  }

  static void EnsureEmoteLayer(ArtemisRuntime* runtime,
                               const std::string& id) {
    runtime->renderer_.EnsureEmoteLayer(id);
  }

  static bool CacheModel(ArtemisRuntime* runtime, const std::filesystem::path& path,
                         std::vector<std::string>* files) {
    runtime->SetCachePath(path / "cache");
    return runtime->vfs_.Mount(path, {}, nullptr) &&
           runtime->MaterializeEmoteFiles({"model.psb"}, files, nullptr);
  }

  static void InstallAttachedEmotePlayer(ArtemisRuntime* runtime,
                                         const std::string& id,
                                         uint64_t handle) {
    ArtemisRuntime::EmotePlayerState state;
    state.handle = handle;
    state.layer_id = id;
    state.attached = true;
    runtime->emote_players_.insert_or_assign(handle, std::move(state));
  }

  static bool RestoreLegacyStaleSelection(ArtemisRuntime* runtime,
                                          std::string* error) {
    runtime->script_.BeginScenarioTextWait("input", true);
    runtime->legacy_stale_selection_migration_pending_ = true;
    return runtime->RestoreLegacyStaleSelectionMessage(error);
  }

  static std::string CurrentMessage(const ArtemisRuntime* runtime) {
    return runtime->renderer_.current_message();
  }

  static std::vector<RuntimeTag> MessageScriptBlocks(
      const ArtemisRuntime* runtime, const std::string& id) {
    return runtime->renderer_.message_script_blocks(id);
  }
};

}  // namespace aetherinternal::artemis::runtime

namespace {

using aetherinternal::artemis::storage::ComputeSha1;
using aetherinternal::artemis::storage::ArtemisVfs;
using aetherinternal::artemis::storage::PfArchive;
using aetherinternal::artemis::storage::PfEntryStream;
using aetherinternal::artemis::storage::PfError;
using aetherinternal::artemis::storage::PfSeekOrigin;
using aetherinternal::artemis::storage::PfVersion;
using aetherinternal::artemis::script::IetDocument;
using aetherinternal::artemis::script::IetNodeType;
using aetherinternal::artemis::script::IetParseError;
using aetherinternal::artemis::script::IetParser;
using aetherinternal::artemis::script::ExpressionError;
using aetherinternal::artemis::script::ExpressionEvaluator;
using aetherinternal::artemis::script::EmoteLayerOptions;
using aetherinternal::artemis::script::Value;
using aetherinternal::artemis::script::VariableStore;
using aetherinternal::artemis::script::LuaError;
using aetherinternal::artemis::script::LuaHost;
using aetherinternal::artemis::script::LuaRuntime;
using aetherinternal::artemis::script::PointerPoint;
using aetherinternal::artemis::script::RuntimeTag;
using aetherinternal::artemis::script::ScriptFrameInfo;
using aetherinternal::artemis::script::ArtemisNativeVariant;
using aetherinternal::artemis::runtime::ArtemisCommandSink;
using aetherinternal::artemis::runtime::ArtemisAudioEngine;
using aetherinternal::artemis::runtime::ArtemisConfig;
using aetherinternal::artemis::runtime::ArtemisHttpClient;
using aetherinternal::artemis::runtime::ArtemisHttpResult;
using aetherinternal::artemis::runtime::ArtemisEmoteGpuFrame;
using aetherinternal::artemis::runtime::ArtemisGpuCompositionPlan;
using aetherinternal::artemis::runtime::ArtemisGpuPresentationAlphaMode;
using aetherinternal::artemis::runtime::ArtemisPresentationViewport;
using aetherinternal::artemis::runtime::ArtemisRenderer;
using aetherinternal::artemis::runtime::ArtemisRuntime;
using aetherinternal::artemis::runtime::ArtemisRuntimeTestAccessor;
using aetherinternal::artemis::runtime::ArtemisScriptEngine;
using aetherinternal::artemis::runtime::ArtemisTextRenderer;
using aetherinternal::artemis::runtime::ImageDecoder;
using aetherinternal::artemis::runtime::RgbaImage;
using aetherinternal::artemis::runtime::ArtemisStateCodec;
using aetherinternal::artemis::runtime::ArtemisSavedScriptFrame;
using aetherinternal::artemis::runtime::ArtemisStateSnapshot;
using aetherinternal::artemis::runtime::ArtemisVideoEngine;
using aetherinternal::artemis::runtime::RuntimeInput;
using aetherinternal::artemis::runtime::RuntimeInputType;
using aetherinternal::artemis::runtime::RuntimeUiTarget;
using aetherinternal::artemis::runtime::RuntimeLogger;
using aetherinternal::artemis::runtime::ScriptEngineError;
using aetherinternal::artemis::runtime::ScriptRunState;
using aetherinternal::artemis::runtime::BuildArtemisPresentationFrame;
using aetherinternal::artemis::runtime::ComputeArtemisPresentationViewport;
using aetherinternal::artemis::runtime::MapArtemisSurfaceDeltaToLogical;
using aetherinternal::artemis::runtime::MapArtemisSurfacePointToLogical;
using aetherinternal::artemis::runtime::PrepareArtemisOpaquePresentationFrame;
using aetherinternal::artemis::runtime::SelectArtemisGpuPresentationAlphaMode;
using aetherinternal::artemis::provider::ArtemisFrameOutputMode;
using aetherinternal::artemis::provider::ArtemisFrameOutputModeName;
using aetherinternal::artemis::provider::ParseArtemisFrameOutputMode;
using aetherinternal::artemis::provider::SelectArtemisFrameOutputGeometry;

TEST_CASE("Artemis frame output mode exposes raw source only on request") {
  ArtemisFrameOutputMode mode = ArtemisFrameOutputMode::kSurface;
  REQUIRE(ParseArtemisFrameOutputMode("raw_source", &mode));
  REQUIRE(mode == ArtemisFrameOutputMode::kRawSource);
  REQUIRE(std::string(ArtemisFrameOutputModeName(mode)) == "raw_source");
  const auto raw_geometry = SelectArtemisFrameOutputGeometry(
      mode, 1280u, 720u, 1920u, 1080u);
  REQUIRE(raw_geometry.width == 1280u);
  REQUIRE(raw_geometry.height == 720u);
  REQUIRE(raw_geometry.stride_bytes == 1280u * 4u);

  REQUIRE(ParseArtemisFrameOutputMode("surface", &mode));
  REQUIRE(mode == ArtemisFrameOutputMode::kSurface);
  REQUIRE(std::string(ArtemisFrameOutputModeName(mode)) == "surface");
  const auto surface_geometry = SelectArtemisFrameOutputGeometry(
      mode, 1280u, 720u, 1920u, 1080u);
  REQUIRE(surface_geometry.width == 1920u);
  REQUIRE(surface_geometry.height == 1080u);
  REQUIRE(surface_geometry.stride_bytes == 1920u * 4u);

  REQUIRE_FALSE(ParseArtemisFrameOutputMode("upscaled_surface", &mode));
  REQUIRE_FALSE(ParseArtemisFrameOutputMode("", nullptr));
}

TEST_CASE("Artemis config uses the package platform when host section is absent") {
  ArtemisConfig config;
  std::string error;
  REQUIRE(ArtemisConfig::Parse(R"INI(
    [ANDROID]
    WIDTH=1024
    HEIGHT=768
    SIDECUT=0
    BOOT=system/first.iet
  )INI",
                               "WINDOWS", &config, &error));
  REQUIRE(error.empty());
  REQUIRE(config.width == 1024u);
  REQUIRE(config.height == 768u);
  REQUIRE_FALSE(config.sidecut);
  REQUIRE(config.boot == "system/first.iet");
}

TEST_CASE("Artemis presentation keeps logical coordinates on a larger surface") {
  const ArtemisPresentationViewport viewport =
      ComputeArtemisPresentationViewport(1280, 720, 1920, 1080);
  REQUIRE(viewport.left == 0u);
  REQUIRE(viewport.top == 0u);
  REQUIRE(viewport.width == 1920u);
  REQUIRE(viewport.height == 1080u);

  double x = 1275.0;
  double y = 495.0;
  MapArtemisSurfacePointToLogical(viewport, 1280, 720, &x, &y);
  REQUIRE(x == Catch::Approx(850.0));
  REQUIRE(y == Catch::Approx(330.0));

  double delta_x = 15.0;
  double delta_y = -9.0;
  MapArtemisSurfaceDeltaToLogical(viewport, 1280, 720, &delta_x, &delta_y);
  REQUIRE(delta_x == Catch::Approx(10.0));
  REQUIRE(delta_y == Catch::Approx(-6.0));
}

TEST_CASE("Artemis presentation letterboxes into the requested frame") {
  const ArtemisPresentationViewport viewport =
      ComputeArtemisPresentationViewport(2, 1, 4, 4);
  REQUIRE(viewport.left == 0u);
  REQUIRE(viewport.top == 1u);
  REQUIRE(viewport.width == 4u);
  REQUIRE(viewport.height == 2u);

  const std::vector<uint8_t> logical = {
      255u, 0u, 0u, 255u, 0u, 0u, 255u, 255u};
  std::vector<uint8_t> surface;
  REQUIRE(BuildArtemisPresentationFrame(logical, 2, 1, 4, 4, &surface));
  REQUIRE(surface.size() == 4u * 4u * 4u);
  for (uint32_t x = 0; x < 4u; ++x) {
    const size_t top = static_cast<size_t>(x) * 4u;
    const size_t bottom = (12u + x) * 4u;
    REQUIRE(surface[top] == 0u);
    REQUIRE(surface[top + 1u] == 0u);
    REQUIRE(surface[top + 2u] == 0u);
    REQUIRE(surface[top + 3u] == 255u);
    REQUIRE(surface[bottom] == 0u);
    REQUIRE(surface[bottom + 1u] == 0u);
    REQUIRE(surface[bottom + 2u] == 0u);
    REQUIRE(surface[bottom + 3u] == 255u);
  }
  REQUIRE(surface[(4u + 0u) * 4u] == 255u);
  REQUIRE(surface[(4u + 3u) * 4u + 2u] == 255u);
}

TEST_CASE("Artemis GPU presentation makes empty handoff frames opaque") {
  const std::vector<uint8_t> transparent = {
      12u, 34u, 56u, 0u, 78u, 90u, 123u, 127u};
  std::vector<uint8_t> scratch;
  const std::vector<uint8_t>& opaque =
      PrepareArtemisOpaquePresentationFrame(transparent, &scratch);
  REQUIRE(&opaque == &scratch);
  REQUIRE(opaque == std::vector<uint8_t>{
                        12u, 34u, 56u, 255u,
                        78u, 90u, 123u, 255u});

  const std::vector<uint8_t> already_opaque = {
      1u, 2u, 3u, 255u, 4u, 5u, 6u, 255u};
  const std::vector<uint8_t>& reused =
      PrepareArtemisOpaquePresentationFrame(already_opaque, &scratch);
  REQUIRE(&reused == &already_opaque);
}

TEST_CASE("Artemis GPU presentation accumulates alpha on transparent targets") {
  REQUIRE(SelectArtemisGpuPresentationAlphaMode(0x00000000u) ==
          ArtemisGpuPresentationAlphaMode::kAccumulateDestination);
  REQUIRE(SelectArtemisGpuPresentationAlphaMode(0x7f000000u) ==
          ArtemisGpuPresentationAlphaMode::kAccumulateDestination);
  REQUIRE(SelectArtemisGpuPresentationAlphaMode(0xff000000u) ==
          ArtemisGpuPresentationAlphaMode::kPreserveDestination);
}

struct PlatformCaptureLogger final : RuntimeLogger {
  bool available = true;
  std::vector<std::pair<std::string, std::string>> requests;

  void Log(int, const std::string&, const std::string&) override {}

  bool PlatformRequest(const std::string& operation,
                       const std::string& argument) override {
    requests.emplace_back(operation, argument);
    return available;
  }
};

void AppendLe32(std::vector<uint8_t>* output, uint32_t value) {
  output->push_back(static_cast<uint8_t>(value));
  output->push_back(static_cast<uint8_t>(value >> 8u));
  output->push_back(static_cast<uint8_t>(value >> 16u));
  output->push_back(static_cast<uint8_t>(value >> 24u));
}

void AppendLe16(std::vector<uint8_t>* output, uint16_t value) {
  output->push_back(static_cast<uint8_t>(value));
  output->push_back(static_cast<uint8_t>(value >> 8u));
}

void AppendBe16(std::vector<uint8_t>* output, uint16_t value) {
  output->push_back(static_cast<uint8_t>(value >> 8u));
  output->push_back(static_cast<uint8_t>(value));
}

void AppendBe32(std::vector<uint8_t>* output, uint32_t value) {
  output->push_back(static_cast<uint8_t>(value >> 24u));
  output->push_back(static_cast<uint8_t>(value >> 16u));
  output->push_back(static_cast<uint8_t>(value >> 8u));
  output->push_back(static_cast<uint8_t>(value));
}

void AppendLeFloat(std::vector<uint8_t>* output, float value) {
  static_assert(sizeof(value) == sizeof(uint32_t));
  uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  AppendLe32(output, bits);
}

std::string Hex(const std::array<uint8_t, 20>& value) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string result;
  result.reserve(value.size() * 2u);
  for (const uint8_t byte : value) {
    result.push_back(kHex[byte >> 4u]);
    result.push_back(kHex[byte & 0x0fu]);
  }
  return result;
}

struct TemporaryArchive {
  std::filesystem::path path;
  ~TemporaryArchive() {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
  }
};

TemporaryArchive WriteArchive(
    bool pf8,
    const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files) {
  std::vector<uint8_t> index;
  AppendLe32(&index, static_cast<uint32_t>(files.size()));
  size_t index_size = 4;
  for (const auto& file : files) index_size += 4u + file.first.size() + 12u;
  uint32_t offset = static_cast<uint32_t>(7u + index_size);
  for (const auto& file : files) {
    AppendLe32(&index, static_cast<uint32_t>(file.first.size()));
    index.insert(index.end(), file.first.begin(), file.first.end());
    AppendLe32(&index, 0);
    AppendLe32(&index, offset);
    AppendLe32(&index, static_cast<uint32_t>(file.second.size()));
    offset += static_cast<uint32_t>(file.second.size());
  }
  const auto key = ComputeSha1(index.data(), index.size());

  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryArchive temporary{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-pf-" + std::to_string(unique) + ".pfs")};
  std::ofstream output(temporary.path, std::ios::binary);
  output.write(pf8 ? "pf8" : "pf6", 3);
  const uint32_t stored_index_size = static_cast<uint32_t>(index.size());
  const uint8_t size_bytes[] = {
      static_cast<uint8_t>(stored_index_size),
      static_cast<uint8_t>(stored_index_size >> 8u),
      static_cast<uint8_t>(stored_index_size >> 16u),
      static_cast<uint8_t>(stored_index_size >> 24u)};
  output.write(reinterpret_cast<const char*>(size_bytes), sizeof(size_bytes));
  output.write(reinterpret_cast<const char*>(index.data()), index.size());
  for (const auto& file : files) {
    std::vector<uint8_t> payload = file.second;
    const std::string extension =
        std::filesystem::path(file.first).extension().string();
    const bool encrypted = pf8 && extension != ".mp4" && extension != ".flv";
    if (encrypted) {
      for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= key[i % key.size()];
    }
    output.write(reinterpret_cast<const char*>(payload.data()), payload.size());
  }
  output.close();
  return temporary;
}

TemporaryArchive WriteWrappedOffsetArchive() {
  const std::array<std::string, 4> names = {
      "edge.bin", "wrapped.bin", "continued.bin", "low-run.bin"};
  size_t index_size = 4;
  for (const std::string& name : names) index_size += 4u + name.size() + 12u;
  const uint32_t index_end = static_cast<uint32_t>(7u + index_size);

  std::vector<uint8_t> index;
  AppendLe32(&index, static_cast<uint32_t>(names.size()));
  const std::array<uint32_t, 4> offsets = {
      0xfffffffcu, 0u, 4u, index_end};
  for (size_t i = 0; i < names.size(); ++i) {
    AppendLe32(&index, static_cast<uint32_t>(names[i].size()));
    index.insert(index.end(), names[i].begin(), names[i].end());
    AppendLe32(&index, 0);
    AppendLe32(&index, offsets[i]);
    AppendLe32(&index, 4);
  }

  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryArchive temporary{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-pf-wrapped-" + std::to_string(unique) + ".pfs")};
  std::ofstream output(temporary.path, std::ios::binary);
  output.write("pf6", 3);
  const uint32_t stored_index_size = static_cast<uint32_t>(index.size());
  const uint8_t size_bytes[] = {
      static_cast<uint8_t>(stored_index_size),
      static_cast<uint8_t>(stored_index_size >> 8u),
      static_cast<uint8_t>(stored_index_size >> 16u),
      static_cast<uint8_t>(stored_index_size >> 24u)};
  output.write(reinterpret_cast<const char*>(size_bytes), sizeof(size_bytes));
  output.write(reinterpret_cast<const char*>(index.data()), index.size());
  output.write("LOW!", 4);
  output.seekp(static_cast<std::streamoff>((uint64_t{1} << 32u) - 4u));
  output.write("EDGE", 4);
  output.write("WRAP", 4);
  output.write("HIGH", 4);
  // Keep both the low and high candidates for low-run.bin in range. Its
  // index entry starts a new payload run, so the parser must select LOW!.
  output.seekp(static_cast<std::streamoff>((uint64_t{1} << 32u) + index_end));
  output.write("FAKE", 4);
  output.close();
  return temporary;
}

class TestLuaHost final : public LuaHost {
 public:
  Value GetVariable(const std::string& name) const override {
    const auto found = variables.find(name);
    return found != variables.end() ? found->second : Value(int64_t{0});
  }

  bool DispatchTag(const RuntimeTag& tag, bool enqueue,
                   std::string* error) override {
    (void)error;
    tags.push_back(tag);
    queued.push_back(enqueue);
    if (tag.name == "var") {
      const auto name = tag.attributes.find("name");
      const auto data = tag.attributes.find("data");
      if (name != tag.attributes.end() && data != tag.attributes.end()) {
        variables[name->second.ToString()] = data->second;
      }
    }
    return true;
  }

  void DebugLog(int level, const std::string& message) override {
    debug_level = level;
    debug_message = message;
  }

  bool ReadFile(const std::string& path, std::string* contents) const override {
    const auto found = files.find(path);
    if (found == files.end()) return false;
    *contents = found->second;
    return true;
  }

  bool FileExists(const std::string& path) const override {
    return files.find(path) != files.end();
  }

  uint64_t NowMilliseconds() const override { return now_value; }
  uint64_t RealtimeMilliseconds() const override {
    if (realtime_step == 0) return NowMilliseconds();
    const uint64_t value = realtime_value;
    realtime_value += realtime_step;
    return value;
  }
  uint64_t RandomValue() override { return 42; }

  PointerPoint MousePoint() const override { return mouse_point; }
  std::vector<PointerPoint> TouchPoints() const override {
    return touch_points;
  }
  std::vector<ScriptFrameInfo> GetScriptStack() const override {
    return script_frames;
  }
  std::unordered_map<std::string, Value> ScriptWaitReasons() const override {
    return wait_reasons;
  }
  bool SetScriptStack(const ScriptFrameInfo& frame) override {
    assigned_script_frame = frame;
    ++set_script_stack_calls;
    return true;
  }
  std::optional<RuntimeTag> GetScriptBlock(
      const ScriptFrameInfo& query) const override {
    const auto file = query.fields.find("file");
    const auto index = query.fields.find("index");
    if (file == query.fields.end() || index == query.fields.end() ||
        file->second.ToString() != "system/test.iet" ||
        index->second.ToNumber() != 2) {
      return std::nullopt;
    }
    return script_block;
  }

  bool OverrideKey(std::optional<int64_t> key,
                   std::optional<int64_t> status) override {
    override_key = key;
    override_status = status;
    ++override_calls;
    return !key.has_value() || (*key >= 0 && *key < 320);
  }

  bool EngineOperation(const std::string& operation,
                       const std::vector<Value>& arguments, Value* result,
                       std::string* error) override {
    (void)error;
    engine_operations.push_back(operation);
    engine_arguments.push_back(arguments);
    if (operation == "isLoadingSurface" && result != nullptr) {
      *result = Value(true);
    } else if (operation == "convertEncoding" && result != nullptr) {
      *result = Value("converted:" +
                      (arguments.size() > 2u ? arguments[2].ToString()
                                             : std::string()));
    }
    return true;
  }

  std::optional<uint64_t> CreateEmoteLayer(
      const EmoteLayerOptions& options, std::string* error) override {
    if (error != nullptr) error->clear();
    emote_options = options;
    return 7;
  }

  std::optional<uint64_t> GetEmoteLayer(
      const std::string& id, bool next, std::string* error) override {
    if (error != nullptr) error->clear();
    emote_get_id = id;
    emote_get_next = next;
    return id == "hero" ? std::optional<uint64_t>(7) : std::nullopt;
  }

  std::optional<uint64_t> CloneEmotePlayer(
      uint64_t handle, std::string* error) override {
    if (error != nullptr) error->clear();
    emote_clone_source = handle;
    return 8;
  }

  bool AssignEmoteState(uint64_t destination, uint64_t source,
                        std::string* error) override {
    if (error != nullptr) error->clear();
    emote_assignment = {destination, source};
    return true;
  }

  bool InvokeEmotePlayer(const std::string& method, uint64_t handle,
                         const std::vector<Value>& arguments,
                         std::vector<Value>* results,
                         std::string* error) override {
    if (error != nullptr) error->clear();
    emote_invocations.emplace_back(method, arguments);
    emote_invoke_handle = handle;
    if (results != nullptr) {
      results->clear();
      if (method == "getCoord") {
        results->push_back(Value(12.5));
        results->push_back(Value(34.5));
      } else if (method == "getState") {
        results->push_back(Value(1.25));
      } else if (method == "refCount") {
        results->push_back(Value(int64_t{1}));
      }
    }
    return true;
  }

  std::string GetEmoteVersion() const override {
    return "3.9.8\n2022/12/28-13:02:35";
  }

  mutable std::unordered_map<std::string, Value> variables;
  std::unordered_map<std::string, std::string> files;
  std::vector<RuntimeTag> tags;
  std::vector<bool> queued;
  int debug_level = 0;
  std::string debug_message;
  std::optional<int64_t> override_key;
  std::optional<int64_t> override_status;
  int override_calls = 0;
  uint64_t now_value = 123456;
  mutable uint64_t realtime_value = 123456;
  uint64_t realtime_step = 0;
  PointerPoint mouse_point;
  std::vector<PointerPoint> touch_points;
  std::unordered_map<std::string, Value> wait_reasons;
  std::vector<ScriptFrameInfo> script_frames;
  ScriptFrameInfo assigned_script_frame;
  size_t set_script_stack_calls = 0;
  std::optional<RuntimeTag> script_block;
  std::vector<std::string> engine_operations;
  std::vector<std::vector<Value>> engine_arguments;
  EmoteLayerOptions emote_options;
  std::string emote_get_id;
  bool emote_get_next = false;
  uint64_t emote_clone_source = 0;
  std::pair<uint64_t, uint64_t> emote_assignment{};
  uint64_t emote_invoke_handle = 0;
  std::vector<std::pair<std::string, std::vector<Value>>> emote_invocations;
};

struct TemporaryGame {
  std::filesystem::path path;
  ~TemporaryGame() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};

void WriteTextFile(const std::filesystem::path& path, const std::string& text) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary);
  output.write(text.data(), static_cast<std::streamsize>(text.size()));
}

void WriteBinaryFile(const std::filesystem::path& path,
                     const std::vector<uint8_t>& bytes) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary);
  output.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
}

class RecordingCommandSink final : public ArtemisCommandSink {
 public:
  bool Execute(const RuntimeTag& tag, VariableStore* variables,
               std::string* error) override {
    (void)variables;
    (void)error;
    commands.push_back(tag);
    return true;
  }
  std::vector<RuntimeTag> commands;
};

}  // namespace

TEST_CASE("SHA-1 implementation matches standard vectors") {
  REQUIRE(Hex(ComputeSha1("", 0)) ==
          "da39a3ee5e6b4b0d3255bfef95601890afd80709");
  REQUIRE(Hex(ComputeSha1("abc", 3)) ==
          "a9993e364706816aba3e25717850c26c9cd0d89d");
}

TEST_CASE("Artemis package fallback preserves the requested runtime OS") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-package-platform-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [ANDROID]
    WIDTH=1024
    HEIGHT=768
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet",
                "[var name=\"t.os\" system=\"os\"]\n[stop]\n");

  ArtemisRuntime runtime;
  runtime.SetWritablePath(game.path / "writable");
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.width() == 1024u);
  REQUIRE(runtime.height() == 768u);
  REQUIRE(runtime.debug_variable("t.os") == "windows");
  REQUIRE(runtime.debug_variable("s.windowsversion") == "10");
  REQUIRE(runtime.debug_variable("s.bgmvol") == "1000");
  REQUIRE(runtime.debug_variable("s.sevol") == "1000");
  REQUIRE(runtime.debug_variable("s.videovol") == "1000");
}

TEST_CASE("Artemis fixed engine versions match each native library") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-fixed-versions-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=1280
    HEIGHT=720
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", "[stop]\n");

  struct ExpectedVersion {
    ArtemisNativeVariant variant;
    int64_t engine;
    int64_t savedata;
    const char* build_date;
  };
  const std::array<ExpectedVersion, 3> expected{{
      {ArtemisNativeVariant::kMain, 3049, 1003,
       "Mon May 9 04:37:45 2022"},
      {ArtemisNativeVariant::kCompatible, 2762, 1002,
       "Tue Jun 2 12:16:44 2020"},
      {ArtemisNativeVariant::kCompatibleV2, 3201, 1003,
       "Sun Apr 14 04:07:55 2024"},
  }};
  for (const ExpectedVersion& item : expected) {
    ArtemisVfs vfs;
    PfError storage_error;
    REQUIRE(vfs.Mount(game.path, {}, &storage_error));
    RecordingCommandSink sink;
    ArtemisScriptEngine engine(&vfs, &sink);
    engine.SetNativeVariant(item.variant);
    ScriptEngineError script_error;
    REQUIRE(engine.Boot("WINDOWS", &script_error));
    REQUIRE(engine.variables().Get("s.engineversion").ToNumber() ==
            item.engine);
    REQUIRE(engine.variables().Get("s.minimumsupportversion").ToNumber() ==
            1103);
    REQUIRE(engine.variables().Get("s.savedataversion").ToNumber() ==
            item.savedata);
    REQUIRE(engine.variables().Get("s.builddate").ToString() ==
            item.build_date);
  }
}

TEST_CASE("Artemis writes saves into each game directory") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame fixture{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-isolated-saves-" + std::to_string(unique))};
  const auto writable = fixture.path / "writable";
  const auto write_game = [&](const std::filesystem::path& root,
                              const std::string& marker,
                              const std::string& save_path) {
    WriteTextFile(root / "system.ini", std::string(R"INI(
      [ANDROID]
      WIDTH=320
      HEIGHT=180
      BOOT=system/first.iet
    )INI") + save_path);
    WriteTextFile(root / "system/first.iet",
                  "[if estimate=\"$g.marker == 0\"]\n"
                  "[var name=\"g.marker\" data=\"" +
                      marker +
                      "\"]\n"
                      "[reset]\n"
                      "[/if]\n"
                      "[stop]\n");
  };
  const auto first_root = fixture.path / "first";
  const auto second_root = fixture.path / "second";
  const auto third_root = fixture.path / "third";
  const auto fourth_root = fixture.path / "fourth";
  write_game(first_root, "first", "SAVEPATH=SaveData/\n");
  write_game(second_root, "second", "SAVEPATH=savedata\n");
  write_game(third_root, "third", "");
  write_game(fourth_root, "fourth", "SAVEPATH=Publisher/Title\n");

  const std::string first_identity =
      std::filesystem::weakly_canonical(first_root).generic_u8string();
  const auto first_digest =
      ComputeSha1(first_identity.data(), first_identity.size());
  const auto first_legacy_root =
      writable / ".artemis-games" / Hex(first_digest).substr(0, 20);
  WriteTextFile(first_legacy_root / "SaveData/legacy.dat", "legacy-save");
  WriteTextFile(first_legacy_root / "SaveData/keep.dat", "legacy-version");
  WriteTextFile(first_root / "SaveData/keep.dat", "game-version");
  WriteTextFile(third_root / "savedata/legacy-default.dat",
                "previous-game-directory-layout");

  const auto open_marker = [&](const std::filesystem::path& root) {
    ArtemisRuntime runtime;
    runtime.SetWritablePath(writable);
    runtime.SetSaveInGameDirectory(true);
    REQUIRE(runtime.Open(root));
    return runtime.debug_variable("g.marker");
  };
  REQUIRE(open_marker(first_root) == "first");
  REQUIRE(open_marker(second_root) == "second");
  REQUIRE(open_marker(third_root) == "third");
  REQUIRE(open_marker(fourth_root) == "fourth");
  REQUIRE(open_marker(first_root) == "first");
  REQUIRE(std::filesystem::exists(first_root / "SaveData/saveg.dat"));
  REQUIRE(std::filesystem::exists(first_root / "SaveData/system.dat"));
  REQUIRE(std::filesystem::exists(second_root / "savedata/saveg.dat"));
  REQUIRE(std::filesystem::exists(second_root / "savedata/system.dat"));
  REQUIRE(std::filesystem::exists(third_root / "saveg.dat"));
  REQUIRE(std::filesystem::exists(third_root / "system.dat"));
  REQUIRE(std::filesystem::exists(
      fourth_root / "Publisher/Title/saveg.dat"));
  REQUIRE(std::filesystem::exists(
      fourth_root / "Publisher/Title/system.dat"));
  REQUIRE_FALSE(std::filesystem::exists(
      writable / "savedata/saveg.dat"));
  const auto require_native_sidecar =
      [](const std::filesystem::path& path, char type,
         const std::string& marker) {
        std::ifstream input(path, std::ios::binary);
        const std::vector<uint8_t> bytes{
            std::istreambuf_iterator<char>(input),
            std::istreambuf_iterator<char>()};
        REQUIRE(bytes.size() > 12u);
        REQUIRE(std::string(bytes.begin(), bytes.begin() + 3u) == "BOW");
        REQUIRE(bytes[3] == static_cast<uint8_t>(type));
        ArtemisStateSnapshot decoded;
        std::string error;
        const bool decoded_ok = ArtemisStateCodec::Decode(
            bytes.data(), bytes.size(), &decoded, &error);
        INFO(error);
        REQUIRE(decoded_ok);
        if (type == 'G') {
          REQUIRE(decoded.persistent_variables.at("g.marker").ToString() ==
                  marker);
        }
      };
  require_native_sidecar(first_root / "SaveData/saveg.dat", 'G', "first");
  require_native_sidecar(first_root / "SaveData/system.dat", 'X', "");
  require_native_sidecar(third_root / "saveg.dat", 'G', "third");
  std::ifstream migrated(first_root / "SaveData/legacy.dat",
                         std::ios::binary);
  REQUIRE(std::string(std::istreambuf_iterator<char>(migrated),
                      std::istreambuf_iterator<char>()) == "legacy-save");
  std::ifstream preserved(first_root / "SaveData/keep.dat",
                          std::ios::binary);
  REQUIRE(std::string(std::istreambuf_iterator<char>(preserved),
                      std::istreambuf_iterator<char>()) == "game-version");
  REQUIRE(std::filesystem::exists(
      first_legacy_root / "SaveData/legacy.dat"));
  std::ifstream flattened(third_root / "legacy-default.dat",
                          std::ios::binary);
  REQUIRE(std::string(std::istreambuf_iterator<char>(flattened),
                      std::istreambuf_iterator<char>()) ==
          "previous-game-directory-layout");
  REQUIRE(std::filesystem::exists(
      third_root / "savedata/legacy-default.dat"));
}

TEST_CASE("Artemis uses native saveg and system variable sidecars") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-native-sidecars-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=180
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="g.roundtrip" data="updated"]
    [save]
    [stop]
  )IET");

  VariableStore::Frame globals;
  globals.emplace("g.unlock", Value("all-cg"));
  globals.emplace("s.must_not_enter_bowg", Value("filtered"));
  VariableStore::Frame systems;
  systems.emplace("s.custom", Value("preserved"));
  systems.emplace("s.screenwidth", Value(int64_t{999}));
  systems.emplace("g.must_not_enter_bowx", Value("filtered"));
  std::vector<uint8_t> saveg;
  std::vector<uint8_t> system;
  std::string codec_error;
  REQUIRE(ArtemisStateCodec::EncodeNativeVariables(
      globals, static_cast<uint8_t>('G'), 1003u, &saveg, &codec_error));
  REQUIRE(ArtemisStateCodec::EncodeNativeVariables(
      systems, static_cast<uint8_t>('X'), 1003u, &system, &codec_error));
  WriteBinaryFile(game.path / "saveg.dat", saveg);
  WriteBinaryFile(game.path / "system.dat", system);

  ArtemisRuntime runtime;
  runtime.SetWritablePath(game.path / "app-data");
  runtime.SetSaveInGameDirectory(true);
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.debug_variable("g.unlock") == "all-cg");
  REQUIRE(runtime.debug_variable("g.roundtrip") == "updated");
  REQUIRE(runtime.debug_variable("s.custom") == "preserved");
  REQUIRE(runtime.debug_variable("s.screenwidth") == "320");
  REQUIRE(runtime.debug_variable("s.must_not_enter_bowg") == "0");
  REQUIRE(runtime.debug_variable("g.must_not_enter_bowx") == "0");
  REQUIRE(std::filesystem::path(runtime.debug_variable("s.savepath")) ==
          std::filesystem::weakly_canonical(game.path));

  const auto read_sidecar = [](const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(input),
                                std::istreambuf_iterator<char>());
  };
  const auto little_u32 = [](const std::vector<uint8_t>& bytes,
                             size_t offset) {
    return static_cast<uint32_t>(bytes[offset]) |
           static_cast<uint32_t>(bytes[offset + 1u]) << 8u |
           static_cast<uint32_t>(bytes[offset + 2u]) << 16u |
           static_cast<uint32_t>(bytes[offset + 3u]) << 24u;
  };
  saveg = read_sidecar(game.path / "saveg.dat");
  system = read_sidecar(game.path / "system.dat");
  REQUIRE(saveg.size() > 12u);
  REQUIRE(system.size() > 12u);
  REQUIRE(saveg[3] == static_cast<uint8_t>('G'));
  REQUIRE(system[3] == static_cast<uint8_t>('X'));
  REQUIRE(little_u32(saveg, 4u) == 1003u);
  REQUIRE(little_u32(system, 4u) == 1003u);

  ArtemisStateSnapshot decoded;
  const bool decoded_ok = ArtemisStateCodec::Decode(
      saveg.data(), saveg.size(), &decoded, &codec_error);
  INFO(codec_error);
  REQUIRE(decoded_ok);
  REQUIRE(decoded.persistent_variables.at("g.unlock").ToString() ==
          "all-cg");
  REQUIRE(decoded.persistent_variables.at("g.roundtrip").ToString() ==
          "updated");
  REQUIRE(decoded.persistent_variables.find("s.must_not_enter_bowg") ==
          decoded.persistent_variables.end());
  REQUIRE(ArtemisStateCodec::Decode(system.data(), system.size(), &decoded,
                                    &codec_error));
  REQUIRE(decoded.persistent_variables.at("s.custom").ToString() ==
          "preserved");
  REQUIRE(decoded.persistent_variables.at("s.screenwidth").ToString() ==
          "320");
  REQUIRE(decoded.persistent_variables.find("g.must_not_enter_bowx") ==
          decoded.persistent_variables.end());

  std::vector<uint8_t> compatible;
  REQUIRE(ArtemisStateCodec::EncodeNativeVariables(
      globals, static_cast<uint8_t>('G'), 1002u, &compatible,
      &codec_error));
  REQUIRE(little_u32(compatible, 4u) == 1002u);
  REQUIRE(ArtemisStateCodec::Decode(
      compatible.data(), compatible.size(), &decoded, &codec_error));
  REQUIRE(decoded.persistent_variables.at("g.unlock").ToString() ==
          "all-cg");
}


TEST_CASE("Artemis publishes the final state of a native script batch") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-script-batch-frame-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [wait time="1"]
    [lyc id="flash" color="ffffffff" width="2" height="1"]
    [flip]
    [lyprop id="flash" alpha="0"]
    [wait time="1000"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForTime);
  REQUIRE(runtime.Tick(2));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForTime);
  REQUIRE(runtime.frame().size() == 8u);
  // Native CommandFlip only evolves the stage. The host sees the batch after
  // the following commands have run, rather than the intermediate white
  // frame produced at the flip command.
  REQUIRE(std::all_of(runtime.frame().begin(), runtime.frame().end(),
                      [](uint8_t channel) { return channel == 0u; }));
}

TEST_CASE("Artemis hides zero-wait title setup until its tween starts") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-zero-wait-tween-frame-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=1
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="hero" color="ffff0000" width="1" height="1"]
    [wait time="0"]
    [lytween id="hero" param="alpha" from="0" to="255" time="100"]
    [trans type="1" time="100"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  // The zero wait precedes the title tween, so the writable full-opacity
  // layer must not leak into the host frame while the script is paused.
  REQUIRE(std::all_of(runtime.frame().begin(), runtime.frame().end(),
                      [](uint8_t channel) { return channel == 0u; }));
  REQUIRE(runtime.Tick(1));
  REQUIRE(std::all_of(runtime.frame().begin(), runtime.frame().end(),
                      [](uint8_t channel) { return channel == 0u; }));
  REQUIRE(runtime.Tick(100));
  REQUIRE(runtime.frame()[0] == 255u);
  REQUIRE(runtime.frame()[1] == 0u);
  REQUIRE(runtime.frame()[2] == 0u);
  REQUIRE(runtime.frame()[3] == 255u);
}

TEST_CASE("PF6 exposes case-insensitive slash-normalized random access") {
  const std::vector<uint8_t> payload = {'a', 'b', 'c', 'd', 'e', 'f'};
  auto temporary = WriteArchive(false, {{"System\\First.IET", payload}});
  PfError error;
  auto archive = PfArchive::Open(temporary.path, {}, &error);
  REQUIRE(archive != nullptr);
  REQUIRE(archive->version() == PfVersion::kPf6);
  auto stream = archive->OpenFile("system/first.iet", &error);
  REQUIRE(stream != nullptr);
  REQUIRE(stream->Seek(2, PfSeekOrigin::kBegin, &error));
  std::array<uint8_t, 3> chunk{};
  size_t bytes_read = 0;
  REQUIRE(stream->Read(chunk.data(), chunk.size(), &bytes_read, &error));
  REQUIRE(bytes_read == 3);
  REQUIRE(chunk == std::array<uint8_t, 3>{'c', 'd', 'e'});
}

TEST_CASE("Artemis PF6 packages resolve a root-level BOOT script") {
  const std::vector<uint8_t> config_source = {
      '[', 'W', 'I', 'N', 'D', 'O', 'W', 'S', ']', '\n',
      'B', 'O', 'O', 'T', '=', 'm', 'a', 'i', 'n', '.', 'i', 'e', 't', '\n'};
  auto temporary = WriteArchive(
      false, {{"system.ini", config_source},
              {"main.iet", {'[', 's', 't', 'o', 'p', ']'}}});
  PfError error;
  ArtemisVfs vfs;
  REQUIRE(vfs.Mount(temporary.path.parent_path(), {}, &error));
  std::vector<uint8_t> mounted_config;
  REQUIRE(vfs.ReadAll("system.ini", &mounted_config, &error));
  ArtemisConfig config;
  std::string config_error;
  REQUIRE(ArtemisConfig::Parse(
      std::string(mounted_config.begin(), mounted_config.end()), "WINDOWS",
      &config, &config_error));
  REQUIRE(config.boot == "main.iet");
  REQUIRE(vfs.Exists(config.boot));
  REQUIRE_FALSE(vfs.Exists("system/first.iet"));
}

TEST_CASE("Artemis overlays verbatim EVB files on split PF archives") {
  TemporaryGame game{std::filesystem::temp_directory_path() /
      ("artemis-evb-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))};
  std::filesystem::create_directories(game.path);
  auto base = WriteArchive(false, {{"system.ini", {'b'}}});
  auto update = WriteArchive(false, {{"system.ini", {'u'}}, {"system/first.iet", {'s'}}});
  REQUIRE(std::filesystem::copy_file(base.path, game.path / "root.pfs"));
  REQUIRE(std::filesystem::copy_file(update.path, game.path / "root.pfs.000"));
  std::vector<uint8_t> pack(252);
  auto put = [&](size_t at, uint32_t v) {
    for (unsigned i = 0; i != 4; ++i) pack.at(at + i) = uint8_t(v >> (8 * i));
  };
  auto name = [&](size_t at, const char* s) {
    for (; *s; ++s, at += 2) pack.at(at) = uint8_t(*s);
  };
  put(0, 0x425645); put(4, 64); put(24, 64); put(32, 188); put(64, 183);
  put(83, 1); put(87, 1); put(91, 1); name(95, "%DEFAULT FOLDER%"); pack[129] = 3;
  put(159, 2); put(163, 2); name(171, "system.ini"); pack[193] = 2;
  put(196, 1); put(243, 1); pack.back() = 't';
  auto file = game.path / "translation.XP3";
  ArtemisVfs vfs;
  SECTION("directory and file selection preserve patch priority") {
    WriteBinaryFile(file, pack);
    for (const auto& selected : {file, game.path}) {
      REQUIRE(vfs.Mount(selected));
      REQUIRE(vfs.Exists("system/first.iet"));
      std::vector<uint8_t> data;
      REQUIRE(vfs.ReadAll("System.INI", &data));
      REQUIRE(data == std::vector<uint8_t>{'t'});
    }
  }
  SECTION("unsupported compression is rejected") {
    put(196, 9); WriteBinaryFile(file, pack); REQUIRE_FALSE(vfs.Mount(game.path));
  }
  SECTION("component paths cannot traverse directories") {
    pack[171] = '/'; WriteBinaryFile(file, pack); REQUIRE_FALSE(vfs.Mount(game.path));
  }
  SECTION("payload cannot extend into bytes after the package") {
    put(196, 2); put(243, 2); pack.push_back(0);
    WriteBinaryFile(file, pack); REQUIRE_FALSE(vfs.Mount(game.path));
  }
}

TEST_CASE("Artemis VFS ignores non-PF files with archive-like names") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-non-pf-sidecar-" + std::to_string(unique))};
  WriteBinaryFile(game.path / "root.pfs.001",
                  {'E', 'V', 'B', 0, 0, 0, 0, 0});

  auto archive = WriteArchive(
      false,
      {{"system.ini",
        {'[', 'A', 'N', 'D', 'R', 'O', 'I', 'D', ']', '\n'}},
       {"system/first.iet", {'[', 's', 't', 'o', 'p', ']'}}});
  REQUIRE(std::filesystem::copy_file(archive.path, game.path / "root.pfs"));

  ArtemisVfs vfs;
  PfError error;
  const bool mounted = vfs.Mount(game.path, {}, &error);
  INFO(error.message);
  REQUIRE(mounted);
  REQUIRE(vfs.archives().size() == 1u);
  REQUIRE(vfs.Exists("system.ini"));
  REQUIRE(vfs.Exists("system/first.iet"));
}

TEST_CASE("Artemis VFS exposes expanded magic paths for archive enumeration") {
  ArtemisVfs vfs;
  vfs.SetMagicPath("fg", "_data/fgimage");

  std::string resolved;
  REQUIRE(vfs.ResolvePath(":fg/ele_a0/model.model3.json", &resolved));
  REQUIRE(resolved == "_data/fgimage/ele_a0/model.model3.json");
  REQUIRE(vfs.ResolvePath("system/first.iet", &resolved));
  REQUIRE(resolved == "system/first.iet");

  vfs.SetMagicPath("fg", "");
  REQUIRE_FALSE(vfs.ResolvePath(":fg/ele_a0/model.model3.json", &resolved));
}

TEST_CASE("PF6 expands wrapped 32-bit offsets in archives larger than 4 GiB") {
  auto temporary = WriteWrappedOffsetArchive();
  PfError error;
  auto archive = PfArchive::Open(temporary.path, {}, &error);
  INFO(error.message);
  REQUIRE(archive != nullptr);
  REQUIRE(archive->archive_size() > (uint64_t{1} << 32u));

  const auto require_payload = [&](const std::string& name,
                                   const std::string& expected) {
    std::vector<uint8_t> payload;
    REQUIRE(archive->ReadAll(name, &payload, &error));
    REQUIRE(std::string(payload.begin(), payload.end()) == expected);
  };
  require_payload("edge.bin", "EDGE");
  require_payload("wrapped.bin", "WRAP");
  require_payload("continued.bin", "HIGH");
  require_payload("low-run.bin", "LOW!");
}

TEST_CASE("PF8 decrypts each stream from entry-relative key position") {
  std::vector<uint8_t> encrypted_payload(97);
  for (size_t i = 0; i < encrypted_payload.size(); ++i) {
    encrypted_payload[i] = static_cast<uint8_t>(i * 7u + 3u);
  }
  const std::vector<uint8_t> plain_video = {'r', 'a', 'w', '-', 'm', 'p', '4'};
  auto temporary = WriteArchive(
      true, {{"script/main.iet", encrypted_payload}, {"movie/opening.mp4", plain_video}});
  PfError error;
  auto archive = PfArchive::Open(temporary.path, {}, &error);
  REQUIRE(archive != nullptr);
  REQUIRE(archive->version() == PfVersion::kPf8);

  auto stream = archive->OpenFile("script/main.iet", &error);
  REQUIRE(stream != nullptr);
  REQUIRE(stream->Seek(17, PfSeekOrigin::kBegin, &error));
  std::array<uint8_t, 53> chunk{};
  size_t bytes_read = 0;
  REQUIRE(stream->Read(chunk.data(), chunk.size(), &bytes_read, &error));
  REQUIRE(bytes_read == chunk.size());
  REQUIRE(std::equal(chunk.begin(), chunk.end(), encrypted_payload.begin() + 17));

  std::vector<uint8_t> video;
  REQUIRE(archive->ReadAll("movie/opening.mp4", &video, &error));
  REQUIRE(video == plain_video);
}

TEST_CASE("PF parser rejects traversal paths before exposing an entry") {
  auto temporary = WriteArchive(false, {{"../escape.txt", {'n', 'o'}}});
  PfError error;
  REQUIRE(PfArchive::Open(temporary.path, {}, &error) == nullptr);
  REQUIRE(error);
}

TEST_CASE("IET parser preserves blocks, quoted attributes, labels, and Lua") {
  const std::string source =
      "// comment\n*top\n[if estimate=\"$g.flag == 1\"]"
      "[lang ja]本文[/lang][else][lua]\nfunction f() return 1 end\n[/lua]"
      "[/if]\n@\n";
  IetDocument document;
  IetParseError error;
  REQUIRE(IetParser().Parse("inline.iet", source, &document, &error));
  REQUIRE(document.FindLabel("TOP") !=
          aetherinternal::artemis::script::kNoNode);
  REQUIRE(std::count_if(document.nodes().begin(), document.nodes().end(),
                        [](const auto& node) {
                          return node.type == IetNodeType::kLua;
                        }) == 1);
  const auto condition = std::find_if(
      document.nodes().begin(), document.nodes().end(), [](const auto& node) {
        return node.type == IetNodeType::kTag && node.name == "if" &&
               !node.closing;
      });
  REQUIRE(condition != document.nodes().end());
  REQUIRE(condition->FindAttribute("estimate") != nullptr);
  REQUIRE(condition->matching_node !=
          aetherinternal::artemis::script::kNoNode);
  REQUIRE(condition->next_branch !=
          aetherinternal::artemis::script::kNoNode);
}

TEST_CASE("IET parser keeps physical source lines out of print data") {
  const std::string source =
      "[rt]\r\nはい[rt]\n[rt]\n[rt]\nいいえ[rt]\n";
  IetDocument document;
  IetParseError error;
  REQUIRE(IetParser().Parse("choices.iet", source, &document, &error));
  std::vector<std::string> text;
  for (const auto& node : document.nodes()) {
    if (node.type == IetNodeType::kText) text.push_back(node.text);
  }
  REQUIRE(text == std::vector<std::string>{"はい", "いいえ"});
}

TEST_CASE("IET parser decodes native compiled ASB records") {
  std::vector<uint8_t> asb{'A', 'S', 'B', 0, 0};
  const auto append_i32 = [&asb](int32_t value) {
    const uint32_t encoded = static_cast<uint32_t>(value);
    asb.push_back(static_cast<uint8_t>(encoded));
    asb.push_back(static_cast<uint8_t>(encoded >> 8u));
    asb.push_back(static_cast<uint8_t>(encoded >> 16u));
    asb.push_back(static_cast<uint8_t>(encoded >> 24u));
  };
  const auto append_string = [&asb, &append_i32](const std::string& value) {
    append_i32(static_cast<int32_t>(value.size()));
    asb.insert(asb.end(), value.begin(), value.end());
    asb.push_back(0);
  };

  append_i32(4);
  append_i32(1);
  append_string("Top");
  append_i32(0);
  append_string("UITrans");
  append_i32(42);
  append_i32(1);
  append_string("0");
  append_string("500");
  append_i32(0);
  append_string("@");
  append_i32(43);
  append_i32(0);
  append_i32(0);
  append_string("Lua");
  append_i32(44);
  append_i32(1);
  append_string("script");
  append_string("function asb_loaded() return 1 end");

  IetDocument document;
  IetParseError error;
  REQUIRE(IetParser().Parse("system/ui.asb", asb.data(), asb.size(),
                            &document, &error));
  REQUIRE(document.FindLabel("TOP") !=
          aetherinternal::artemis::script::kNoNode);
  REQUIRE(document.nodes().size() == 4);
  REQUIRE(document.nodes()[1].type == IetNodeType::kTag);
  REQUIRE(document.nodes()[1].name == "uitrans");
  REQUIRE(document.nodes()[1].line == 42);
  REQUIRE(document.nodes()[1].FindAttribute("0") != nullptr);
  REQUIRE(document.nodes()[1].FindAttribute("0")->value == "500");
  REQUIRE(document.nodes()[2].type == IetNodeType::kAtMark);
  REQUIRE(document.nodes()[3].type == IetNodeType::kLua);
  REQUIRE(document.nodes()[3].text ==
          "function asb_loaded() return 1 end");

  asb.pop_back();
  REQUIRE_FALSE(IetParser().Parse("truncated.asb", asb.data(), asb.size(),
                                  &document, &error));
  REQUIRE(error);
}

TEST_CASE("IET parser decodes compiled ASB control-flow targets") {
  std::vector<uint8_t> asb{'A', 'S', 'B', 0, 0};
  const auto append_i32 = [&asb](int32_t value) {
    const uint32_t encoded = static_cast<uint32_t>(value);
    asb.push_back(static_cast<uint8_t>(encoded));
    asb.push_back(static_cast<uint8_t>(encoded >> 8u));
    asb.push_back(static_cast<uint8_t>(encoded >> 16u));
    asb.push_back(static_cast<uint8_t>(encoded >> 24u));
  };
  const auto append_string = [&asb, &append_i32](const std::string& value) {
    append_i32(static_cast<int32_t>(value.size()));
    asb.insert(asb.end(), value.begin(), value.end());
    asb.push_back(0);
  };
  const auto append_command = [&](const std::string& name, int32_t line,
                                  const std::vector<std::pair<std::string, std::string>>& attributes) {
    append_i32(0);
    append_string(name);
    append_i32(line);
    append_i32(static_cast<int32_t>(attributes.size()));
    for (const auto& [key, value] : attributes) {
      append_string(key);
      append_string(value);
    }
  };

  append_i32(9);
  append_i32(1);
  append_string("Top");
  append_command("if", 10, {{std::string("\x0bindex"), "3"},
                              {"estimate", "$g.flag == 1"}});
  append_command("var", 11, {{"name", "g.bad_first"}, {"data", "1"}});
  append_command("\x0bgoto", 12, {{std::string("\x0bindex"), "6"}});
  append_command("elseif", 13, {{std::string("\x0bindex"), "5"},
                                  {"estimate", "$g.flag == 2"}});
  append_command("var", 14, {{"name", "g.bad_second"}, {"data", "1"}});
  append_command("var", 15, {{"name", "g.success"}, {"data", "1"}});
  append_command("return", 16, {});
  append_command("loop", 20, {{std::string("\x0bindex"), "6"},
                                {"estimate", "$g.flag > 0"}});

  IetDocument document;
  IetParseError error;
  REQUIRE(IetParser().Parse("control.asb", asb.data(), asb.size(),
                            &document, &error));
  REQUIRE(document.nodes().size() == 9);
  REQUIRE(document.nodes()[1].name == "if");
  REQUIRE(document.nodes()[1].FindAttribute("index")->value == "4");
  REQUIRE(document.nodes()[3].name == "goto");
  REQUIRE(document.nodes()[3].FindAttribute("index")->value == "7");
  REQUIRE(document.nodes()[4].name == "elseif");
  REQUIRE(document.nodes()[4].FindAttribute("index")->value == "6");
  REQUIRE(document.nodes()[8].name == "loop");
  REQUIRE(document.nodes()[8].FindAttribute("index")->value == "7");

  // With g.flag unset, the compiled if must jump over the following commands
  // to the return record. Treating its command index as a label-inclusive AST
  // index lands on the loop record and exhausts every execution budget.
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-asb-label-index-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=64
    HEIGHT=64
    BOOT=system/first.iet
  )INI");
  WriteBinaryFile(game.path / "system/first.iet", asb);
  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
  REQUIRE(runtime.debug_variable("g.bad_first") == "0");
  REQUIRE(runtime.debug_variable("g.bad_second") == "0");
  REQUIRE(runtime.debug_variable("g.success") == "1");
}

TEST_CASE("Artemis missing branch estimate follows the native false path") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-empty-branch-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=64
    HEIGHT=64
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [if estiamte="$g.skip"]
      [var name="g.wrong_branch" data="1"]
      [exit]
    [/if]
    [var name="g.after_branch" data="1"]
    [exit]
  )IET");

  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError engine_error;
  REQUIRE(engine.Boot("WINDOWS", &engine_error));
  REQUIRE(engine.Step(100, &engine_error) == ScriptRunState::kExited);
  REQUIRE(engine.variables().Get("g.wrong_branch").ToNumber() == 0);
  REQUIRE(engine.variables().Get("g.after_branch").ToNumber() == 1);
}

TEST_CASE("Artemis parser applies native autoinsert and tag.ini line tags") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-preprocessing-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=64
    HEIGHT=64
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "tag.ini", R"INI(
    [capture]
    0=st
    1=pos
    2=time
  )INI");
  WriteTextFile(game.path / "system/macros.iet", R"IET(
    *head
    [var name="g.pre.head" data="1"]
    [return]
    *tail
    [var name="g.pre.tail" data="1"]
    [return]
    *blank
    [var name="g.pre.blank" data="1"]
    [return]
    *capture
    [var name="g.pre.st" data="$st"]
    [var name="g.pre.pos" data="$pos"]
    [var name="g.pre.time" data="$time"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [macroadd file="system/macros.iet"]
    [&scpsupport mode="init"]
    [&autoinsert target="linehead" command="[head]"]
    [&autoinsert target="lineend" command="[tail]"]
    [&autoinsert target="blankline" command="[blank]"]
    [&linetag allow="1" prefix="#"]
    ordinary text
    #capture hero,left,50

    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.debug_variable("g.pre.head") == "1");
  REQUIRE(runtime.debug_variable("g.pre.tail") == "1");
  REQUIRE(runtime.debug_variable("g.pre.blank") == "1");
  REQUIRE(runtime.debug_variable("g.pre.st") == "hero");
  REQUIRE(runtime.debug_variable("g.pre.pos") == "left");
  REQUIRE(runtime.debug_variable("g.pre.time") == "50");
}

TEST_CASE("Artemis tolerates absent optional macro libraries") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-missing-macro-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=180
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [macroadd file="advmacro.iet"]
    [var name="g.after_macroadd" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  const bool opened = runtime.Open(game.path);
  INFO(runtime.last_error());
  REQUIRE(opened);
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.debug_variable("g.after_macroadd") == "1");
}

TEST_CASE("Artemis boot automatically registers the default macro library") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-default-macro-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=180
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "macro.iet", R"IET(
    *defaultbutton
    [var name="g.default_macro_called" data="$value"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [defaultbutton value="ready"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  const bool opened = runtime.Open(game.path);
  INFO(runtime.last_error());
  REQUIRE(opened);
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.debug_variable("g.default_macro_called") == "ready");
}

TEST_CASE("Artemis decodes Shift-JIS source before executing plain scripts") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-shift-jis-script-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=180
    BOOT=system/first.iet
  )INI");
  std::string script = "[var name=\"g.decoded\" data=\"";
  script.append("\x93\xfa\x96\x7b", 4);
  script += "\"]\n[stop]\n";
  WriteTextFile(game.path / "system/first.iet", script);

  ArtemisRuntime runtime;
  const bool opened = runtime.Open(game.path);
  INFO(runtime.last_error());
  REQUIRE(opened);
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.debug_variable("g.decoded") == "日本");
}

TEST_CASE("Artemis expressions support coercion, interpolation, and indirection") {
  VariableStore variables;
  variables.Set("g.flag", Value(int64_t{1}));
  variables.Set("t.i", Value(int64_t{2}));
  variables.Set("g.items.2.name", Value("Artemis"));
  variables.Set("pointer", Value("g.items.2.name"));
  variables.Set("id", Value("1000.2"));
  variables.Set("g.csv_left", Value("273"));
  variables.Set("g.csv_offset", Value("-1000"));
  variables.PushLocalFrame({{"1", Value(int64_t{4})}});
  ExpressionEvaluator evaluator(&variables);
  ExpressionError error;
  Value value;

  REQUIRE(evaluator.Evaluate("$g.flag && (1 + 2 * 3 == 7)", &value, &error));
  REQUIRE(value.ToBoolean());
  REQUIRE(evaluator.Evaluate("$'item=' + g.items.(t.i).name", &value, &error));
  REQUIRE(value.ToString() == "item=Artemis");
  REQUIRE(evaluator.Evaluate("$$pointer", &value, &error));
  REQUIRE(value.ToString() == "Artemis");
  REQUIRE(evaluator.Evaluate("$id + '.2'", &value, &error));
  REQUIRE(value.ToString() == "1000.2.2");
  REQUIRE(evaluator.Evaluate("$id + 1", &value, &error));
  REQUIRE(std::abs(value.ToNumber() - 1001.2) < 1e-9);
  REQUIRE(evaluator.Evaluate("$g.csv_left + g.csv_offset", &value, &error));
  REQUIRE(value.ToNumber() == -727);
  REQUIRE(evaluator.Evaluate("$1 + 6", &value, &error));
  REQUIRE(value.ToNumber() == 10);
  REQUIRE(evaluator.Evaluate("$t.i / 4", &value, &error));
  REQUIRE(value.ToNumber() == 0);
  REQUIRE(evaluator.Evaluate("$-7 / 4", &value, &error));
  REQUIRE(value.ToNumber() == -1);
  REQUIRE(evaluator.Evaluate("$'SAVE : ", &value, &error));
  REQUIRE(value.ToString() == "SAVE : ");
  REQUIRE_FALSE(evaluator.Evaluate("$1 / 0", &value, &error));
  REQUIRE(error);
}

TEST_CASE("Artemis variables only expose the live local script frame") {
  VariableStore variables;
  variables.Set("t.height", Value(int64_t{720}));
  variables.PushLocalFrame({{"t.height", Value(int64_t{480})},
                            {"caller.only", Value(int64_t{1})}});
  REQUIRE(variables.Get("t.height").ToNumber() == 480);
  REQUIRE(variables.Exists("caller.only"));
  REQUIRE(variables.ExistsLocal("caller.only"));

  variables.PushLocalFrame();
  REQUIRE(variables.Get("t.height").ToNumber() == 720);
  REQUIRE_FALSE(variables.Exists("caller.only"));
  REQUIRE_FALSE(variables.ExistsLocal("caller.only"));

  variables.Set("t.height", Value(int64_t{360}), true);
  REQUIRE(variables.Get("t.height").ToNumber() == 360);
  variables.PopLocalFrame();
  REQUIRE(variables.Get("t.height").ToNumber() == 480);
}

TEST_CASE("Artemis accepts target save overwrite dialog's open string") {
  const std::string source =
      R"IET([lydialog title = "$'SAVE : " message = "是否覆盖？" varname = "t.yesno"])IET";
  IetDocument document;
  IetParseError parse_error;
  REQUIRE(IetParser().Parse("system/dialog.iet", source, &document,
                            &parse_error));
  REQUIRE(document.nodes().size() == 1u);
  const auto* title = document.nodes().front().FindAttribute("title");
  REQUIRE(title != nullptr);
  REQUIRE(title->value == "$'SAVE : ");

  VariableStore variables;
  ExpressionEvaluator evaluator(&variables);
  ExpressionError expression_error;
  const Value resolved =
      evaluator.EvaluateOrLiteral(title->value, &expression_error);
  REQUIRE_FALSE(expression_error);
  REQUIRE(resolved.ToString() == "SAVE : ");
}

TEST_CASE("Lua 5.1 runtime exposes Artemis engine bindings and filters") {
  TestLuaHost host;
  host.variables["g.name"] = Value("Kiri");
  host.files["system/lib/test.lua"] =
      "function included(e,param) e:tag{'var',name='g.included',data=param.v} end";
  host.mouse_point = {12.25, 34.75, 0};
  host.touch_points = {{12.4, 34.6, 17}};
  host.wait_reasons["time"] = Value(int64_t{77});
  host.wait_reasons["textTween"] = Value(int64_t{1});
  host.wait_reasons["sound"] = Value("voice");
  ScriptFrameInfo live_frame;
  live_frame.fields["file"] = Value("system/test.iet");
  live_frame.fields["index"] = Value(int64_t{2});
  live_frame.reserved_commands_zero_based = true;
  RuntimeTag reserved;
  reserved.name = "var";
  reserved.line = 27;
  reserved.attributes["name"] = Value("g.reserved");
  live_frame.reserved_commands.push_back(reserved);
  host.script_frames.push_back(live_frame);
  RuntimeTag script_block;
  script_block.name = "wait";
  script_block.line = 31;
  script_block.attributes["time"] = Value("100");
  host.script_block = script_block;
  LuaRuntime lua(&host);
  REQUIRE(lua.valid());
  LuaError error;
  const std::string source = R"LUA(
    tagFilters = {}
    tagFilters.echo = function(e, param)
      e:tag{"var", name=param.to, data=e:var("g.name") .. param.suffix}
      return 1
    end
    tagFilters.pass = function(e, param)
      return 0
    end
    eventFilter = function(e, name, param)
      if name == "onClickWait" then return 1 end
      return 0
    end
    nested = {
      call = function(e, param) return param.value end
    }
    function install(e, param)
      e:setTagFilter(tagFilters)
      e:setEventFilter(eventFilter)
      e:include("system/lib/test.lua")
      e:enqueueTag{"wait", time=param.delay}
      e:debug{level=3, data="ready"}
      e:overrideKey{key=143, status=32, ignored="value"}
      return e:now() + e:random()
    end
    function override_all(e, param)
      e:overrideKey{status=0}
    end
    function clear_override(e, param)
      e:overrideKey{}
    end
    function invalid_override(e, param)
      e:overrideKey{key=320, status=32}
    end
    function surface_ops(e, param)
      e:bindSurface("sync")
      e:bindSurfaceAsync("async")
      e:unbindSurface("sync")
      e:clearSurfaceLoadQueue()
      return e:isLoadingSurface(nil)
    end
    function invalid_surface(e, param)
      e:bindSurface(123)
    end
    function convert_encoding(e, param)
      return e:convertEncoding{source="payload", from="utf8", to="sjis",
                               ignored=123}
    end
    function call_oe_api(e, param)
      return e:callOeAPI{type=0}
    end
    function init_nis(e, param)
      return e:initNis(0.5)
    end
    function click_wait_handler(e, param)
      e:tag{"var", name="g.click_wait", data=param.value}
    end
    function install_handlers(e, param)
      e:setEventHandler{
        onClickWaitIn="click_wait_handler",
        notAnArtemisHandler="click_wait_handler"
      }
    end
    function request_debug_skip(e, param)
      e:debugSkip{label="destination", line=99, index=7}
    end
    function inspect_native_tables(e, param)
      local mouse = e:getMousePoint()
      local touches = e:getTouchPoint()
      local stack = e:getScriptStack()
      local reasons = e:getScriptWaitReason()
      local block = e:getScriptBlock{file="system/test.iet", index=2}
      local missing = e:getScriptBlock{file="system/test.iet", index=999}
      local set_result = e:setScriptStack{
        file="system/next.iet", index=9, reservedCommands={"ignored"}
      }
      e:tag{"var", name="g.mouse", data=mouse.x .. ":" .. mouse.y}
      e:tag{"var", name="g.touch_count", data=e:getTouchCount()}
      e:tag{"var", name="g.touch",
            data=touches[17].x .. ":" .. touches[17].y}
      e:tag{"var", name="g.touch_is_id_keyed",
            data=touches[1] == nil and "1" or "0"}
      e:tag{"var", name="g.reserved",
            data=stack[1].reservedCommands[0].command .. ":" ..
                 stack[1].reservedCommands[0].parameter.name}
      e:tag{"var", name="g.wait_reasons",
            data=reasons.time .. ":" .. reasons.textTween .. ":" ..
                 reasons.sound}
      e:tag{"var", name="g.block",
            data=block.command .. ":" .. block.line .. ":" ..
                 block.parameter.time}
      e:tag{"var", name="g.missing_block",
            data=next(missing) == nil and "empty" or "nonempty"}
      e:tag{"var", name="g.set_stack_return",
            data=set_result == nil and "nil" or "value"}
    end
    function read_now(e, param)
      return e:now()
    end
  )LUA";
  REQUIRE(lua.Execute("inline.lua", source, &error));
  Value result;
  REQUIRE(lua.Call("install", {{"delay", Value(int64_t{17})}}, &result,
                   &error));
  REQUIRE(result.ToNumber() == 123498);
  REQUIRE(host.tags.size() == 1);
  REQUIRE(host.tags[0].name == "wait");
  REQUIRE(host.queued[0]);
  REQUIRE(host.debug_level == 3);
  REQUIRE(host.debug_message == "ready");
  REQUIRE(host.override_calls == 1);
  REQUIRE(host.override_key == 143);
  REQUIRE(host.override_status == 32);
  REQUIRE(lua.Call("override_all", {}, nullptr, &error));
  REQUIRE(host.override_calls == 2);
  REQUIRE_FALSE(host.override_key.has_value());
  REQUIRE(host.override_status == 0);
  REQUIRE(lua.Call("clear_override", {}, nullptr, &error));
  REQUIRE(host.override_calls == 3);
  REQUIRE_FALSE(host.override_key.has_value());
  REQUIRE_FALSE(host.override_status.has_value());
  REQUIRE(lua.Call("invalid_override", {}, nullptr, &error));
  REQUIRE(host.override_calls == 4);
  REQUIRE(host.debug_level == 1);
  REQUIRE(host.debug_message == "overrideKey");
  REQUIRE(lua.Call("surface_ops", {}, &result, &error));
  REQUIRE(result.ToBoolean());
  REQUIRE(host.engine_operations ==
          std::vector<std::string>{"bindSurface", "bindSurfaceAsync",
                                   "unbindSurface", "clearSurfaceLoadQueue",
                                   "isLoadingSurface"});
  REQUIRE(host.engine_arguments[0][0].ToString() == "sync");
  REQUIRE(host.engine_arguments[1][0].ToString() == "async");
  REQUIRE(host.engine_arguments.back()[0].is_null());
  REQUIRE(lua.Call("invalid_surface", {}, nullptr, &error));
  REQUIRE(host.engine_operations.size() == 5);
  REQUIRE(host.debug_level == 1);
  REQUIRE(host.debug_message == "bindSurface");
  REQUIRE(lua.Call("convert_encoding", {}, &result, &error));
  REQUIRE(result.ToString() == "converted:payload");
  REQUIRE(host.engine_operations.back() == "convertEncoding");
  REQUIRE(host.engine_arguments.back().size() == 3);
  REQUIRE(host.engine_arguments.back()[0].ToString() == "utf8");
  REQUIRE(host.engine_arguments.back()[1].ToString() == "sjis");
  REQUIRE(host.engine_arguments.back()[2].ToString() == "payload");
  const size_t operations_before_platform_stubs =
      host.engine_operations.size();
  REQUIRE(lua.Call("call_oe_api", {}, &result, &error));
  REQUIRE(result.is_null());
  REQUIRE(host.debug_level == 2);
  REQUIRE(host.debug_message == "callOeAPI is supported only on Switch");
  REQUIRE(host.engine_operations.size() == operations_before_platform_stubs);
  REQUIRE(lua.Call("init_nis", {}, &result, &error));
  REQUIRE(result.is_null());
  REQUIRE(host.debug_level == 2);
  REQUIRE(host.debug_message == "initNis is supported only on Windows");
  REQUIRE(host.engine_operations.size() == operations_before_platform_stubs);
  bool handled = false;
  REQUIRE(lua.Call("install_handlers", {}, nullptr, &error));
  REQUIRE(lua.EventHandler("onClickWait") == "click_wait_handler");
  REQUIRE(lua.EventHandler("onClickWaitIn") == "click_wait_handler");
  REQUIRE(lua.EventHandler("notAnArtemisHandler").empty());
  REQUIRE(lua.FireEvent("onClickWait", {{"value", Value("filtered")}},
                        &handled, &error));
  REQUIRE(handled);
  REQUIRE(host.variables.find("g.click_wait") == host.variables.end());
  REQUIRE(lua.CallEventHandler(
      "onClickWaitIn", {{"value", Value("native")}}, &handled, &error));
  REQUIRE(handled);
  REQUIRE(host.variables["g.click_wait"].ToString() == "native");
  REQUIRE(lua.Call("request_debug_skip", {}, nullptr, &error));
  REQUIRE(host.engine_operations.back() == "debugSkip");
  REQUIRE(host.engine_arguments.back().size() == 6u);
  REQUIRE(host.engine_arguments.back()[0].ToString() == "index");
  REQUIRE(host.engine_arguments.back()[1].ToNumber() == 7);
  REQUIRE(host.engine_arguments.back()[2].ToString() == "line");
  REQUIRE(host.engine_arguments.back()[3].ToNumber() == 99);
  REQUIRE(host.engine_arguments.back()[4].ToString() == "label");
  REQUIRE(host.engine_arguments.back()[5].ToString() == "destination");
  REQUIRE(lua.Call("inspect_native_tables", {}, nullptr, &error));
  REQUIRE(host.variables["g.mouse"].ToString() == "12.25:34.75");
  REQUIRE(host.variables["g.touch_count"].ToString() == "1");
  REQUIRE(host.variables["g.touch"].ToString() == "12:35");
  REQUIRE(host.variables["g.touch_is_id_keyed"].ToString() == "1");
  REQUIRE(host.variables["g.reserved"].ToString() == "var:g.reserved");
  REQUIRE(host.variables["g.wait_reasons"].ToString() == "77:1:voice");
  REQUIRE(host.variables["g.block"].ToString() == "wait:31:100");
  REQUIRE(host.variables["g.missing_block"].ToString() == "empty");
  REQUIRE(host.variables["g.set_stack_return"].ToString() == "nil");
  REQUIRE(host.set_script_stack_calls == 1);
  REQUIRE(host.assigned_script_frame.fields.at("file").ToString() ==
          "system/next.iet");
  REQUIRE(host.assigned_script_frame.fields.at("index").ToNumber() == 9);
  host.now_value = 0x80000005u;
  REQUIRE(lua.Call("read_now", {}, &result, &error));
  REQUIRE(result.ToNumber() == 5);

  handled = false;
  RuntimeTag echo;
  echo.name = "echo";
  echo.attributes["to"] = Value("g.echo");
  echo.attributes["suffix"] = Value("!");
  REQUIRE(lua.FilterTag(echo, &handled, &error));
  REQUIRE(handled);
  REQUIRE(host.variables["g.echo"].ToString() == "Kiri!");
  RuntimeTag pass;
  pass.name = "pass";
  REQUIRE(lua.FilterTag(pass, &handled, &error));
  REQUIRE_FALSE(handled);
  REQUIRE(lua.FireEvent("lyevent", {}, &handled, &error));
  REQUIRE_FALSE(handled);
  REQUIRE(lua.Call("nested.call", {{"value", Value("dotted")}}, &result,
                   &error));
  REQUIRE(result.ToString() == "dotted");
  REQUIRE(lua.Call("included", {{"v", Value("yes")}}, nullptr, &error));
  REQUIRE(host.variables["g.included"].ToString() == "yes");
}

TEST_CASE("Artemis Lua e now uses a clock that advances inside callbacks") {
  TestLuaHost host;
  host.realtime_value = 100;
  host.realtime_step = 1;
  LuaRuntime lua(&host);
  LuaError error;
  REQUIRE(lua.Execute(
      "realtime.lua",
      "function read_delta(e, p)\n"
      "  local first = e:now()\n"
      "  local second = e:now()\n"
      "  return second - first\n"
      "end\n",
      &error));
  Value result;
  REQUIRE(lua.Call("read_delta", {}, &result, &error));
  REQUIRE(result.ToNumber() == 1);
}

TEST_CASE("Lua include logs failures without aborting its caller") {
  TestLuaHost host;
  host.files["system/broken.lua"] = "this is not valid Lua";
  LuaRuntime lua(&host);
  REQUIRE(lua.valid());

  LuaError error;
  REQUIRE(lua.Execute("include-probe.lua", R"LUA(
    function include_missing(e, param)
      e:include("system/optional.lua")
      e:tag{"var", name="g.after_missing_include", data="yes"}
    end
    function include_broken(e, param)
      e:include("system/broken.lua")
      e:tag{"var", name="g.after_broken_include", data="yes"}
    end
  )LUA", &error));

  REQUIRE(lua.Call("include_missing", {}, nullptr, &error));
  REQUIRE(host.variables["g.after_missing_include"].ToString() == "yes");
  REQUIRE(host.debug_level == 1);
  REQUIRE(host.debug_message == "include");

  REQUIRE(lua.Call("include_broken", {}, nullptr, &error));
  REQUIRE(host.variables["g.after_broken_include"].ToString() == "yes");
  REQUIRE(host.debug_level == 1);
  REQUIRE(host.debug_message.find("system/broken.lua") != std::string::npos);
}

TEST_CASE("Artemis Lua accepts color-only lyc2 macro layers") {
  TestLuaHost host;
  LuaRuntime lua(&host);
  REQUIRE(lua.valid());

  LuaError error;
  REQUIRE(lua.Execute("system/adv/grph.lua", R"LUA(
    function solid_layer(e, param)
      param[1] = "lyc"
      param.file = param.file:gsub("%*%*", "_en")
      e:tag(param)
    end
  )LUA", &error));
  REQUIRE(lua.Call("solid_layer",
                   {{"id", Value("1.65")},
                    {"color", Value("ffffff")},
                    {"width", Value("1920")},
                    {"height", Value("1080")}},
                   nullptr, &error));
  REQUIRE(error.message.empty());
  REQUIRE(host.tags.size() == 1u);
  REQUIRE(host.tags.front().name == "lyc");
  REQUIRE(host.tags.front().attributes.at("file").ToString().empty());
  REQUIRE(host.tags.front().attributes.at("color").ToString() == "ffffff");
}

TEST_CASE("Artemis overrideKey mirrors native 320-key status bitfields") {
  ArtemisScriptEngine engine(nullptr, nullptr);
  engine.SetKey(7, true, false);
  REQUIRE(engine.QueryInput("isDown", 7));

  REQUIRE(engine.OverrideKey(7, 0));
  REQUIRE_FALSE(engine.QueryInput("isDown", 7));
  REQUIRE_FALSE(engine.QueryInput("isDownEdge", 7));
  REQUIRE_FALSE(engine.QueryInput("isDecide", 7));

  REQUIRE(engine.OverrideKey(7, 4));
  REQUIRE_FALSE(engine.QueryInput("isPush", 7));
  REQUIRE(engine.QueryInput("isDown", 7));
  REQUIRE_FALSE(engine.QueryInput("isDownEdge", 7));
  REQUIRE_FALSE(engine.QueryInput("isDecide", 7));
  REQUIRE(engine.OverrideKey(7, 8));
  REQUIRE_FALSE(engine.QueryInput("isDown", 7));
  REQUIRE(engine.QueryInput("isDownEdge", 7));
  REQUIRE_FALSE(engine.QueryInput("isDecide", 7));
  REQUIRE(engine.OverrideKey(7, 2));
  REQUIRE(engine.QueryInput("isPush", 7));
  REQUIRE_FALSE(engine.QueryInput("isUpEdge", 7));
  REQUIRE(engine.OverrideKey(7, 16));
  REQUIRE_FALSE(engine.QueryInput("isPush", 7));
  REQUIRE(engine.QueryInput("isUpEdge", 7));
  REQUIRE(engine.OverrideKey(7, 32));
  REQUIRE_FALSE(engine.QueryInput("isDown", 7));
  REQUIRE_FALSE(engine.QueryInput("isDownEdge", 7));
  REQUIRE(engine.QueryInput("isDecide", 7));

  REQUIRE(engine.OverrideKey(7, std::nullopt));
  REQUIRE(engine.QueryInput("isDown", 7));
  REQUIRE(engine.OverrideKey(std::nullopt, 32));
  REQUIRE(engine.QueryInput("isDecide", 0));
  REQUIRE(engine.QueryInput("isDecide", 319));
  REQUIRE_FALSE(engine.QueryInput("isDown", 319));
  REQUIRE(engine.OverrideKey(std::nullopt, std::nullopt));
  REQUIRE_FALSE(engine.QueryInput("isDecide", 319));
  REQUIRE_FALSE(engine.OverrideKey(-1, 32));
  REQUIRE_FALSE(engine.OverrideKey(320, 32));

  REQUIRE(engine.OverrideKey(7, std::nullopt));
  engine.SetKey(7, false, false);
  REQUIRE(engine.QueryInput("isUpEdge", 7));
  REQUIRE(engine.OverrideKey(7, 32));
  engine.AdvanceFrame();
  REQUIRE_FALSE(engine.QueryInput("isUpEdge", 7));
  REQUIRE_FALSE(engine.QueryInput("isDecide", 7));
}

TEST_CASE("Artemis overrideKey decide advances the native status dispatcher") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-override-decide-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function synthesizeClick(e, param)
      if e:getScriptStatus() == 1 then
        e:overrideKey{status=0}
        e:overrideKey{key=124, status=32}
      end
    end
    function installSyntheticClick(e, param)
      e:setEventHandler{onEnterFrame="synthesizeClick"}
    end
    [/lua]
    [calllua function="installSyntheticClick"]
    [keyconfig role="0" keys="124"]
    @
    [var name="g.after_synthetic_click" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_variable("g.after_synthetic_click") == "0");
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.after_synthetic_click") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis ADV dummy click resumes a stopped scenario next frame") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-stopped-dummy-click-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    local pendingClick = false
    function queueSyntheticClick(e, param)
      pendingClick = true
    end
    function publishSyntheticClick(e, param)
      if pendingClick then
        e:overrideKey{status=0}
        e:overrideKey{key=124, status=32}
        pendingClick = false
      end
    end
    function installSyntheticClick(e, param)
      e:setEventHandler{onEnterFrame="publishSyntheticClick"}
    end
    [/lua]
    [calllua function="installSyntheticClick"]
    [keyconfig role="0" keys="124"]
    [setonpush key="1" handler="calllua" function="queueSyntheticClick"]
    [stop]
    [var name="g.after_synthetic_click" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.debug_variable("g.after_synthetic_click") == "0");

  RuntimeInput input;
  input.x = 160;
  input.y = 120;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  // setonpush runs in the release frame and restores the interrupted stop.
  // The virtual role-0 edge is intentionally published on the next frame.
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.debug_variable("g.after_synthetic_click") == "0");
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.after_synthetic_click") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis Lua table shape matches all three native variants") {
  TestLuaHost host;
  LuaRuntime lua(&host);
  LuaError error;
  REQUIRE(lua.Execute("variant.lua", R"LUA(
    function feature_mask(e)
      local names = {
        "callOeAPI", "createEmoteLayer", "getEmoteLayer",
        "getEmoteVersion", "initNis", "getFrameNumber", "getScriptSize",
        "loadFromMemory", "saveToMemory", "setUseGlobalCapture"
      }
      local out = ""
      for _, name in ipairs(names) do
        out = out .. (type(e[name]) == "function" and "1" or "0")
      end
      return out
    end
  )LUA", &error));

  Value mask;
  lua.ConfigureNativeVariant(ArtemisNativeVariant::kMain);
  REQUIRE(lua.Call("feature_mask", {}, &mask, &error));
  REQUIRE(mask.ToString() == "1111100000");

  lua.ConfigureNativeVariant(ArtemisNativeVariant::kCompatible);
  REQUIRE(lua.Call("feature_mask", {}, &mask, &error));
  REQUIRE(mask.ToString() == "0000000000");

  lua.ConfigureNativeVariant(ArtemisNativeVariant::kCompatibleV2);
  REQUIRE(lua.Call("feature_mask", {}, &mask, &error));
  REQUIRE(mask.ToString() == "1111111111");
}

TEST_CASE("Artemis Lua exposes native Pluto graph persistence") {
  TestLuaHost host;
  LuaRuntime lua(&host);
  LuaError error;
  REQUIRE(lua.HasFunction("pluto.persist"));
  REQUIRE(lua.HasFunction("pluto.unpersist"));
  REQUIRE(lua.Execute("pluto.lua", R"LUA(
    local upvalue = 17
    local metatable = { marker = "native-metatable" }
    local shared = { payload = "shared" }
    local root = setmetatable({
      number = 42.5,
      boolean = true,
      binary = "a\0b",
      shared = shared,
      alias = shared,
      closure = function(value) return value + upvalue end
    }, metatable)
    root.self = root

    local encoded = pluto.persist({ [_G] = "global" }, root)
    assert(type(encoded) == "string" and #encoded > 0)
    local decoded = pluto.unpersist({ global = _G }, encoded)

    assert(decoded ~= root)
    assert(decoded.self == decoded)
    assert(decoded.shared == decoded.alias)
    assert(decoded.number == 42.5)
    assert(decoded.boolean == true)
    assert(decoded.binary == "a\0b")
    assert(decoded.closure(25) == 42)
    assert(getmetatable(decoded).marker == "native-metatable")
  )LUA", &error));
}

TEST_CASE("Artemis Lua exposes the native IEmotePlayer userdata contract") {
  TestLuaHost host;
  LuaRuntime lua(&host);
  lua.ConfigureNativeVariant(ArtemisNativeVariant::kCompatibleV2);
  LuaError error;
  REQUIRE(lua.Execute("emote.lua", R"LUA(
    function emote_contract(e)
      local player = e:createEmoteLayer{
        id="hero",
        files={"hero.psb", "hero-face.psb"},
        width=1280,
        height=720,
        progress=false
      }
      local found = e:getEmoteLayer{id="hero", next=true}
      local x, y = player:getCoord()
      player:setVariableDiff("face", "smile", 0.75, 12, 3)
      local clone = player:clone()
      clone:assignState(player)
      return e:getEmoteVersion() .. "|" .. x .. "|" .. y .. "|" ..
             player:getState("scale") .. "|" .. found:refCount()
    end
  )LUA", &error));

  Value result;
  REQUIRE(lua.Call("emote_contract", {}, &result, &error));
  REQUIRE(result.ToString() ==
          "3.9.8\n2022/12/28-13:02:35|12.5|34.5|1.25|1");
  REQUIRE(host.emote_options.id == "hero");
  REQUIRE(host.emote_options.files ==
          std::vector<std::string>{"hero.psb", "hero-face.psb"});
  REQUIRE(host.emote_options.width == 1280);
  REQUIRE(host.emote_options.height == 720);
  REQUIRE_FALSE(host.emote_options.automatic_progress);
  REQUIRE(host.emote_get_id == "hero");
  REQUIRE(host.emote_get_next);
  REQUIRE(host.emote_clone_source == 7);
  REQUIRE(host.emote_assignment == std::pair<uint64_t, uint64_t>{8, 7});
  REQUIRE(host.emote_invoke_handle == 7);
  const auto diff = std::find_if(
      host.emote_invocations.begin(), host.emote_invocations.end(),
      [](const auto& invocation) {
        return invocation.first == "setVariableDiff";
      });
  REQUIRE(diff != host.emote_invocations.end());
  REQUIRE(diff->second.size() == 5);
  REQUIRE(diff->second[0].ToString() == "face");
  REQUIRE(diff->second[1].ToString() == "smile");
  REQUIRE(diff->second[2].ToNumber() == Catch::Approx(0.75));
}

TEST_CASE("Artemis promoted E-mote layer satisfies next-stage lookup") {
  ArtemisRuntime runtime;
  const std::string id = "1.0.33.fg.1.p.m";
  ArtemisRuntimeTestAccessor::SetEmoteLayer(&runtime, id, 17u);

  std::string error;
  const auto current = runtime.GetEmoteLayer(id, false, &error);
  REQUIRE(error.empty());
  REQUIRE(current == 17u);

  const auto successor = runtime.GetEmoteLayer(id, true, &error);
  REQUIRE(error.empty());
  REQUIRE(successor == current);

  REQUIRE_FALSE(runtime.GetEmoteLayer("missing", true, &error).has_value());
  REQUIRE(error == "next E-mote layer was not found: missing");
}


TEST_CASE("Artemis stale E-mote lookup never returns a detached player") {
  ArtemisRuntime runtime;
  const std::string id = "1.0.4.fg.37.p.m.a.b.0";
  ArtemisRuntimeTestAccessor::EnsureEmoteLayer(&runtime, id);
  ArtemisRuntimeTestAccessor::SetEmoteLayer(&runtime, id, 17u);
  ArtemisRuntimeTestAccessor::InstallAttachedEmotePlayer(&runtime, id, 17u);

  std::string error;
  REQUIRE(runtime.GetEmoteLayer(id, true, &error) == 17u);
  REQUIRE(error.empty());

  RuntimeTag deleted;
  deleted.name = "lydel";
  deleted.attributes.emplace("id", Value(id));
  REQUIRE(runtime.Execute(deleted, nullptr, &error));
  REQUIRE(error.empty());

  REQUIRE_FALSE(runtime.GetEmoteLayer(id, true, &error).has_value());
  REQUIRE(error.empty());

  std::vector<Value> results;
  REQUIRE(runtime.InvokeEmotePlayer("getVariable", 17u, {}, &results,
                                    &error));
  REQUIRE(error.empty());
  REQUIRE(results.size() == 1);
  REQUIRE(results.front().ToNumber() == 0);
}

TEST_CASE("Artemis legacy E-mote restore replays saved foregrounds") {
  TestLuaHost host;
  LuaRuntime lua(&host);
  LuaError error;
  REQUIRE(lua.Execute("legacy_emote_restore.lua", R"LUA(
    emote = {
      flag = true,
      restore = function() restore_calls = restore_calls + 1 end,
      fg = function() end,
    }
    scr = {
      img = {
        fg = {
          first = { p = { id = 1 } },
          second = { p = { id = 2 } },
        },
      },
    }
    restore_calls = 0
    replay_calls = 0
    fg = function(parameters, flag)
      assert(flag == true)
      assert(type(parameters) == "table")
      replay_calls = replay_calls + 1
    end
    function restore_legacy_emote_surfaces()
      local foreground = type(scr) == "table" and type(scr.img) == "table"
          and scr.img.fg or nil
      if type(emote) == "table" and emote.flag
          and type(emote.fg) == "function"
          and type(fg) == "function" and type(foreground) == "table" then
        emote.restore()
        for _, entry in pairs(foreground) do
          local parameters = type(entry) == "table" and entry.p or nil
          if type(parameters) == "table" then
            fg(parameters, true)
          end
        end
      end
    end
  )LUA", &error));
  REQUIRE(lua.Call("restore_legacy_emote_surfaces", {}, nullptr, &error));
  REQUIRE(lua.DebugGlobal("restore_calls").ToNumber() == 1);
  REQUIRE(lua.DebugGlobal("replay_calls").ToNumber() == 2);
}

TEST_CASE("Artemis audio accepts the complete native sound command family") {
  ArtemisAudioEngine audio(nullptr);
  for (const char* command :
       {"splay", "sfadein", "sfadeout", "sstop", "sxfade", "sfade",
        "span", "seplay", "sefadein", "sefadeout", "sestop", "sefade",
        "sepan", "voice", "/voice"}) {
    REQUIRE(audio.Handles(command));
  }
}

TEST_CASE("Artemis memory save restores the native persistent BGM singleton") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-persistent-bgm-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=64
    HEIGHT=64
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", "[stop]\n");

  std::vector<uint8_t> wav{'R', 'I', 'F', 'F'};
  AppendLe32(&wav, 36u + 2000u);
  wav.insert(wav.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
  AppendLe32(&wav, 16);
  AppendLe16(&wav, 1);
  AppendLe16(&wav, 1);
  AppendLe32(&wav, 1000);
  AppendLe32(&wav, 1000);
  AppendLe16(&wav, 1);
  AppendLe16(&wav, 8);
  wav.insert(wav.end(), {'d', 'a', 't', 'a'});
  AppendLe32(&wav, 2000);
  wav.insert(wav.end(), 2000u, 128u);
  WriteBinaryFile(game.path / "sound/bgm.wav", wav);

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  VariableStore variables;
  std::string error;
  RuntimeTag play;
  play.name = "splay";
  play.attributes["file"] = Value("sound/bgm.wav");
  play.attributes["loop"] = Value(int64_t{1});
  play.attributes["gain"] = Value(int64_t{800});
  REQUIRE(runtime.Execute(play, &variables, &error));
  RuntimeTag fade;
  fade.name = "sfade";
  fade.attributes["gain"] = Value(int64_t{650});
  REQUIRE(runtime.Execute(fade, &variables, &error));

  Value memory;
  REQUIRE(runtime.EngineOperation("saveToMemory", {}, &memory, &error));
  ArtemisStateSnapshot decoded;
  const std::string bytes = memory.ToString();
  REQUIRE(ArtemisStateCodec::Decode(bytes.data(), bytes.size(), &decoded,
                                    &error));
  REQUIRE(std::count_if(
              decoded.runtime_journal.begin(), decoded.runtime_journal.end(),
              [](const RuntimeTag& tag) {
                return tag.name == "splay" || tag.name == "sxfade";
              }) == 1);

  RuntimeTag stop;
  stop.name = "sstop";
  REQUIRE(runtime.Execute(stop, &variables, &error));
  Value ignored;
  REQUIRE(runtime.EngineOperation("loadFromMemory", {memory}, &ignored,
                                  &error));
  RuntimeTag query;
  query.name = "var";
  query.attributes["system"] = Value("get_sound_info");
  query.attributes["name"] = Value("g.bgm");
  query.attributes["id"] = Value("bgm");
  REQUIRE(runtime.Execute(query, &variables, &error));
  REQUIRE(variables.Get("g.bgm.playing").ToString() == "1");
  REQUIRE(variables.Get("g.bgm.gain").ToNumber() == 650);
}

TEST_CASE("Artemis wait se uses the native sound start-time deadline") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-wait-se-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=64
    HEIGHT=64
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="s.bgmvol" data="500"]
    [var name="s.sevol" data="400"]
    [var name="s.segain.sync" data="250"]
    [var name="s.videovol" data="300"]
    [splay file="sound/sync.wav" gain="250" pan="-125" loop="0"]
    [seplay id="sync" file="sound/sync.wav" gain="600" pan="125"]
    [var name="g.sound_all" system="get_sound_info"]
    [var name="g.sound_sync" system="get_sound_info" id="sync"]
    [var name="g.sound_missing" system="get_sound_info" id="missing"]
    [var name="g.sound_has_togain" system="var_exist" target="g.sound_sync.togain"]
    [wait se="sync" time="1000"]
    [var name="g.synced" data="1"]
    [wait se="missing" time="5000"]
    [var name="g.missing" data="1"]
    [stop]
  )IET");

  std::vector<uint8_t> wav{'R', 'I', 'F', 'F'};
  AppendLe32(&wav, 36u + 2000u);
  wav.insert(wav.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
  AppendLe32(&wav, 16);
  AppendLe16(&wav, 1);
  AppendLe16(&wav, 1);
  AppendLe32(&wav, 1000);
  AppendLe32(&wav, 1000);
  AppendLe16(&wav, 1);
  AppendLe16(&wav, 8);
  wav.insert(wav.end(), {'d', 'a', 't', 'a'});
  AppendLe32(&wav, 2000);
  wav.insert(wav.end(), 2000u, 128u);
  WriteBinaryFile(game.path / "sound/sync.wav", wav);

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  const auto bgm = runtime.debug_sound_info("bgm");
  REQUIRE(bgm.size() == 1u);
  REQUIRE(bgm.front().gain == 250.0);
  REQUIRE(bgm.front().output_gain == 125.0);
  const auto sync = runtime.debug_sound_info("sync");
  REQUIRE(sync.size() == 1u);
  REQUIRE(sync.front().gain == 600.0);
  REQUIRE(sync.front().output_gain == 60.0);
  REQUIRE(runtime.debug_variable("s.videovol") == "300");
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.sound_all.playing") == "1");
  REQUIRE(runtime.debug_variable("g.sound_all.gain") == "250");
  REQUIRE(runtime.debug_variable("g.sound_all.pan") == "-125");
  REQUIRE(runtime.debug_variable("g.sound_all.size") == "1");
  REQUIRE(runtime.debug_variable("g.sound_all.0.id") == "sync");
  REQUIRE(runtime.debug_variable("g.sound_all.0.playing") == "1");
  REQUIRE(runtime.debug_variable("g.sound_all.0.gain") == "600");
  REQUIRE(runtime.debug_variable("g.sound_all.0.pan") == "125");
  REQUIRE(runtime.debug_variable("g.sound_sync.playing") == "1");
  REQUIRE(runtime.debug_variable("g.sound_sync.gain") == "600");
  REQUIRE(runtime.debug_variable("g.sound_sync.pan") == "125");
  REQUIRE(runtime.debug_variable("g.sound_missing.playing") == "0");
  REQUIRE(runtime.debug_variable("g.sound_has_togain") == "0");
  REQUIRE(runtime.script_wait_reason() == "time");
  REQUIRE(runtime.debug_variable("g.synced") != "1");
  REQUIRE(runtime.Tick(100));
  REQUIRE(runtime.debug_variable("g.synced") != "1");
  runtime.Pause();
  REQUIRE(runtime.Tick(5000));
  REQUIRE(runtime.debug_variable("g.synced") != "1");
  runtime.Resume();
  REQUIRE(runtime.Tick(1000));
  REQUIRE(runtime.debug_variable("g.synced") == "1");
  // An unknown synchronized sound is an immediate no-op, even when a time
  // attribute is present; it must not create an ordinary 5-second wait.
  REQUIRE(runtime.debug_variable("g.missing") == "1");
}

TEST_CASE("Artemis wait se keeps input one as an interruptible click wait") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-wait-se-input-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=64
    HEIGHT=64
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [seplay id="voice" file="sound/voice.wav"]
    [wait se="voice" time="10000" input="1"]
    [var name="g.after_wait" data="1"]
    [stop]
  )IET");

  std::vector<uint8_t> wav{'R', 'I', 'F', 'F'};
  AppendLe32(&wav, 36u + 2000u);
  wav.insert(wav.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
  AppendLe32(&wav, 16);
  AppendLe16(&wav, 1);
  AppendLe16(&wav, 1);
  AppendLe32(&wav, 1000);
  AppendLe32(&wav, 1000);
  AppendLe16(&wav, 1);
  AppendLe16(&wav, 8);
  wav.insert(wav.end(), {'d', 'a', 't', 'a'});
  AppendLe32(&wav, 2000);
  wav.insert(wav.end(), 2000u, 128u);
  WriteBinaryFile(game.path / "sound/voice.wav", wav);

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.script_wait_reason() == "input");

  RuntimeInput input;
  input.x = 20;
  input.y = 20;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.after_wait") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

#if !defined(_WIN32)
TEST_CASE("Artemis HTTP performs an asynchronous native-style GET") {
  const int server = socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(server >= 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  REQUIRE(bind(server, reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) == 0);
  REQUIRE(listen(server, 1) == 0);
  socklen_t address_size = sizeof(address);
  REQUIRE(getsockname(server, reinterpret_cast<sockaddr*>(&address),
                      &address_size) == 0);

  std::string request_bytes;
  std::thread responder([&] {
    const int client = accept(server, nullptr, nullptr);
    if (client < 0) return;
    std::array<char, 4096> request{};
    const ssize_t received = recv(client, request.data(), request.size(), 0);
    if (received > 0) {
      request_bytes.assign(request.data(), static_cast<size_t>(received));
    }
    static constexpr char response[] =
        "HTTP/1.1 200 OK\r\nContent-Length: 12\r\nConnection: close\r\n"
        "\r\nnative-http!";
    send(client, response, sizeof(response) - 1u, 0);
    close(client);
  });

  ArtemisHttpClient http(nullptr);
  RuntimeTag tag;
  tag.name = "httpget";
  tag.attributes["url"] = Value(
      "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) +
      "/artemis?q=1");
  tag.attributes["varname_code"] = Value("t.code");
  tag.attributes["varname_data"] = Value("t.data");
  std::string error;
  const bool started = http.Start(tag, &error);
  std::optional<ArtemisHttpResult> result;
  for (int attempt = 0; started && attempt < 200 && !result.has_value();
       ++attempt) {
    result = http.Poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (!started || !result.has_value()) {
    shutdown(server, SHUT_RDWR);
  }
  responder.join();
  close(server);

  REQUIRE(started);
  REQUIRE(error.empty());
  REQUIRE(result.has_value());
  REQUIRE(result->code == 200);
  REQUIRE(result->data == "native-http!");
  REQUIRE(result->varname_code == "t.code");
  REQUIRE(result->varname_data == "t.data");
  REQUIRE(request_bytes.find("GET /artemis?q=1 HTTP/") !=
          std::string::npos);
}

TEST_CASE("Artemis HTTP POST encodes the complete indexed field sequence") {
  const int server = socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(server >= 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  REQUIRE(bind(server, reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) == 0);
  REQUIRE(listen(server, 1) == 0);
  socklen_t address_size = sizeof(address);
  REQUIRE(getsockname(server, reinterpret_cast<sockaddr*>(&address),
                      &address_size) == 0);

  std::string request_bytes;
  std::thread responder([&] {
    const int client = accept(server, nullptr, nullptr);
    if (client < 0) return;
    std::array<char, 4096> buffer{};
    size_t expected = std::string::npos;
    for (;;) {
      const ssize_t received = recv(client, buffer.data(), buffer.size(), 0);
      if (received <= 0) break;
      request_bytes.append(buffer.data(), static_cast<size_t>(received));
      const size_t header_end = request_bytes.find("\r\n\r\n");
      if (header_end != std::string::npos && expected == std::string::npos) {
        expected = header_end + 4u;
        const size_t length = request_bytes.find("Content-Length:");
        if (length != std::string::npos && length < header_end) {
          expected += static_cast<size_t>(std::strtoull(
              request_bytes.c_str() + length + 15u, nullptr, 10));
        }
      }
      if (expected != std::string::npos && request_bytes.size() >= expected) {
        break;
      }
    }
    static constexpr char response[] =
        "HTTP/1.1 201 Created\r\nContent-Length: 2\r\nConnection: close\r\n"
        "\r\nok";
    send(client, response, sizeof(response) - 1u, 0);
    close(client);
  });

  ArtemisHttpClient http(nullptr);
  RuntimeTag tag;
  tag.name = "httppost";
  tag.attributes["url"] = Value(
      "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) +
      "/submit");
  tag.attributes["key0"] = Value("first key");
  tag.attributes["value0"] = Value("one+two");
  tag.attributes["key1"] = Value("second");
  tag.attributes["value1"] = Value("三");
  // Native enumeration stops at the first missing keyN.
  tag.attributes["key3"] = Value("ignored");
  tag.attributes["value3"] = Value("ignored");
  std::string error;
  const bool started = http.Start(tag, &error);
  std::optional<ArtemisHttpResult> result;
  for (int attempt = 0; started && attempt < 200 && !result.has_value();
       ++attempt) {
    result = http.Poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (!started || !result.has_value()) shutdown(server, SHUT_RDWR);
  responder.join();
  close(server);

  REQUIRE(started);
  REQUIRE(error.empty());
  REQUIRE(result.has_value());
  REQUIRE(result->code == 201);
  REQUIRE(result->data == "ok");
  REQUIRE(request_bytes.find("POST /submit HTTP/") != std::string::npos);
  REQUIRE(request_bytes.find("first%20key=one%2Btwo") != std::string::npos);
  REQUIRE(request_bytes.find("second=%E4%B8%89") != std::string::npos);
  REQUIRE(request_bytes.find("ignored") == std::string::npos);
}

TEST_CASE("Artemis unison follows native info upload and download protocol") {
  const int server = socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(server >= 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  REQUIRE(bind(server, reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) == 0);
  REQUIRE(listen(server, 4) == 0);
  socklen_t address_size = sizeof(address);
  REQUIRE(getsockname(server, reinterpret_cast<sockaddr*>(&address),
                      &address_size) == 0);

  std::vector<std::string> requests;
  std::thread responder([&] {
    for (int transaction = 0; transaction < 4; ++transaction) {
      const int client = accept(server, nullptr, nullptr);
      if (client < 0) return;
      std::string request;
      std::array<char, 4096> buffer{};
      size_t expected = std::string::npos;
      for (;;) {
        const ssize_t received =
            recv(client, buffer.data(), buffer.size(), 0);
        if (received <= 0) break;
        request.append(buffer.data(), static_cast<size_t>(received));
        const size_t header_end = request.find("\r\n\r\n");
        if (header_end != std::string::npos &&
            expected == std::string::npos) {
          expected = header_end + 4u;
          const size_t length = request.find("Content-Length:");
          if (length != std::string::npos && length < header_end) {
            expected += static_cast<size_t>(std::strtoull(
                request.c_str() + length + 15u, nullptr, 10));
          }
        }
        if (expected != std::string::npos && request.size() >= expected) {
          break;
        }
      }
      requests.push_back(request);
      std::string body;
      if (request.find("mode=info") != std::string::npos) {
        body = request.find("filename=upload.bin") != std::string::npos
                   ? "OK,1"
                   : "OK,2147483647";
      } else if (request.rfind("POST ", 0) == 0) {
        body = "OK";
      } else {
        body = "downloaded-native-save";
      }
      const std::string response =
          "HTTP/1.1 200 OK\r\nContent-Length: " +
          std::to_string(body.size()) +
          "\r\nConnection: close\r\n\r\n" + body;
      send(client, response.data(), response.size(), 0);
      close(client);
    }
  });

  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-unison-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system/first.iet", "[exit]\n");
  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  vfs.SetWritableRoot(game.path / "save");
  const std::string upload_data = "local-native-save";
  REQUIRE(vfs.WriteAll("upload.bin", upload_data.data(), upload_data.size(),
                       &storage_error));

  const std::string server_url =
      "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) +
      "/unison";
  ArtemisHttpClient http(&vfs);
  RuntimeTag upload;
  upload.attributes["file"] = Value("upload.bin");
  upload.attributes["server"] = Value(server_url);
  upload.attributes["appname"] = Value("native app");
  upload.attributes["id"] = Value("player");
  upload.attributes["pass"] = Value("secret");
  REQUIRE(http.Unison(upload).empty());

  RuntimeTag download = upload;
  download.attributes["file"] = Value("download.bin");
  REQUIRE(http.Unison(download).empty());
  responder.join();
  close(server);

  std::vector<uint8_t> downloaded;
  REQUIRE(vfs.ReadAll("download.bin", &downloaded, &storage_error));
  REQUIRE(std::string(downloaded.begin(), downloaded.end()) ==
          "downloaded-native-save");
  REQUIRE(requests.size() == 4u);
  REQUIRE(requests[0].find("mode=info&appname=native%20app") !=
          std::string::npos);
  REQUIRE(requests[1].find("multipart/form-data") != std::string::npos);
  REQUIRE(requests[1].find("name=\"mode\"") != std::string::npos);
  REQUIRE(requests[1].find("\r\n\r\nup\r\n") != std::string::npos);
  REQUIRE(requests[1].find("name=\"filetime\"") != std::string::npos);
  REQUIRE(requests[1].find(upload_data) != std::string::npos);
  REQUIRE(requests[3].find("mode=down") != std::string::npos);
}
#endif

TEST_CASE("Artemis slider mirrors native image track and variable callback") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-slider-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="g.volume" data="5"]
    [slider id="volume" x="10" y="20" width="100"
      background_path="background.png" controller_path="controller.png"
      var_min="0" var_max="10" var_name="g.volume"]
    [stop]
  )IET");
  const auto write_image = [&](const std::string& file, int width, int height,
                               const std::string& color) {
    ArtemisRenderer source(nullptr);
    source.Resize(static_cast<uint32_t>(width),
                  static_cast<uint32_t>(height));
    RuntimeTag solid;
    solid.name = "lyc";
    solid.attributes["id"] = Value("0");
    solid.attributes["color"] = Value(color);
    solid.attributes["width"] = Value(static_cast<int64_t>(width));
    solid.attributes["height"] = Value(static_cast<int64_t>(height));
    std::string error;
    REQUIRE(source.Execute(solid, nullptr, &error));
    std::vector<uint8_t> png;
    REQUIRE(source.EncodeFramePng(width, height, &png, &error));
    std::ofstream output(game.path / file, std::ios::binary);
    output.write(reinterpret_cast<const char*>(png.data()),
                 static_cast<std::streamsize>(png.size()));
  };
  write_image("background.png", 100, 10, "ff404040");
  write_image("controller.png", 10, 10, "ffffffff");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.debug_variable("g.volume") == "5");
  const auto layer_geometry = [&](const std::string& id) {
    VariableStore values;
    RuntimeTag query;
    query.name = "var";
    query.attributes["name"] = Value("q.layer");
    query.attributes["system"] = Value("get_layer_info");
    query.attributes["id"] = Value(id);
    std::string error;
    REQUIRE(runtime.Execute(query, &values, &error));
    return std::array<double, 4>{
        values.Get("q.layer.left").ToNumber(),
        values.Get("q.layer.top").ToNumber(),
        values.Get("q.layer.width").ToNumber(),
        values.Get("q.layer.height").ToNumber()};
  };
  const auto background =
      layer_geometry("__artemis_ui_slider.volume.background");
  const auto controller =
      layer_geometry("__artemis_ui_slider.volume.controller");
  REQUIRE(background[0] == 10.0);
  REQUIRE(background[1] == 20.0);
  REQUIRE(background[2] == 100.0);
  REQUIRE(background[3] == 10.0);
  REQUIRE(controller[0] == 55.0);
  REQUIRE(controller[1] == 20.0);
  REQUIRE(controller[2] == 10.0);
  REQUIRE(controller[3] == 10.0);
  RuntimeInput input;
  input.pointer_id = 0;
  input.x = 10;
  input.y = 25;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.x = 110;
  input.type = RuntimeInputType::kPointerMove;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.volume") == "10");
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  RuntimeTag remove;
  remove.name = "uidel";
  remove.attributes["id"] = Value("volume");
  std::string error;
  REQUIRE(runtime.Execute(remove, nullptr, &error));
  for (const std::string& id : runtime.layer_ids()) {
    REQUIRE(id.find("__artemis_ui_slider.volume") == std::string::npos);
  }
}

TEST_CASE("Artemis purchase blocks and writes the complete native result tree") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-purchase-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [purchase varname="g.billing" key="public + key" sku="route&one"
      purchase="0" consume="1"]
    [var name="g.after_purchase" data="1"]
    [stop]
  )IET");

  PlatformCaptureLogger logger;
  ArtemisRuntime runtime(&logger);
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);
  REQUIRE(runtime.script_wait_reason() == "purchase");
  REQUIRE(runtime.debug_variable("g.after_purchase") == "0");
  REQUIRE(logger.requests.size() == 1u);
  REQUIRE(logger.requests[0].first == "purchase");
  REQUIRE(logger.requests[0].second ==
          "key=public%20%2B%20key&sku=route%26one&purchase=0&consume=1");

  REQUIRE(runtime.CompletePurchase(
      1, "Product title", "Product description", "CNY 18.00",
      "native token", 7, "billing note"));
  REQUIRE_FALSE(runtime.CompletePurchase(
      1, "", "", "", "", 0, ""));
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.billing") == "1");
  REQUIRE(runtime.debug_variable("g.billing.title") == "Product title");
  REQUIRE(runtime.debug_variable("g.billing.description") ==
          "Product description");
  REQUIRE(runtime.debug_variable("g.billing.price") == "CNY 18.00");
  REQUIRE(runtime.debug_variable("g.billing.token") == "native token");
  REQUIRE(runtime.debug_variable("g.billing.error_response") == "7");
  REQUIRE(runtime.debug_variable("g.billing.error_message") == "billing note");
  REQUIRE(runtime.debug_variable("g.after_purchase") == "1");
}

TEST_CASE("Artemis callnative preserves native fields and resumes with result") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-callnative-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [callnative result="g.native" module="device & api"
      method="lookup+value" param="日本語"]
    [var name="g.after_callnative" data="1"]
    [stop]
  )IET");

  PlatformCaptureLogger logger;
  ArtemisRuntime runtime(&logger);
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);
  REQUIRE(runtime.script_wait_reason() == "callnative");
  REQUIRE(logger.requests.size() == 1u);
  REQUIRE(logger.requests[0].first == "call_native");
  REQUIRE(logger.requests[0].second ==
          "module=device%20%26%20api&method=lookup%2Bvalue&"
          "param=%E6%97%A5%E6%9C%AC%E8%AA%9E");
  REQUIRE(runtime.debug_variable("g.after_callnative") == "0");

  REQUIRE(runtime.CompleteCallNative("native response"));
  REQUIRE_FALSE(runtime.CompleteCallNative("second response"));
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.native") == "native response");
  REQUIRE(runtime.debug_variable("g.after_callnative") == "1");
}

TEST_CASE("Artemis debugreload recreates Lua and reparses active scripts") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-debugreload-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
      function stale_after_reload() return "present" end
      function reload_probe() return "before" end
    [/lua]
    [stop]
  )IET");

  ArtemisVfs vfs;
  REQUIRE(vfs.Mount(game.path));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError script_error;
  REQUIRE(engine.Boot("WINDOWS", &script_error));
  REQUIRE(engine.Step(100, &script_error) == ScriptRunState::kStopped);
  Value result;
  LuaError lua_error;
  REQUIRE(engine.lua().Call("reload_probe", {}, &result, &lua_error));
  REQUIRE(result.ToString() == "before");

  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
      function reload_probe() return "after" end
    [/lua]
    [stop]
  )IET");
  REQUIRE(engine.ReloadScripts(&script_error));
  REQUIRE(engine.lua().Call("reload_probe", {}, &result, &lua_error));
  REQUIRE(result.ToString() == "after");
  REQUIRE_FALSE(engine.lua().HasFunction("stale_after_reload"));
  REQUIRE(engine.state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis lyshader loads native fragment source by id") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-lyshader-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", "");
  WriteTextFile(game.path / "system/first.iet", "");
  const std::string fragment =
      "precision mediump float;\n"
      "void main() { gl_FragColor = vec4(1.0); }\n";
  WriteTextFile(game.path / "effect.frag", fragment);

  ArtemisVfs vfs;
  REQUIRE(vfs.Mount(game.path));
  ArtemisRenderer renderer(&vfs);
  RuntimeTag shader;
  shader.name = "lyshader";
  shader.attributes["id"] = Value("white");
  shader.attributes["file"] = Value("effect.frag");
  std::string error;
  REQUIRE(renderer.Execute(shader, nullptr, &error));
  REQUIRE(error.empty());
  REQUIRE(renderer.shader_count() == 1u);
  REQUIRE(renderer.FindShaderSource("white") != nullptr);
  REQUIRE(*renderer.FindShaderSource("white") == fragment);

  shader.attributes["id"] = Value("missing");
  shader.attributes["file"] = Value("missing.frag");
  REQUIRE(renderer.Execute(shader, nullptr, &error));
  REQUIRE(error.empty());
  REQUIRE(renderer.shader_count() == 1u);
}

TEST_CASE("Artemis lyshader executes through the native fragment backend") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-lyshader-execute-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", "");
  WriteTextFile(game.path / "system/first.iet", "");
  const std::string fragment =
      "precision mediump float;\n"
      "uniform sampler2D textureFore;\n"
      "uniform sampler2D noise;\n"
      "uniform float strength[2];\n"
      "void main() { gl_FragColor = texture2D(textureFore, coord1); }\n";
  WriteTextFile(game.path / "effect.frag", fragment);

  struct Executor final
      : aetherinternal::artemis::runtime::ArtemisFragmentShaderExecutor {
    bool called = false;
    size_t call_count = 0;
    bool valid_request = false;
    bool Execute(
        const aetherinternal::artemis::runtime::ArtemisFragmentShaderRequest&
            request,
        RgbaImage* output, std::string*) override {
      called = true;
      ++call_count;
      const auto constant = request.constants->find("strength");
      const auto texture = request.textures->find("noise");
      valid_request =
          request.id == "native" && request.source == fragment_source &&
          request.foreground != nullptr &&
          request.foreground->pixels[0] == 255u &&
          request.alpha == Catch::Approx(128.0 / 255.0) &&
          request.color_multiply == 0xffabcdefu &&
          constant != request.constants->end() &&
          constant->second == std::vector<float>{0.25f, 0.5f} &&
          texture != request.textures->end() && texture->second != nullptr &&
          texture->second->pixels[2] == 255u;
      *output = *request.foreground;
      for (size_t offset = 0; offset < output->pixels.size(); offset += 4u) {
        output->pixels[offset] = 0u;
        output->pixels[offset + 1u] = 255u;
        output->pixels[offset + 2u] = 0u;
        output->pixels[offset + 3u] =
            static_cast<uint8_t>(std::lround(request.alpha * 255.0));
      }
      return true;
    }
    std::string fragment_source;
  } executor;
  executor.fragment_source = fragment;
  struct ResetExecutor {
    ~ResetExecutor() {
      ArtemisRenderer::SetDefaultFragmentShaderExecutor(nullptr);
    }
  } reset_executor;
  ArtemisRenderer::SetDefaultFragmentShaderExecutor(&executor);

  ArtemisVfs vfs;
  REQUIRE(vfs.Mount(game.path));
  ArtemisRenderer renderer(&vfs);
  renderer.Resize(1, 1);
  RuntimeTag shader;
  shader.name = "lyshader";
  shader.attributes["id"] = Value("native");
  shader.attributes["file"] = Value("effect.frag");
  std::string error;
  REQUIRE(renderer.Execute(shader, nullptr, &error));

  RuntimeTag layer;
  layer.name = "lyc";
  layer.attributes["id"] = Value("0");
  layer.attributes["color"] = Value("ff0000ff");
  layer.attributes["width"] = Value(int64_t{1});
  layer.attributes["height"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(layer, nullptr, &error));
  layer.attributes["id"] = Value("1");
  layer.attributes["color"] = Value("ffff0000");
  REQUIRE(renderer.Execute(layer, nullptr, &error));

  RuntimeTag properties;
  properties.name = "lyprop";
  properties.attributes["id"] = Value("1");
  properties.attributes["shader"] = Value("native");
  properties.attributes["shaderconstant"] = Value("strength");
  properties.attributes["strength"] = Value("0.25,0.5");
  properties.attributes["shadertexture"] = Value("noise");
  properties.attributes["noise"] = Value("0");
  properties.attributes["alpha"] = Value(int64_t{128});
  properties.attributes["colormultiply"] = Value("ffabcdef");
  REQUIRE(renderer.Execute(properties, nullptr, &error));
  RuntimeTag flip;
  flip.name = "flip";
  REQUIRE(renderer.Execute(flip, nullptr, &error));

  REQUIRE(executor.called);
  REQUIRE(executor.valid_request);
  REQUIRE(renderer.frame()[0] == 0u);
  REQUIRE(renderer.frame()[1] == 128u);
  REQUIRE(renderer.frame()[2] == 127u);
  REQUIRE(renderer.frame()[3] == 255u);

  // A different layer can make the CPU stage dirty every frame. Reuse the
  // unchanged shader output instead of synchronously uploading, drawing, and
  // reading it back through the host GPU again.
  RuntimeTag unrelated;
  unrelated.name = "lyprop";
  unrelated.attributes["id"] = Value("0");
  unrelated.attributes["left"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(unrelated, nullptr, &error));
  REQUIRE(renderer.Execute(flip, nullptr, &error));
  REQUIRE(executor.call_count == 1u);

  properties.attributes["alpha"] = Value(int64_t{127});
  REQUIRE(renderer.Execute(properties, nullptr, &error));
  REQUIRE(renderer.Execute(flip, nullptr, &error));
  REQUIRE(executor.call_count == 2u);
}

TEST_CASE("Artemis Lua convertEncoding mirrors Babel encoding selection") {
  ArtemisScriptEngine engine(nullptr, nullptr);
  Value result;
  std::string error;
  REQUIRE(engine.EngineOperation(
      "convertEncoding", {Value("utf8"), Value("sjis"), Value("日本")},
      &result, &error));
  REQUIRE(result.ToString() == std::string("\x93\xfa\x96\x7b", 4));
  REQUIRE(engine.EngineOperation(
      "convertEncoding",
      {Value("sjis"), Value("utf8"), Value(std::string("\x93\xfa\x96\x7b", 4))},
      &result, &error));
  REQUIRE(result.ToString() == "日本");
  REQUIRE(engine.EngineOperation(
      "convertEncoding", {Value(), Value("utf8"), Value("日本")},
      &result, &error));
  REQUIRE(result.ToString() == "日本");
  REQUIRE_FALSE(engine.EngineOperation(
      "convertEncoding", {Value("utf8"), Value("UTF-8"), Value("日本")},
      &result, &error));
}

TEST_CASE("Artemis debugSkip advances through waits to the native target") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-debug-skip-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
      function beginDebugSkip(e, param)
        e:debugSkip{index=-1, line=999999, label="target"}
      end
    [/lua]
    [calllua function="beginDebugSkip"]
    [var name="g.before_target" data="1"]
    [stop]
    *target
    [var name="g.at_target" data="1"]
    [stop]
  )IET");
  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  ArtemisScriptEngine engine(&vfs, nullptr);
  ScriptEngineError engine_error;
  REQUIRE(engine.Boot("WINDOWS", &engine_error));
  REQUIRE(engine.Step(1000, &engine_error) == ScriptRunState::kStopped);
  REQUIRE(engine.variables().Get("g.before_target").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.at_target").ToNumber() == 0);
  REQUIRE_FALSE(engine.debug_skip_active());
  REQUIRE(engine.DrainDebugSkipCompletion());
  REQUIRE_FALSE(engine.DrainDebugSkipCompletion());
  engine.ResumeStopped();
  REQUIRE(engine.Step(1000, &engine_error) == ScriptRunState::kStopped);
  REQUIRE(engine.variables().Get("g.at_target").ToNumber() == 1);
}

TEST_CASE("Artemis queued stop completes debugSkip without crossing it") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-debug-skip-queued-stop-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
      function beginQueuedDebugSkip(e, param)
        e:debugSkip{index=-1, line=999999, label="target"}
        e:enqueueTag{"stop"}
      end
    [/lua]
    [calllua function="beginQueuedDebugSkip"]
    [var name="g.past_queued_stop" data="1"]
    *target
    [var name="g.at_target" data="1"]
    [stop]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  ArtemisScriptEngine engine(&vfs, nullptr);
  ScriptEngineError engine_error;
  REQUIRE(engine.Boot("WINDOWS", &engine_error));

  REQUIRE(engine.Step(1000, &engine_error) == ScriptRunState::kStopped);
  REQUIRE_FALSE(engine.debug_skip_active());
  REQUIRE(engine.DrainDebugSkipCompletion());
  REQUIRE(engine.variables().Get("g.past_queued_stop").ToNumber() == 0);
  REQUIRE(engine.variables().Get("g.at_target").ToNumber() == 0);

  // A subsequent engine frame must not reinterpret the queued STOP as a
  // skippable wait and run past the title screen's terminal sentinel.
  REQUIRE(engine.Step(1000, &engine_error) == ScriptRunState::kStopped);
  REQUIRE(engine.variables().Get("g.past_queued_stop").ToNumber() == 0);
}

TEST_CASE("Artemis script engine executes calls, macros, loops, Lua, and waits") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-game-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=1920
    HEIGHT=1080
    BOOT=system/first.iet
    SAVEPATH=save-test
  )INI");
  WriteTextFile(game.path / "system/macros.iet", R"IET(
    [lua]
      function libraryFunction(e, param)
        libraryHelper(e, param)
      end
    [/lua]
    [lua]
      function libraryHelper(e, param)
        e:tag{"var", name="g.macro_library_lua", data=param.value}
        e:tag{"var", name="g.calllua_parameter_type", data=type(param.zero)}
      end
    [/lua]
    *twice
    [var name="$name" data="$g.macro + 2"]
    [var name="g.macro_file" data="$file"]
    */twice
    *paired
    [var name="g.paired_open" data="1"]
    [return]
    */paired
    [var name="g.paired_close" data="1"]
    [return]
    *caption
    [var name="g.native_shadowed" data="1"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/child.iet", R"IET(
    *top
    [var name="g.child" data="$value * 2"]
    [return]
  )IET");
  WriteTextFile(game.path / "assets/aliased.txt", "magic-path-ok");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [macroadd file="system/macros.iet"]
    [calllua function="libraryFunction" value="loaded" zero="0"]
    [var name="g.counter" data="0"]
    [loop estimate="$g.counter < 3"]
      [var name="g.counter" data="$g.counter + 1"]
    [/loop]
    [var name="g.macro" data="5"]
    [twice name="g.macro" file="macro-asset"]
    [paired][/paired]
    [if estimate="$g.macro == 7"]
    [lua]
        e:setMagicPath{"asset", "assets"}
        e:tag{"var", name="g.magic_file", data=e:file(":asset/aliased.txt")}
        e:setMagicPath{"asset", ""}
        function mark(e, param)
          e:tag{"var", name="g.lua", data=param.value}
        end
        tagFilters = {}
        tagFilters.trans = function(e, param)
          e:enqueueTag{"var", name="g.filtered", data="1"}
          param[1] = "trans"
          e:enqueueTag(param)
          return 1
        end
        tagFilters.positionalprobe = function(e, param)
          e:tag{"var", name="g.filter_positional", data=param["0"]}
          e:tag{"var", name="g.filter_command_slot_empty",
                data=param[1] == nil and "1" or "0"}
          return 1
        end
        tagFilters["MixedCG"] = function(e, param)
          e:tag{"var", name="g.mixed_filter", data="1"}
          return 1
        end
        function installFilter(e, param)
          e:setTagFilter(tagFilters)
        end
        function captureQueuedOrder(e, param)
          e:tag{"var", name="g.queued_after_call", data=e:var("g.child")}
        end
        function enqueueCallThenCapture(e, param)
          e:enqueueTag{"call", file="system/child.iet", label="top", value="6"}
          e:enqueueTag{"calllua", ["function"]="captureQueuedOrder"}
        end
      [/lua]
    [else]
      [exit]
    [/if]
    [calllua function="installFilter"]
    [MixedCG]
    [positionalprobe native-zero]
    [var name="g.child" data="0"]
    [calllua function="enqueueCallThenCapture"]
    [tag data="var,name,g.dynamic_tag,data,escaped\\,value"]
    [var name="g.byte_length" system="length" source="AあB"]
    [var name="g.char_length" system="length" mode="1" source="AあB"]
    [var name="g.find" system="find" source="abcNGxyz" string="NG"]
    [var name="g.not_found" system="find" source="abc" string="NG"]
    [var name="g.random_fixed" system="random" min="7" max="7"]
    [var name="g.random_range" system="random" min="11" max="13"]
    [var name="g.slice" system="substr" mode="1" source="甲乙丙丁" position="1" length="2"]
    [var name="g.invalid_slice" data="unchanged"]
    [var name="g.invalid_slice" system="substr" source="abc" position="2" length="2"]
    [var name="g.sjis" system="convert_encoding" source="日本" from="utf8" to="sjis"]
    [var name="g.sjis_roundtrip" system="convert_encoding" source="$g.sjis" from="sjis" to="utf8"]
    [var name="g.auto_utf8" system="convert_encoding" source="日本" to="utf8"]
    [var name="g.invalid_encoding" data="unchanged"]
    [var name="g.invalid_encoding" system="convert_encoding" source="日本" from="utf8" to="UTF-8"]
    [var name="g.direct_sjis" system="to_sjis" source="日本"]
    [var name="g.direct_utf8" system="to_utf8" source="$g.direct_sjis"]
    [var name="g.character_refs" system="character_reference_to_utf8" source="A&#66;&#x3042;&amp;"]
    [var name="g.url_encoded" system="url_encode" source="a b+c/あ"]
    [var name="g.url_decoded" system="url_decode" source="a+b%2Bc%2F"]
    [var name="g.base64" system="base64_encode" source="hello"]
    [var name="g.hmac" system="hmac_sha1_base64" key="01234567890123456789" message="hello"]
    [var name="g.short_hmac" system="hmac_sha1_base64" key="short" message="hello"]
    [var name="g.empty_array" system="array"]
    [var name="g.file_crc" system="file_crc" file="assets/aliased.txt"]
    [var name="g.file_crc_caps" system="file_crc" file="assets/aliased.txt" caps="1"]
    [var name="g.file_crc_zerox" system="file_crc" file="assets/aliased.txt" zerox="1"]
    [var name="g.file_crc_missing" system="file_crc" file="missing.bin"]
    [var name="g.order" data="星,ほまれ,近衛"]
    [var name="g.order" system="explode" source="$g.order"]
    [var name="g.joined_order" system="implode" source="g.order" delimiter="|"]
    [caption data="native command wins"]
    [trans time="10" input="0"]
    [calllua function="mark" value="$g.counter + g.macro"]
    [call file="system/child.iet" label="top" value="$g.lua"]
    [var name="g.after" data="$g.child + 1"]
    @
    [var name="g.done" data="1"]
    [exit]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  REQUIRE(engine.config().width == 1920);
  REQUIRE(engine.config().height == 1080);
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForInput);
  INFO(error.file << ":" << error.line << ": " << error.message);
  REQUIRE_FALSE(error);
  REQUIRE(engine.variables().Get("g.counter").ToNumber() == 3);
  REQUIRE(engine.variables().Get("g.macro_library_lua").ToString() == "loaded");
  REQUIRE(engine.variables().Get("g.calllua_parameter_type").ToString() ==
          "string");
  REQUIRE(engine.variables().Get("g.macro").ToNumber() == 7);
  REQUIRE(engine.variables().Get("g.macro_file").ToString() == "macro-asset");
  REQUIRE(engine.variables().Get("g.magic_file").ToString() ==
          "magic-path-ok");
  REQUIRE_FALSE(vfs.Exists(":asset/aliased.txt"));
  REQUIRE(engine.variables().Get("g.paired_open").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.paired_close").ToNumber() == 1);
  aetherinternal::artemis::script::ScriptFrameInfo block_query;
  block_query.fields["file"] = Value("system/child.iet");
  block_query.fields["index"] = Value(int64_t{0});
  const auto entry_block = engine.GetScriptBlock(block_query);
  REQUIRE(entry_block.has_value());
  REQUIRE(entry_block->name == "var");
  REQUIRE(entry_block->line > 0);
  REQUIRE(engine.variables().Get("g.lua").ToNumber() == 10);
  REQUIRE(engine.variables().Get("g.child").ToNumber() == 20);
  REQUIRE(engine.variables().Get("g.after").ToNumber() == 21);
  REQUIRE(engine.variables().Get("g.filtered").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.filter_positional").ToString() ==
          "native-zero");
  REQUIRE(engine.variables().Get("g.filter_command_slot_empty").ToNumber() ==
          1);
  REQUIRE(engine.variables().Get("g.mixed_filter").ToNumber() == 1);
  // A queued call is synchronous with respect to later queued commands.  The
  // second command must observe the child frame after it has returned.
  REQUIRE(engine.variables().Get("g.queued_after_call").ToNumber() == 12);
  REQUIRE(engine.variables().Get("g.dynamic_tag").ToString() ==
          "escaped,value");
  REQUIRE(engine.variables().Get("g.byte_length").ToNumber() == 5);
  REQUIRE(engine.variables().Get("g.char_length").ToNumber() == 3);
  REQUIRE(engine.variables().Get("g.find").ToNumber() == 3);
  REQUIRE(engine.variables().Get("g.not_found").ToNumber() == -1);
  REQUIRE(engine.variables().Get("g.random_fixed").ToNumber() == 7);
  REQUIRE(engine.variables().Get("g.random_range").ToNumber() >= 11);
  REQUIRE(engine.variables().Get("g.random_range").ToNumber() <= 13);
  REQUIRE(engine.variables().Get("g.slice").ToString() == "乙丙");
  REQUIRE(engine.variables().Get("g.invalid_slice").ToString() ==
          "unchanged");
  REQUIRE(engine.variables().Get("g.sjis").ToString() ==
          std::string("\x93\xfa\x96\x7b", 4));
  REQUIRE(engine.variables().Get("g.sjis_roundtrip").ToString() == "日本");
  REQUIRE(engine.variables().Get("g.auto_utf8").ToString() == "日本");
  REQUIRE(engine.variables().Get("g.invalid_encoding").ToString() ==
          "unchanged");
  REQUIRE(engine.variables().Get("g.direct_sjis").ToString() ==
          std::string("\x93\xfa\x96\x7b", 4));
  REQUIRE(engine.variables().Get("g.direct_utf8").ToString() == "日本");
  REQUIRE(engine.variables().Get("g.character_refs").ToString() ==
          "ABあ&amp;");
  REQUIRE(engine.variables().Get("g.url_encoded").ToString() ==
          "a%20b%2Bc%2F%E3%81%82");
  REQUIRE(engine.variables().Get("g.url_decoded").ToString() == "a b+c/");
  REQUIRE(engine.variables().Get("g.base64").ToString() == "aGVsbG8=");
  REQUIRE(engine.variables().Get("g.hmac").ToString() ==
          "OFsBMWOyCgcNvc/gHk4oyI8NpXs=");
  REQUIRE(engine.variables().Get("g.short_hmac").ToString().empty());
  REQUIRE(engine.variables().Get("g.empty_array.size").ToNumber() == 0);
  REQUIRE(engine.variables().Get("g.file_crc").ToString() == "734c351e");
  REQUIRE(engine.variables().Get("g.file_crc_caps").ToString() == "734C351E");
  REQUIRE(engine.variables().Get("g.file_crc_zerox").ToString() ==
          "0x734c351e");
  REQUIRE(engine.variables().Get("g.file_crc_missing").ToString().empty());
  REQUIRE(engine.variables().Get("g.order").ToString() ==
          "星,ほまれ,近衛");
  REQUIRE(engine.variables().Get("g.order.size").ToNumber() == 3);
  REQUIRE(engine.variables().Get("g.order.0").ToString() == "星");
  REQUIRE(engine.variables().Get("g.order.1").ToString() == "ほまれ");
  REQUIRE(engine.variables().Get("g.order.2").ToString() == "近衛");
  REQUIRE(engine.variables().Get("g.joined_order").ToString() ==
          "星|ほまれ|近衛");
  RuntimeTag escaped_explode;
  escaped_explode.name = "var";
  escaped_explode.attributes["name"] = Value("g.escaped_list");
  escaped_explode.attributes["system"] = Value("explode");
  escaped_explode.attributes["source"] = Value("one\\,one,two\\\nthree");
  std::string explode_error;
  REQUIRE(engine.DispatchTag(escaped_explode, false, &explode_error));
  INFO(explode_error);
  REQUIRE(engine.variables().Get("g.escaped_list.size").ToNumber() == 2);
  REQUIRE(engine.variables().Get("g.escaped_list.0").ToString() ==
          "one,one");
  REQUIRE(engine.variables().Get("g.escaped_list.1").ToString() ==
          "twothree");
  engine.variables().Set("g.missing_source", Value("unchanged"));
  RuntimeTag missing_source_explode;
  missing_source_explode.name = "var";
  missing_source_explode.attributes["name"] = Value("g.missing_source");
  missing_source_explode.attributes["system"] = Value("explode");
  REQUIRE(engine.DispatchTag(missing_source_explode, false, &explode_error));
  REQUIRE(engine.variables().Get("g.missing_source").ToString() ==
          "unchanged");
  REQUIRE_FALSE(engine.variables().Exists("g.missing_source.size"));
  const auto convert_encoding = [&](const std::string& destination,
                                    const std::string& source,
                                    const char* from, const char* to) {
    RuntimeTag tag;
    tag.name = "var";
    tag.attributes["name"] = Value(destination);
    tag.attributes["system"] = Value("convert_encoding");
    tag.attributes["source"] = Value(source);
    if (from != nullptr) tag.attributes["from"] = Value(from);
    tag.attributes["to"] = Value(to);
    std::string encoding_error;
    REQUIRE(engine.DispatchTag(tag, false, &encoding_error));
    INFO(encoding_error);
  };
  convert_encoding("g.euc_roundtrip", std::string("\xc6\xfc\xcb\xdc", 4),
                   "euc", "utf8");
  convert_encoding("g.jis_roundtrip",
                   std::string("\x1b$BF|K\\\x1b(B", 10), "jis", "utf8");
  convert_encoding("g.auto_sjis", std::string("\x93\xfa\x96\x7b", 4),
                   nullptr, "utf8");
  convert_encoding("g.auto_euc", std::string("\xc6\xfc\xcb\xdc", 4),
                   nullptr, "utf8");
  REQUIRE(engine.variables().Get("g.euc_roundtrip").ToString() == "日本");
  REQUIRE(engine.variables().Get("g.jis_roundtrip").ToString() == "日本");
  REQUIRE(engine.variables().Get("g.auto_sjis").ToString() == "日本");
  REQUIRE(engine.variables().Get("g.auto_euc").ToString() == "日本");
  REQUIRE(engine.variables().Get("g.native_shadowed").ToNumber() == 0);
  REQUIRE(std::count_if(sink.commands.begin(), sink.commands.end(), [](const auto& tag) {
            return tag.name == "caption";
          }) == 1);
  REQUIRE(std::count_if(sink.commands.begin(), sink.commands.end(), [](const auto& tag) {
            return tag.name == "trans";
          }) == 1);
  engine.ResumeInput();
  REQUIRE(engine.Step(100, &error) == ScriptRunState::kExited);
  REQUIRE(engine.variables().Get("g.done").ToNumber() == 1);
  RuntimeTag reset;
  reset.name = "reset";
  std::string dispatch_error;
  REQUIRE(engine.DispatchTag(reset, false, &dispatch_error));
  REQUIRE(engine.state() == ScriptRunState::kRunning);
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForInput);
}

TEST_CASE("Artemis in-game load keeps the root caret after menu cleanup") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-in-game-load-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/ui.iet", R"IET(
    *entry
    [return]
  )IET");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
      function emulateInGameLoadCleanup(e, param)
        -- menu_exit() may issue this defensive return after menu_exit3 has
        -- already removed the optional menu frame. Keep the root caret for
        -- the UI's subsequent call/return unwind.
        e:tag{"return"}
        e:tag{"call", file="system/ui.iet", label="entry"}
      end
    [/lua]
    [calllua function="emulateInGameLoadCleanup"]
    [var name="g.after_in_game_load" data="1"]
    [stop]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  ArtemisScriptEngine engine(&vfs, nullptr);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kStopped);
  INFO(error.file << ":" << error.line << ": " << error.message);
  REQUIRE_FALSE(error);
  REQUIRE(engine.variables().Get("g.after_in_game_load").ToNumber() == 1);
  REQUIRE(engine.stack_depth() == 1u);
}

TEST_CASE("Artemis native mode commands update status and dispatch callbacks") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-modes-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/events.iet", R"IET(
    *auto-in
    [var name="g.auto_in" data="$g.auto_in + 1"]
    [return]
    *auto-out
    [var name="g.auto_out" data="$g.auto_out + 1"]
    [return]
    *skip-in
    [var name="g.skip_in" data="$g.skip_in + 1"]
    [return]
    *skip-out
    [var name="g.skip_out" data="$g.skip_out + 1"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [setonautomodein file="system/events.iet" label="auto-in" call="1"]
    [setonautomodeout file="system/events.iet" label="auto-out" call="1"]
    [setoncommandskipin file="system/events.iet" label="skip-in" call="1"]
    [setoncommandskipout file="system/events.iet" label="skip-out" call="1"]
    [automode allow="1" stopbyclick="1" stopbystop="1" syncse="voice,0"]
    [skip allow="1" unread="1"]
    [var name="s.automodewait" data="10"]
    [exec command="automode" mode="1"]
    [exec command="skip" mode="1"]
    [wait input="2" time="5000"]
    [var name="g.passed_skip_wait" data="1"]
    [exec command="skip" mode="0"]
    @
    [var name="g.passed_auto_wait" data="1"]
    [exec command="automode" mode="0"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_variable("g.passed_skip_wait") == "1");
  REQUIRE(runtime.debug_variable("g.passed_auto_wait") == "0");
  REQUIRE(runtime.debug_variable("g.auto_in") == "1");
  REQUIRE(runtime.debug_variable("g.skip_in") == "1");
  REQUIRE(runtime.debug_variable("g.skip_out") == "1");
  REQUIRE(runtime.debug_variable("s.status.automode") == "1");
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "0");
  REQUIRE(runtime.Tick(9));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.Tick(10));
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
  REQUIRE(runtime.debug_variable("g.passed_auto_wait") == "1");
  REQUIRE(runtime.debug_variable("g.auto_out") == "1");
  REQUIRE(runtime.debug_variable("s.status.automode") == "0");
}

TEST_CASE("Artemis exec ignores empty and unknown native commands") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-exec-noop-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [exec]
    [exec command="future-native-command"]
    [var name="g.after_exec" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.debug_variable("g.after_exec") == "1");
  REQUIRE(runtime.last_error().empty());
}

TEST_CASE("Artemis native command registry covers all three library variants") {
  const auto main = ArtemisScriptEngine::NativeBuiltinCommands(
      ArtemisNativeVariant::kMain);
  const auto compatible = ArtemisScriptEngine::NativeBuiltinCommands(
      ArtemisNativeVariant::kCompatible);
  const auto compatible_v2 = ArtemisScriptEngine::NativeBuiltinCommands(
      ArtemisNativeVariant::kCompatibleV2);

  REQUIRE(main.size() == 151u);
  REQUIRE(compatible.size() == 150u);
  REQUIRE(compatible_v2.size() == 152u);
  REQUIRE(std::is_sorted(main.begin(), main.end()));
  REQUIRE(std::is_sorted(compatible.begin(), compatible.end()));
  REQUIRE(std::is_sorted(compatible_v2.begin(), compatible_v2.end()));
  REQUIRE(std::adjacent_find(main.begin(), main.end()) == main.end());
  REQUIRE(std::adjacent_find(compatible.begin(), compatible.end()) ==
          compatible.end());
  REQUIRE(std::adjacent_find(compatible_v2.begin(), compatible_v2.end()) ==
          compatible_v2.end());

  REQUIRE(ArtemisScriptEngine::IsNativeBuiltinCommand(
      "LyShader", ArtemisNativeVariant::kMain));
  REQUIRE_FALSE(ArtemisScriptEngine::IsNativeBuiltinCommand(
      "lyshader", ArtemisNativeVariant::kCompatible));
  REQUIRE(ArtemisScriptEngine::IsNativeBuiltinCommand(
      "lyshader", ArtemisNativeVariant::kCompatibleV2));
  REQUIRE_FALSE(ArtemisScriptEngine::IsNativeBuiltinCommand(
      "indentmodify", ArtemisNativeVariant::kMain));
  REQUIRE_FALSE(ArtemisScriptEngine::IsNativeBuiltinCommand(
      "indentmodify", ArtemisNativeVariant::kCompatible));
  REQUIRE(ArtemisScriptEngine::IsNativeBuiltinCommand(
      "IndentModify", ArtemisNativeVariant::kCompatibleV2));
}

TEST_CASE("Artemis animedel removes the native animation layer tree") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(64, 64);
  RuntimeTag create;
  create.name = "lyc";
  create.attributes["id"] = Value("7.animation.child");
  create.attributes["color"] = Value("ffffffff");
  create.attributes["width"] = Value(int64_t{8});
  create.attributes["height"] = Value(int64_t{8});
  std::string error;
  REQUIRE(renderer.Execute(create, nullptr, &error));
  const auto created_ids = renderer.layer_ids();
  REQUIRE(std::find(created_ids.begin(), created_ids.end(),
                    "7.animation.child") != created_ids.end());

  RuntimeTag remove;
  remove.name = "animedel";
  remove.attributes["id"] = Value("7.animation");
  REQUIRE(renderer.Execute(remove, nullptr, &error));
  for (const std::string& id : renderer.layer_ids()) {
    REQUIRE(id.rfind("7.animation", 0) != 0);
  }

  ArtemisRuntime runtime;
  RuntimeTag runtime_create = create;
  runtime_create.attributes["id"] = Value("9.animation.child");
  REQUIRE(runtime.Execute(runtime_create, nullptr, &error));
  RuntimeTag click;
  click.name = "setonclick";
  click.attributes["id"] = Value("9.animation.child");
  click.attributes["label"] = Value("stale");
  REQUIRE(runtime.Execute(click, nullptr, &error));
  const auto active_targets = runtime.click_targets();
  REQUIRE(std::any_of(active_targets.begin(), active_targets.end(),
                      [](const auto& target) {
                        return target.id == "9.animation.child";
                      }));
  RuntimeTag runtime_remove = remove;
  runtime_remove.attributes["id"] = Value("9.animation");
  REQUIRE(runtime.Execute(runtime_remove, nullptr, &error));
  REQUIRE(runtime.Execute(runtime_create, nullptr, &error));
  const auto cleared_targets = runtime.click_targets();
  REQUIRE(std::none_of(cleared_targets.begin(), cleared_targets.end(),
                       [](const auto& target) {
                         return target.id == "9.animation.child";
                       }));
}

TEST_CASE("Artemis macrodel removes a library and restores earlier shadows") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-macrodel-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first-macros.iet", R"IET(
    *mark
    [var name="g.mark" data="1"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/second-macros.iet", R"IET(
    *mark
    [var name="g.mark" data="2"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [macroadd file="system/first-macros.iet"]
    [macroadd file="system/second-macros.iet"]
    [mark]
    [macrodel file="system/second-macros.iet"]
    [mark]
    [var name="g.restored" data="$g.mark"]
    [macrodel file="system/first-macros.iet"]
    [mark]
    [stop]
  )IET");

  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  INFO(error.message);
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kStopped);
  REQUIRE(engine.variables().Get("g.mark").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.restored").ToNumber() == 1);
}

TEST_CASE("Artemis goto uses an absolute caret index") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-goto-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet",
                "[var name=\"g.skipped\" data=\"0\"]"
                "[goto index=\"3\"]"
                "[var name=\"g.skipped\" data=\"1\"]"
                "[var name=\"g.landed\" data=\"1\"]"
                "[stop]");
  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  INFO(error.message);
  REQUIRE(engine.Step(100, &error) == ScriptRunState::kStopped);
  REQUIRE(engine.variables().Get("g.skipped").ToNumber() == 0);
  REQUIRE(engine.variables().Get("g.landed").ToNumber() == 1);
}

TEST_CASE("Artemis statusbar forwards native visibility to the host") {
  PlatformCaptureLogger logger;
  ArtemisRuntime runtime(&logger);
  RuntimeTag status;
  status.name = "statusbar";
  status.attributes["visible"] = Value("1");
  std::string error;
  REQUIRE(runtime.Execute(status, nullptr, &error));
  REQUIRE(runtime.debug_variable("s.status.statusbar") == "1");
  REQUIRE(logger.requests.back() ==
          std::make_pair(std::string("status_bar"), std::string("1")));
  status.attributes["visible"] = Value("0");
  REQUIRE(runtime.Execute(status, nullptr, &error));
  REQUIRE(runtime.debug_variable("s.status.statusbar") == "0");
  REQUIRE(logger.requests.back() ==
          std::make_pair(std::string("status_bar"), std::string("0")));
}

TEST_CASE("Artemis label-only native events keep their registration file") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-native-event-source-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [setonautomodein label="auto-in" call="1"]
    [automode allow="1"]
    [call file="system/button.iet" label="run"]
    @
    *auto-in
    [var name="g.auto_callback" data="1"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/button.iet", R"IET(
    *run
    [exec command="automode" mode="1"]
    [return]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_variable("g.auto_callback") == "1");
  REQUIRE(runtime.debug_variable("s.status.automode") == "1");
}

TEST_CASE("Artemis native dialog waits writes results and accepts UTF-8 text") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-dialog-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="0" color="ffff0000" width="320" height="240"]
    [dialog title="Question" message="Continue?" varname="g.answer"]
    [var name="g.after_answer" data="1"]
    [dialog title="Name" message="Enter a name" textfield="g.name" textfieldsize="2"]
    [var name="g.after_name" data="1"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);
  REQUIRE(runtime.script_wait_reason() == "dialog");
  REQUIRE(runtime.dialog_active());
  REQUIRE(runtime.dialog_yes_no());
  REQUIRE_FALSE(runtime.dialog_text_field());
  REQUIRE(runtime.dialog_title() == "Question");
  REQUIRE(runtime.frame()[
      (static_cast<size_t>(120) * 320u + 160u) * 4u] != 255u);

  RuntimeInput pointer;
  pointer.type = RuntimeInputType::kPointerDown;
  pointer.pointer_id = 1;
  pointer.x = 90;
  pointer.y = 180;
  runtime.SendInput(pointer);
  REQUIRE(runtime.dialog_active());
  pointer.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(pointer);
  REQUIRE_FALSE(runtime.dialog_active());
  REQUIRE(runtime.debug_variable("g.answer") == "1");
  REQUIRE(runtime.frame()[0] == 255u);

  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);
  REQUIRE(runtime.dialog_active());
  REQUIRE_FALSE(runtime.dialog_yes_no());
  REQUIRE(runtime.dialog_text_field());
  REQUIRE(runtime.debug_variable("g.after_answer") == "1");

  RuntimeInput text;
  text.type = RuntimeInputType::kText;
  text.codepoint = 0x4f60u;
  runtime.SendInput(text);
  text.codepoint = 'a';
  runtime.SendInput(text);
  text.codepoint = 'b';
  runtime.SendInput(text);
  REQUIRE(runtime.dialog_text() == "你a");

  RuntimeInput key;
  key.type = RuntimeInputType::kKeyDown;
  key.key = 8;
  runtime.SendInput(key);
  REQUIRE(runtime.dialog_text() == "你");
  text.codepoint = 'c';
  runtime.SendInput(text);
  key.key = 13;
  runtime.SendInput(key);
  REQUIRE_FALSE(runtime.dialog_active());
  REQUIRE(runtime.debug_variable("g.name") == "你c");
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.after_name") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
}

TEST_CASE("Artemis native dialog delegates to the platform host like CDialog") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-platform-dialog-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="0" color="ffff0000" width="320" height="240"]
    [dialog title="名前" message="入力してください" textfield="g.name" textfieldsize="2"]
    [exit]
  )IET");

  PlatformCaptureLogger logger;
  ArtemisRuntime runtime(&logger);
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.dialog_active());
  REQUIRE(logger.requests.size() == 1u);
  REQUIRE(logger.requests[0].first == "dialog");
  REQUIRE(logger.requests[0].second.find("text_field=1") != std::string::npos);
  REQUIRE(logger.requests[0].second.find("maximum_characters=2") !=
          std::string::npos);
  // A platform-owned dialog is not composited into the game frame.
  REQUIRE(runtime.frame()[0] == 255u);

  REQUIRE(runtime.CompleteDialog(1, "你ab"));
  REQUIRE_FALSE(runtime.dialog_active());
  REQUIRE(runtime.debug_variable("g.name") == "你a");
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
}

TEST_CASE("Artemis Lua false tag attributes remain omitted") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-false-tag-attribute-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=32
    HEIGHT=24
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function applyOptionalAlpha(e)
      local alpha = false
      e:tag{"lyprop", id="scene", alpha=alpha}
    end
    [/lua]
    [lyc id="scene" color="ff336699" width="32" height="24"]
    [calllua function="applyOptionalAlpha"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.frame()[0] == 0x33u);
  REQUIRE(runtime.frame()[1] == 0x66u);
  REQUIRE(runtime.frame()[2] == 0x99u);
  REQUIRE(runtime.frame()[3] == 0xffu);
}

TEST_CASE("Artemis load does not resurrect a completed native dialog") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-saved-dialog-" +
                      std::to_string(unique))};
  const auto writable = game.path / "writable";
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
    SAVEPATH=savedata
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="scene" color="ff336699" width="320" height="240"]
    [dialog title="Name" message="Enter a name" textfield="g.name" textfieldsize="7"]
    [var name="g.after_name" data="1"]
    @
  )IET");

  ArtemisRuntime runtime;
  runtime.SetWritablePath(writable);
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.dialog_active());
  REQUIRE(runtime.CompleteDialog(1, "Alice"));
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_variable("g.name") == "Alice");

  RuntimeTag save;
  save.name = "save";
  save.attributes["file"] = Value("slot.dat");
  std::string error;
  REQUIRE(runtime.Execute(save, nullptr, &error));
  INFO(error);

  // Model a save emitted by the earlier runtime build. It retained a
  // completed dialog and Lua boolean-false optional attributes in the replay
  // journal.
  std::filesystem::path save_path;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(writable)) {
    if (entry.is_regular_file() && entry.path().filename() == "slot.dat") {
      save_path = entry.path();
      break;
    }
  }
  REQUIRE_FALSE(save_path.empty());
  std::ifstream legacy_input(save_path, std::ios::binary);
  std::vector<uint8_t> legacy_bytes(
      (std::istreambuf_iterator<char>(legacy_input)),
      std::istreambuf_iterator<char>());
  ArtemisStateSnapshot legacy_snapshot;
  REQUIRE(ArtemisStateCodec::Decode(legacy_bytes.data(), legacy_bytes.size(),
                                    &legacy_snapshot, &error));
  RuntimeTag legacy_false_alpha;
  legacy_false_alpha.name = "lyprop";
  legacy_false_alpha.attributes["id"] = Value("scene");
  legacy_false_alpha.attributes["alpha"] = Value(false);
  RuntimeTag legacy_dialog;
  legacy_dialog.name = "dialog";
  legacy_dialog.attributes["title"] = Value("Name");
  legacy_dialog.attributes["message"] = Value("Enter a name");
  legacy_dialog.attributes["textfield"] = Value("g.name");
  auto legacy_state = std::find_if(
      legacy_snapshot.runtime_journal.begin(),
      legacy_snapshot.runtime_journal.end(), [](const RuntimeTag& command) {
        return command.name == "__aether_restore_runtime_state";
      });
  legacy_state = legacy_snapshot.runtime_journal.insert(
      legacy_state, std::move(legacy_false_alpha));
  legacy_snapshot.runtime_journal.insert(std::next(legacy_state),
                                         std::move(legacy_dialog));
  REQUIRE(ArtemisStateCodec::Encode(legacy_snapshot, &legacy_bytes, &error));
  WriteBinaryFile(save_path, legacy_bytes);

  RuntimeTag delete_scene;
  delete_scene.name = "lydel";
  delete_scene.attributes["id"] = Value("scene");
  REQUIRE(runtime.Execute(delete_scene, nullptr, &error));
  REQUIRE(runtime.layer_count() == 0u);

  RuntimeTag load;
  load.name = "load";
  load.attributes["file"] = Value("slot.dat");
  REQUIRE(runtime.Execute(load, nullptr, &error));
  INFO(error);
  REQUIRE_FALSE(runtime.dialog_active());
  REQUIRE(runtime.script_wait_reason() != "dialog");
  REQUIRE(runtime.layer_count() == 1u);
  REQUIRE(runtime.frame()[0] == 0x33u);
  REQUIRE(runtime.frame()[1] == 0x66u);
  REQUIRE(runtime.frame()[2] == 0x99u);
}

TEST_CASE("Artemis keyconfig roles consume native input like CKeyConfig") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-keyconfig-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [automode allow="1" stopbyclick="1"]
    [skip allow="1"]
    [keyconfig role="0" keys="13"]
    [keyconfig role="9" keys="66"]
    [keyconfig role="10" keys="67"]
    [keyconfig role="12" keys="68"]
    [keyconfig role="13" keys="69"]
    @
    [var name="g.after_input" data="1"]
    @
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);

  RuntimeInput input;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.after_input") == "0");

  const auto press = [&](int64_t key) {
    RuntimeInput key_input;
    key_input.type = RuntimeInputType::kKeyDown;
    key_input.key = key;
    runtime.SendInput(key_input);
    key_input.type = RuntimeInputType::kKeyUp;
    runtime.SendInput(key_input);
  };
  press(66);
  REQUIRE(runtime.debug_variable("s.status.automode") == "1");
  press(67);
  REQUIRE(runtime.debug_variable("s.status.automode") == "0");
  press(68);
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "1");
  press(69);
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "0");

  // AetherKiri's host sends VK_CONTROL=17. Android Artemis exposes the same
  // physical key as 140, which is the constructor's default role-14 binding.
  RuntimeInput control;
  control.type = RuntimeInputType::kKeyDown;
  control.key = 17;
  runtime.SendInput(control);
  REQUIRE(runtime.debug_variable("s.status.controlskip") == "1");
  control.type = RuntimeInputType::kKeyUp;
  runtime.SendInput(control);
  REQUIRE(runtime.debug_variable("s.status.controlskip") == "0");

  // Godot 4 encodes Enter as SPECIAL | 5; Artemis scripts use VK_RETURN=13.
  press((int64_t{1} << 24) | 5);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.after_input") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
}

TEST_CASE("Artemis primary click stops command skip before advancing") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-click-stops-skip-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [skip allow="1" unread="1"]
    @
    [var name="g.advanced" data="1"]
    @
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);

  RuntimeTag execute;
  execute.name = "exec";
  execute.attributes["command"] = Value("skip");
  execute.attributes["mode"] = Value("1");
  std::string error;
  REQUIRE(runtime.Execute(execute, nullptr, &error));
  INFO(error);
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "1");

  RuntimeInput pointer;
  pointer.pointer_id = 1;
  pointer.x = 160;
  pointer.y = 120;
  pointer.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(pointer);
  pointer.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(pointer);
  REQUIRE(runtime.Tick(16));

  REQUIRE(runtime.debug_variable("s.status.commandskip") == "0");
  REQUIRE(runtime.debug_variable("g.advanced") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
}

TEST_CASE("Artemis command skip rewinds an existing click wait") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-command-skip-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [skip allow="1" unread="1"]
    @
    [var name="g.after_skip" data="$g.after_skip + 1"]
    [exec command="skip" mode="0"]
    @
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_variable("g.after_skip") == "0");

  RuntimeTag execute;
  execute.name = "exec";
  execute.attributes["command"] = Value("skip");
  execute.attributes["mode"] = Value("1");
  std::string error;
  REQUIRE(runtime.Execute(execute, nullptr, &error));
  INFO(error);
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "1");

  // CArtemis::Execute sees the persistent skip state while dispatching the
  // already-active STATUS_CLICK_WAIT and rewinds it without another key edge.
  REQUIRE(runtime.Tick(16));
  REQUIRE(runtime.debug_variable("g.after_skip") == "1");
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
}

TEST_CASE("Artemis control skip advances at most one at-mark per frame") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-control-skip-pacing-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [skip allow="1" unread="1"]
    @
    [var name="g.page1" data="1"]
    @
    [var name="g.page2" data="1"]
    @
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);

  RuntimeInput control;
  control.type = RuntimeInputType::kKeyDown;
  control.key = 17;
  runtime.SendInput(control);
  REQUIRE(runtime.debug_variable("s.status.controlskip") == "1");

  REQUIRE(runtime.Tick(16));
  REQUIRE(runtime.debug_variable("g.page1") == "1");
  REQUIRE(runtime.debug_variable("g.page2") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);

  REQUIRE(runtime.Tick(16));
  REQUIRE(runtime.debug_variable("g.page2") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);

  control.type = RuntimeInputType::kKeyUp;
  runtime.SendInput(control);
  REQUIRE(runtime.debug_variable("s.status.controlskip") == "0");
  REQUIRE(runtime.Tick(16));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
}

TEST_CASE("Artemis setonpush separates IsDecide from keyrepeat IsPush") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-keyrepeat-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [setonpush key="65" call="1" label="decide"]
    [setonpush key="66" keyrepeat="1" call="1" label="repeat"]
    [stop]
    *decide
    [var name="g.decide" data="$g.decide + 1"]
    [return]
    *repeat
    [var name="g.repeat" data="$g.repeat + 1"]
    [return]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  RuntimeInput input;
  input.type = RuntimeInputType::kKeyDown;
  input.key = 65;
  runtime.SendInput(input);
  REQUIRE(runtime.debug_variable("g.decide") == "0");
  input.type = RuntimeInputType::kKeyUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.decide") == "1");

  input.type = RuntimeInputType::kKeyDown;
  input.key = 66;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.repeat") == "1");
  // Native IsPush is true for both state 1 (down edge) and state 3 (repeat).
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.repeat") == "2");
  input.type = RuntimeInputType::kKeyUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.repeat") == "2");
}

TEST_CASE("Artemis avoid replaces the stage and consumes all but exit role") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-avoid-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");

  ArtemisRenderer avoid_source(nullptr);
  avoid_source.Resize(2, 1);
  RuntimeTag avoid_layer;
  avoid_layer.name = "lyc";
  avoid_layer.attributes["id"] = Value("0");
  avoid_layer.attributes["color"] = Value("ff00ff00");
  avoid_layer.attributes["width"] = Value(int64_t{2});
  avoid_layer.attributes["height"] = Value(int64_t{1});
  std::string error;
  REQUIRE(avoid_source.Execute(avoid_layer, nullptr, &error));
  avoid_source.Update(0);
  std::vector<uint8_t> avoid_png;
  REQUIRE(avoid_source.EncodeFramePng(2, 1, &avoid_png, &error));
  {
    std::ofstream output(game.path / "avoid.png", std::ios::binary);
    output.write(reinterpret_cast<const char*>(avoid_png.data()),
                 static_cast<std::streamsize>(avoid_png.size()));
  }

  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="0" color="ffff0000" width="2" height="1"]
    [avoid file="avoid.png" windowbutton="1"]
    [keyconfig role="15" keys="65"]
    [keyconfig role="16" keys="66"]
    [setonpush key="65" handler="var" name="g.enter_leak" data="1"]
    [setonpush key="67" handler="var" name="g.hidden_leak" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.debug_variable("s.status.avoid") == "0");
  REQUIRE(runtime.frame()[0] == 255);
  REQUIRE(runtime.frame()[1] == 0);

  const auto decide = [&](int64_t key) {
    RuntimeInput input;
    input.key = key;
    input.type = RuntimeInputType::kKeyDown;
    runtime.SendInput(input);
    input.type = RuntimeInputType::kKeyUp;
    runtime.SendInput(input);
  };
  RuntimeInput enter;
  enter.key = 65;
  enter.type = RuntimeInputType::kKeyDown;
  runtime.SendInput(enter);
  REQUIRE(runtime.debug_variable("s.status.avoid") == "0");
  enter.type = RuntimeInputType::kKeyUp;
  runtime.SendInput(enter);
  REQUIRE(runtime.debug_variable("s.status.avoid") == "1");
  REQUIRE(runtime.debug_variable("g.enter_leak") == "0");
  REQUIRE(runtime.frame()[0] == 0);
  REQUIRE(runtime.frame()[1] == 255);

  decide(67);
  REQUIRE(runtime.debug_variable("g.hidden_leak") == "0");
  decide(66);
  REQUIRE(runtime.debug_variable("s.status.avoid") == "0");
  REQUIRE(runtime.frame()[0] == 255);
  REQUIRE(runtime.frame()[1] == 0);
}

TEST_CASE("Artemis hide and backlog roles preserve native status callbacks") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-native-ui-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="80" color="ffff0000" width="2" height="1"]
    [hide allow="1" window="80"]
    [backlog allow="1" hide="80"]
    [keyconfig role="3" keys="65"]
    [keyconfig role="4" keys="66"]
    [keyconfig role="5" keys="67"]
    [keyconfig role="6" keys="68"]
    [setonhidein handler="var" name="g.hide_in" data="1"]
    [setonhideout handler="var" name="g.hide_out" data="1"]
    [setonbacklogin handler="var" name="g.backlog_in" data="1"]
    [setonbacklogout handler="var" name="g.backlog_out" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  const auto decide = [&](int64_t key) {
    RuntimeInput input;
    input.key = key;
    input.type = RuntimeInputType::kKeyDown;
    runtime.SendInput(input);
    input.type = RuntimeInputType::kKeyUp;
    runtime.SendInput(input);
    REQUIRE(runtime.Tick(1));
  };
  const auto finish_fade = [&]() { REQUIRE(runtime.Tick(1000)); };

  decide(65);
  finish_fade();
  REQUIRE(runtime.debug_variable("g.hide_in") == "1");
  REQUIRE(runtime.frame()[3] == 0);
  decide(66);
  finish_fade();
  REQUIRE(runtime.debug_variable("g.hide_out") == "1");
  REQUIRE(runtime.frame()[0] == 255);

  decide(67);
  finish_fade();
  REQUIRE(runtime.debug_variable("g.backlog_in") == "1");
  REQUIRE(runtime.frame()[3] == 0);
  decide(68);
  finish_fade();
  REQUIRE(runtime.debug_variable("g.backlog_out") == "1");
  REQUIRE(runtime.frame()[0] == 255);
}

TEST_CASE("Artemis right click resumes its role without a left layer click") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-right-button-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="button" color="ffffffff" width="100" height="100"]
    [lyevent id="button" type="click" mode="init"
      handler="var" name="g.layer_click" data="1"]
    [keyconfig role="0" keys="2"]
    @
    [var name="g.resumed" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  RuntimeInput input;
  input.type = RuntimeInputType::kPointerDown;
  input.button = 1;
  input.x = 20;
  input.y = 20;
  runtime.SendInput(input);
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.resumed") == "1");
  REQUIRE(runtime.debug_variable("g.layer_click") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis pointer keys and rclick use native key numbers") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-pointer-keys-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [setonpush key="2" handler="var" name="g.right" data="1"]
    [setonpush key="136" handler="var" name="g.wheel_up" data="1"]
    [setonpush key="137" handler="var" name="g.wheel_down" data="1"]
    [rclick allow="1" file="system/rclick.iet"]
    [stop]
  )IET");
  WriteTextFile(game.path / "system/rclick.iet", R"IET(
    [var name="g.rclick_enter" data="$g.rclick_enter + 1"]
    [call file="system/rclick-nested.iet"]
    [var name="g.rclick_fallthrough" data="1"]
    [return]
    *leave
    [var name="g.rclick_leave" data="$g.rclick_leave + 1"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/rclick-nested.iet", R"IET(
    [var name="g.rclick_nested" data="$g.rclick_nested + 1"]
    [stop]
    [return]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  RuntimeInput input;
  input.type = RuntimeInputType::kPointerDown;
  input.button = 1;
  runtime.SendInput(input);
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.right") == "1");

  input = RuntimeInput{};
  input.type = RuntimeInputType::kPointerScroll;
  input.delta_y = 1;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.wheel_up") == "1");
  REQUIRE(runtime.debug_variable("g.wheel_down") == "0");

  input.delta_y = -1;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.wheel_down") == "1");

  input = RuntimeInput{};
  input.type = RuntimeInputType::kBack;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.rclick_enter") == "1");
  REQUIRE(runtime.debug_variable("g.rclick_nested") == "1");
  REQUIRE(runtime.debug_variable("g.rclick_leave") == "0");
  REQUIRE(runtime.script_stack().size() == 3u);
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);

  // While field 7 is active, role 2 unwinds field-8 nested calls and jumps
  // within rclick.iet to *leave instead of starting another menu call.
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.rclick_leave") == "1");
  REQUIRE(runtime.debug_variable("g.rclick_fallthrough") == "0");
  REQUIRE(runtime.script_stack().size() == 1u);
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis dispatches a pointer lyevent before its setonpush edge") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-pointer-event-order-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function pointerEventFilter(e, name, param)
      local frame = e:getFrameNumber()
      if name == "lyevent" and param.type == "click" then
        g_pointer_click_frame = frame
      elseif name == "setonpush" and g_pointer_click_frame == frame then
        e:tag{"var", name="g.key_filtered", data="1"}
        return 1
      end
      return 0
    end
    function installPointerEventFilter(e)
      e:setEventFilter(pointerEventFilter)
    end
    [/lua]
    [calllua function="installPointerEventFilter"]
    [lyc id="button" color="ffffffff" width="100" height="100"]
    [lyevent id="button" type="click" mode="init"
      handler="var" name="g.layer_click" data="1"]
    [setonpush key="1" handler="var" name="g.key_click" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  RuntimeInput input;
  input.x = 20;
  input.y = 20;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.layer_click") == "1");
  REQUIRE(runtime.debug_variable("g.key_filtered") == "1");
  REQUIRE(runtime.debug_variable("g.key_click") == "0");
}

TEST_CASE("Artemis Auto button does not consume its own enabling click") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-auto-button-release-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [automode allow="1" stopbyclick="1"]
    [keyconfig role="10" keys="1"]
    [lyc id="auto" color="ffffffff" width="100" height="100"]
    [lyevent id="auto" type="click" mode="init"
      file="system/events.iet" label="enable" call="1"]
    [stop]
  )IET");
  WriteTextFile(game.path / "system/events.iet", R"IET(
    *enable
    [exec command="automode"]
    [return]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);

  const auto click = [&](double x, double y) {
    RuntimeInput input;
    input.pointer_id = 1;
    input.x = x;
    input.y = y;
    input.type = RuntimeInputType::kPointerDown;
    runtime.SendInput(input);
    REQUIRE(runtime.Tick(1));
    input.type = RuntimeInputType::kPointerUp;
    runtime.SendInput(input);
    REQUIRE(runtime.Tick(1));
  };

  click(20, 20);
  REQUIRE(runtime.debug_variable("s.status.automode") == "1");

  // A later, unowned pointer release still honors stopbyclick normally.
  click(200, 200);
  REQUIRE(runtime.debug_variable("s.status.automode") == "0");
}

TEST_CASE("Artemis skip button does not consume its own enabling click") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-skip-button-release-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [skip allow="1" unread="1"]
    [lyc id="skip" color="ffffffff" width="100" height="100"]
    [lyevent id="skip" type="click" mode="init"
      file="system/events.iet" label="enable" call="1"]
    @
    [var name="g.advanced" data="1"]
    [exec command="skip" mode="0"]
    [stop]
  )IET");
  WriteTextFile(game.path / "system/events.iet", R"IET(
    *enable
    [exec command="skip" mode="1"]
    [return]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);

  RuntimeInput input;
  input.pointer_id = 1;
  input.x = 20;
  input.y = 20;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  // The click callback enables skip before the matching pointer release is
  // dispatched. That release must not immediately turn skip back off; the
  // active @ is therefore rewound in this same frame.
  REQUIRE(runtime.debug_variable("g.advanced") == "1");
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis dispatches a direct touch tap in one frame") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-direct-touch-tap-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="button" color="ffffffff" left="100" top="80"
      width="100" height="80"]
    [lyevent id="button" type="rollover" mode="init"
      handler="var" name="g.rollover" data="1"]
    [lyevent id="button" type="click" mode="init"
      handler="var" name="g.clicked" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));

  // iOS reports a complete tap between two runtime ticks. The first tap at a
  // new location must move the logical pointer, roll over the target, and
  // click it without requiring a second physical tap.
  RuntimeInput input;
  input.pointer_id = 7;
  input.x = 140;
  input.y = 120;
  input.button = 0;
  input.type = RuntimeInputType::kPointerMove;
  runtime.SendInput(input);
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);

  REQUIRE(runtime.debug_variable("g.rollover") == "0");
  REQUIRE(runtime.debug_variable("g.clicked") == "0");
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.rollover") == "1");
  REQUIRE(runtime.debug_variable("g.clicked") == "1");
}

TEST_CASE("Artemis runs a layer click handler before its pointer key callback") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-pointer-handler-order-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function layerClick(e, param)
      g_layer_handler = 1
    end
    function pointerKey(e, param)
      if g_layer_handler == 1 then
        e:tag{"var", name="g.handler_order", data="1"}
      end
    end
    [/lua]
    [lyc id="button" color="ffffffff" width="100" height="100"]
    [lyevent id="button" type="click" mode="init"
      handler="calllua" function="layerClick"]
    [setonpush key="1" handler="calllua" function="pointerKey"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  RuntimeInput input;
  input.x = 20;
  input.y = 20;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.handler_order") == "1");
}

TEST_CASE("Artemis click-wait-out observes the wait reason before resume") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-click-wait-out-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function clickWaitOut(e, param)
      local reason = e:getScriptWaitReason()
      if reason.time then
        e:tag{"var", name="g.wait_reason_visible", data="1"}
      end
    end
    function installWaitHandler(e, param)
      e:setEventHandler{onClickWaitOut="clickWaitOut"}
    end
    [/lua]
    [calllua function="installWaitHandler"]
    [wait time="10000" input="1"]
    [var name="g.after_wait" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  RuntimeInput input;
  input.x = 20;
  input.y = 20;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.wait_reason_visible") == "1");
  REQUIRE(runtime.debug_variable("g.after_wait") == "1");
}

TEST_CASE("Artemis timed wait-out observes the expired wait reason") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-timed-wait-out-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function clickWaitOut(e, param)
      local reason = e:getScriptWaitReason()
      if reason.time then
        e:tag{"var", name="g.wait_reason_visible", data="1"}
      end
    end
    function installWaitHandler(e, param)
      e:setEventHandler{onClickWaitOut="clickWaitOut"}
    end
    [/lua]
    [calllua function="installWaitHandler"]
    [wait time="1" input="1"]
    [var name="g.after_wait" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.Tick(2));
  REQUIRE(runtime.debug_variable("g.wait_reason_visible") == "1");
  REQUIRE(runtime.debug_variable("g.after_wait") == "1");
}

TEST_CASE(
    "Artemis emits wait-out before wait-in when one step replaces a click "
    "wait") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-replaced-click-wait-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function clickWaitIn(e, param)
      g_order = (g_order or "") .. "I"
    end
    function clickWaitOut(e, param)
      local reason = e:getScriptWaitReason()
      if reason.time then
        g_order = (g_order or "") .. "O"
      end
    end
    function installWaitHandlers(e, param)
      e:setEventHandler{
        onClickWaitIn="clickWaitIn",
        onClickWaitOut="clickWaitOut"
      }
    end
    [/lua]
    [calllua function="installWaitHandlers"]
    [wait time="1" input="1"]
    [wait time="10000" input="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.Tick(2));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_lua_variable("g_order") == "OI");
  REQUIRE(runtime.Tick(10001));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.debug_lua_variable("g_order") == "OIO");
}

TEST_CASE("Artemis layer buttons consume a filtered dialogue decide") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-pointer-consume-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function filterMenuButton(e, name, param)
      if name == "lyevent" and param.type == "click" then
        e:tag{"var", name="g.layer_filtered", data="1"}
        return 1
      end
      return 0
    end
    function installMenuButtonFilter(e)
      e:setEventFilter(filterMenuButton)
    end
    [/lua]
    [calllua function="installMenuButtonFilter"]
    [lyc id="menu" color="ffffffff" width="100" height="100"]
    [lyevent id="menu" type="click" mode="init"
      handler="var" name="g.menu_click" data="1"]
    @
    [var name="g.dialogue_advanced" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);

  RuntimeInput input;
  input.x = 20;
  input.y = 20;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  REQUIRE(runtime.debug_variable("g.layer_filtered") == "1");
  REQUIRE(runtime.debug_variable("g.menu_click") == "0");
  REQUIRE(runtime.debug_variable("g.dialogue_advanced") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
}

TEST_CASE("Artemis script modal controls occlude stage input") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-script-modal-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function modalClicked(e, param)
      g_modal_clicked = 1
    end
    function stageClicked(e, param)
      g_stage_clicked = 1
    end
    [/lua]
    [lyc id="600.modal" color="ffffffff" width="320" height="240"]
    [lyevent id="600.modal" type="click" mode="init"
      name="dlg" handler="calllua" function="modalClicked"]
    [lyc id="700.stage" color="ff0000ff" width="320" height="240"]
    [lyevent id="700.stage" type="click" mode="init"
      name="stage" handler="calllua" function="stageClicked"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);

  RuntimeInput input;
  input.pointer_id = 0;
  input.x = 160;
  input.y = 120;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  // The stage layer has the later stack order, but the visible `dlg` event
  // owns the gesture just as CLayer's modal UI dispatcher does. A stale
  // save-slot click must never be delivered underneath a confirmation box.
  REQUIRE(runtime.debug_lua_variable("g_modal_clicked") == "1");
  REQUIRE(runtime.debug_lua_variable("g_stage_clicked") == "0");
}

TEST_CASE("Artemis pointer frame coalesces repeated modal taps") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-pointer-coalesce-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    g_modal_clicked = 0
    g_key_released = 0
    function modalClicked(e, param)
      g_modal_clicked = g_modal_clicked + 1
    end
    function keyReleased(e, param)
      g_key_released = g_key_released + 1
    end
    [/lua]
    [lyc id="600.modal" color="ffffffff" width="320" height="240"]
    [lyevent id="600.modal" type="click" mode="init"
      name="dlg" handler="calllua" function="modalClicked"]
    [setonpush key="1" handler="calllua" function="keyReleased"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);

  RuntimeInput input;
  input.pointer_id = 0;
  input.x = 160;
  input.y = 120;
  input.button = 0;
  for (int i = 0; i < 5; ++i) {
    input.pointer_id = i == 0 ? 0 : 100000;
    input.type = RuntimeInputType::kPointerDown;
    runtime.SendInput(input);
    input.type = RuntimeInputType::kPointerUp;
    runtime.SendInput(input);
  }
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_lua_variable("g_modal_clicked") == "1");
  REQUIRE(runtime.debug_lua_variable("g_key_released") == "1");
}

TEST_CASE("Artemis drops stale pointer releases after script stop") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-stale-pointer-release-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    g_key_released = 0
    function keyReleased(e, param)
      g_key_released = g_key_released + 1
    end
    [/lua]
    [setonpush key="1" handler="calllua" function="keyReleased"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);

  RuntimeInput input;
  input.pointer_id = 0;
  input.x = 160;
  input.y = 120;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.debug_lua_variable("g_key_released") == "0");
}

TEST_CASE("Artemis visual overlays do not occlude retained layer listeners") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-layer-occlusion-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="500.button" color="ffffffff" width="320" height="240"]
    [lyevent id="500.button" type="click" mode="init"
      handler="var" name="g.underlay_clicked" data="1"]
    [lyc id="600.blocker" color="ff000000" width="320" height="240"]
    @
    [var name="g.viewer_advanced" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);

  RuntimeInput input;
  input.x = 160;
  input.y = 120;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  REQUIRE(runtime.debug_variable("g.underlay_clicked") == "1");
  REQUIRE(runtime.debug_variable("g.viewer_advanced") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
}

TEST_CASE("Artemis layer deletion re-enters the retained button under the pointer") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-layer-hover-reentry-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    rollover_count = 0
    function countRollover(e, param)
      rollover_count = rollover_count + 1
    end
    [/lua]
    [lyc id="500.button" color="ffffffff" width="100" height="100"]
    [lyevent id="500.button" type="rollover" mode="init"
      handler="calllua" function="countRollover"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);

  RuntimeInput input;
  input.pointer_id = 0;
  input.x = 20;
  input.y = 20;
  input.type = RuntimeInputType::kPointerMove;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_lua_variable("rollover_count") == "1");

  RuntimeTag overlay;
  overlay.name = "lyc";
  overlay.attributes["id"] = Value("600.viewer");
  overlay.attributes["color"] = Value("ff000000");
  overlay.attributes["width"] = Value(int64_t{320});
  overlay.attributes["height"] = Value(int64_t{240});
  std::string error;
  REQUIRE(runtime.Execute(overlay, nullptr, &error));
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_lua_variable("rollover_count") == "1");

  RuntimeTag unrelated;
  unrelated.name = "lyc";
  unrelated.attributes["id"] = Value("700.unrelated");
  unrelated.attributes["color"] = Value("ffffffff");
  unrelated.attributes["left"] = Value(int64_t{200});
  unrelated.attributes["top"] = Value(int64_t{150});
  unrelated.attributes["width"] = Value(int64_t{20});
  unrelated.attributes["height"] = Value(int64_t{20});
  REQUIRE(runtime.Execute(unrelated, nullptr, &error));
  unrelated.name = "lydel";
  REQUIRE(runtime.Execute(unrelated, nullptr, &error));
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_lua_variable("rollover_count") == "1");

  overlay.name = "lydel";
  overlay.attributes["id"] = Value("600");
  REQUIRE(runtime.Execute(overlay, nullptr, &error));
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_lua_variable("rollover_count") == "2");
}

TEST_CASE("Artemis event reroute buttons preserve the interrupted dialogue") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-pointer-reroute-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function rerouteMenuButton(e)
      e:tag{"return"}
      e:tag{"call", file="system/menu.iet", label="open"}
    end
    [/lua]
    [lyc id="menu" color="ffffffff" width="100" height="100"]
    [lyevent id="menu" type="click" mode="init"
      file="system/button.iet" label="pushed" call="1"
      handler="calllua" function="rerouteMenuButton"]
    @
    [var name="g.dialogue_advanced" data="1"]
    [stop]
  )IET");
  WriteTextFile(game.path / "system/button.iet", R"IET(
    *pushed
    [return]
  )IET");
  WriteTextFile(game.path / "system/menu.iet", R"IET(
    *open
    [var name="g.menu_opened" data="1"]
    [return]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);

  RuntimeInput input;
  input.x = 20;
  input.y = 20;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  REQUIRE(runtime.debug_variable("g.menu_opened") == "1");
  REQUIRE(runtime.debug_variable("g.dialogue_advanced") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
}

TEST_CASE("Artemis consecutive event returns restore the caller caret state") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-event-return-caller-state-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [call file="system/manual.iet"]
    [var name="g.caller_resumed" data="1"]
    [stop]
  )IET");
  WriteTextFile(game.path / "system/manual.iet", R"IET(
    [lua]
    function closeManual(e)
      local stack = e:getScriptStack()
      e:tag{"var", name="g.visible_stack_depth", data=#stack}
      for i=1,#stack-1 do
        e:tag{"return"}
      end
    end
    [/lua]
    [lyc id="guide" color="ffffffff" width="320" height="240"]
    [lyevent id="guide" type="click" mode="init"
      handler="calllua" function="closeManual"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);

  RuntimeInput input;
  input.x = 20;
  input.y = 20;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  REQUIRE(runtime.debug_variable("g.visible_stack_depth") == "3");
  REQUIRE(runtime.debug_variable("g.caller_resumed") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis event route can replace its stopped owner after consecutive Lua returns") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-event-double-return-route-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function returnEmptyStack(e)
      local stack = e:getScriptStack()
      for i=#stack,1,-1 do
        if stack[i].file == "" then
          e:tag{"return"}
        else
          break
        end
      end
    end
    function startClose(e)
      returnEmptyStack(e)
      e:tag{"jump", file="system/close.iet", label="entry"}
    end
    function finishClose(e)
      e:tag{"return"}
      e:tag{"return"}
      e:tag{"calllua", ["function"]="openReplacement"}
    end
    function openReplacement(e)
      e:tag{"jump", file="system/replacement.iet", label="entry"}
    end
    [/lua]
    [lyc id="button" color="ffffffff" width="100" height="100"]
    [lyevent id="button" type="click" mode="init"
      handler="calllua" function="startClose"]
    [stop]
    [var name="g.past_stop" data="1"]
  )IET");
  WriteTextFile(game.path / "system/close.iet", R"IET(
    *entry
    [flip]
    [lyprop id="button" alpha="254"]
    [trans type="1" time="10" input="0"]
    [calllua function="finishClose"]
    [var name="g.past_close" data="1"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/replacement.iet", R"IET(
    *entry
    [var name="g.replacement_opened" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  const bool opened = runtime.Open(game.path);
  INFO(runtime.last_error());
  REQUIRE(opened);
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);

  RuntimeInput input;
  input.x = 20;
  input.y = 20;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);

  REQUIRE(runtime.Tick(10));

  REQUIRE(runtime.debug_variable("g.replacement_opened") == "1");
  REQUIRE(runtime.debug_variable("g.past_close") == "0");
  REQUIRE(runtime.debug_variable("g.past_stop") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis discards reserved commands when jump replaces a frame") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-jump-reserved-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function replaceFrame(e)
      e:enqueueTag{"var", name="g.stale", data="1"}
      e:tag{"jump", label="replacement"}
    end
    [/lua]
    [calllua function="replaceFrame"]
    [exit]
    *replacement
    [var name="g.replacement" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.debug_variable("g.replacement") == "1");
  REQUIRE(runtime.debug_variable("g.stale") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis lyevent preserves callbacks across enable and disable modes") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-events-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="button" color="ffffffff" width="100" height="100"]
    [lyc id="dragbox" color="ffffffff" left="120" width="100" height="100" draggable="1"]
    [lyevent id="button" type="click" mode="init" handler="var" name="g.click" data="1"]
    [lyevent id="button" type="rollover" mode="init" handler="var" name="g.rollover" data="1"]
    [lyevent id="button" type="rollout" mode="init" handler="var" name="g.rollout" data="1"]
    [lyevent id="dragbox" type="dragin" mode="init" handler="var" name="g.dragin" data="1"]
    [lyevent id="dragbox" type="drag" mode="init" handler="var" name="g.drag" data="1"]
    [lyevent id="dragbox" type="dragout" mode="init" handler="var" name="g.dragout" data="1"]
    [lyevent id="button" type="click" mode="disable"]
    [lyevent id="button" type="click" mode="enable"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  RuntimeInput input;
  input.pointer_id = 7;
  input.type = RuntimeInputType::kPointerMove;
  input.x = 20;
  input.y = 20;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerMove;
  input.x = 200;
  input.y = 200;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  input.x = 140;
  input.y = 20;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerMove;
  input.x = 150;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  REQUIRE(runtime.debug_variable("g.rollover") == "1");
  REQUIRE(runtime.debug_variable("g.rollout") == "1");
  REQUIRE(runtime.debug_variable("g.dragin") == "1");
  REQUIRE(runtime.debug_variable("g.drag") == "1");
  REQUIRE(runtime.debug_variable("g.dragout") == "1");
  REQUIRE(runtime.debug_variable("g.click") == "1");
}

TEST_CASE("Artemis event transitions before its queued handler and restores stop") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-event-order-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="button" color="ffffffff" width="100" height="100"]
    [lyevent id="button" type="click" mode="init" handler="var"
      name="g.handler" data="7" file="system/event.iet" label="entry" call="1"]
    [stop]
    [var name="g.past_stop" data="1"]
  )IET");
  WriteTextFile(game.path / "system/event.iet", R"IET(
    *entry
    [var name="g.target_saw_handler" data="$g.handler"]
    [return]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  RuntimeInput input;
  input.x = 20;
  input.y = 20;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));

  REQUIRE(runtime.debug_variable("g.handler") == "7");
  REQUIRE(runtime.debug_variable("g.target_saw_handler") == "7");
  REQUIRE(runtime.debug_variable("g.past_stop") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis call after returning an event gets a fresh caret status") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-return-call-transition-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
    function closeFromStoppedEvent(e)
      e:tag{"return"}
      e:tag{"call", file="system/close.iet", label="entry"}
    end
    function captureCloseStatus(e)
      e:tag{"var", name="g.close_status", data=e:getScriptStatus()}
    end
    [/lua]
    [lyc id="button" color="ffffffff" width="100" height="100"]
    [lyevent id="button" type="click" mode="init"
      handler="calllua" function="closeFromStoppedEvent"]
    [stop]
    [var name="g.past_stop" data="1"]
  )IET");
  WriteTextFile(game.path / "system/close.iet", R"IET(
    *entry
    [flip]
    [lyprop id="button" alpha="254"]
    [trans type="1" time="10" input="0"]
    [calllua function="captureCloseStatus"]
    [var name="g.close_finished" data="1"]
    [return]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);

  RuntimeInput input;
  input.x = 20;
  input.y = 20;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);

  REQUIRE(runtime.Tick(10));
  REQUIRE(runtime.debug_variable("g.close_status") == "0");
  REQUIRE(runtime.debug_variable("g.close_finished") == "1");
  REQUIRE(runtime.debug_variable("g.past_stop") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis Lua script status changes the native execution state") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-script-status-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
      function nativeEventFilter(e, param)
        e:tag{"var", name="g.status_seen", data=e:getScriptStatus()}
        if e:getScriptStatus() == 3 then
          e:setScriptStatus(0)
          e:tag{"var", name="g.filter_resumed", data="1"}
          return 1
        end
        return 0
      end
      function installNativeEventFilter(e, param)
        e:setEventFilter(nativeEventFilter)
      end
    [/lua]
    [calllua function="installNativeEventFilter"]
    [stop]
    [var name="g.past_stop" data="1"]
    @
    [var name="g.past_input" data="1"]
    [wait time="10" input="2"]
    [var name="g.past_time" data="1"]
    [exit]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kStopped);
  REQUIRE(engine.ScriptStatus() == 3);

  bool handled = false;
  REQUIRE(engine.FireEvent("lyevent", {}, &handled, nullptr));
  REQUIRE(handled);
  REQUIRE(engine.variables().Get("g.status_seen").ToNumber() == 3);
  REQUIRE(engine.variables().Get("g.filter_resumed").ToNumber() == 1);
  REQUIRE(engine.state() == ScriptRunState::kRunning);
  REQUIRE(engine.ScriptStatus() == 0);

  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForInput);
  REQUIRE(engine.ScriptStatus() == 1);
  REQUIRE(engine.variables().Get("g.past_stop").ToNumber() == 1);

  // Native save/load pages use status 5 while their overlay owns input. The
  // closing decide rewinds to the status that was active before the page.
  engine.SetScriptStatus(5);
  REQUIRE(engine.state() == ScriptRunState::kWaitingForExternal);
  REQUIRE(engine.ScriptStatus() == 5);
  engine.RewindStatus();
  REQUIRE(engine.state() == ScriptRunState::kWaitingForInput);
  REQUIRE(engine.ScriptStatus() == 1);

  engine.ResumeInput();
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForTime);
  REQUIRE(engine.ScriptStatus() == 4);
  // Native Execute keeps waiting while deadline >= Now and releases on the
  // first later frame.
  engine.AdvanceTime(11);
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kExited);
  REQUIRE(engine.ScriptStatus() == 14);
  REQUIRE(engine.variables().Get("g.past_input").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.past_time").ToNumber() == 1);
}

TEST_CASE("Artemis CommandWait click status also expires on its native timer") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-click-wait-timer-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=180
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [wait time="0" input="1"]
    [var name="g.past_zero_click_wait" data="1"]
    [wait time="0" input="0"]
    [var name="g.past_zero_time_wait" data="1"]
    [wait time="100" input="1"]
    [var name="g.past_resumed_click_wait" data="1"]
    [exit]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));

  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForInput);
  REQUIRE(engine.ScriptStatus() == 1);
  REQUIRE(engine.ScriptWaitReasons().count("time") == 1u);
  REQUIRE(engine.variables().Get("g.past_zero_click_wait").ToNumber() == 0);

  engine.AdvanceTime(1);
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForTime);
  REQUIRE(engine.ScriptStatus() == 4);
  REQUIRE(engine.variables().Get("g.past_zero_click_wait").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.past_zero_time_wait").ToNumber() == 0);

  engine.AdvanceTime(1);
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForInput);
  REQUIRE(engine.variables().Get("g.past_zero_time_wait").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.past_resumed_click_wait").ToNumber() == 0);

  engine.ResumeInput();
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kExited);
  REQUIRE(engine.variables().Get("g.past_resumed_click_wait").ToNumber() == 1);
}

TEST_CASE("Artemis at-mark does not inherit an interrupted click-wait timer") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-atmark-independent-wait-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=180
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [wait time="100" input="1"]
    [exit]
  )IET");
  WriteTextFile(game.path / "system/event.iet", R"IET(
    *entry
    @
    [var name="g.past_atmark" data="1"]
    [exit]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForInput);
  REQUIRE(engine.ScriptWaitReasons().count("time") == 1u);

  RuntimeTag event;
  event.attributes["file"] = Value("system/event.iet");
  event.attributes["label"] = Value("entry");
  event.attributes["call"] = Value(int64_t{0});
  REQUIRE(engine.DispatchEvent(event));
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForInput);
  REQUIRE(engine.ScriptWaitReasons().count("time") == 0u);

  engine.AdvanceTime(200);
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForInput);
  REQUIRE(engine.variables().Get("g.past_atmark").ToNumber() == 0);
}


TEST_CASE("Artemis queues layer events during external waits in native order") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-event-wait-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="first" color="ffffffff" width="100" height="100"]
    [lyc id="second" color="ffffffff" left="120" width="100" height="100"]
    [lyevent id="first" type="click" mode="init"
      file="system/first-event.iet" label="entry" call="1"]
    [lyevent id="second" type="click" mode="init"
      file="system/second-event.iet" label="entry" call="1"]
    [flip]
    [lyprop id="first" alpha="254"]
    [trans type="1" time="100" input="0"]
    [var name="g.after_transition" data="1"]
    [stop]
  )IET");
  WriteTextFile(game.path / "system/first-event.iet", R"IET(
    *entry
    [var name="g.order" data="$g.order * 10 + 1"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/second-event.iet", R"IET(
    *entry
    [var name="g.order" data="$g.order * 10 + 2"]
    [return]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);
  RuntimeInput input;
  input.type = RuntimeInputType::kPointerDown;
  input.x = 20;
  input.y = 20;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(0));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(0));
  input.type = RuntimeInputType::kPointerDown;
  input.x = 140;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(0));
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.Tick(0));

  REQUIRE(runtime.debug_variable("g.order") == "0");
  REQUIRE(runtime.debug_variable("g.after_transition") == "0");
  REQUIRE(runtime.Tick(100));
  REQUIRE(runtime.debug_variable("g.order") == "12");
  REQUIRE(runtime.debug_variable("g.after_transition") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis transition completion rewinds an interrupted event caret") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-event-rewind-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="g.main_resumed" data="1"]
    [exit]
  )IET");
  WriteTextFile(game.path / "system/event.iet", R"IET(
    *entry
    [var name="g.event_ran" data="1"]
    [return]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  engine.BeginExternalWait("transition");

  RuntimeTag event;
  event.attributes["file"] = Value("system/event.iet");
  event.attributes["label"] = Value("entry");
  event.attributes["call"] = Value("1");
  REQUIRE(engine.DispatchEvent(event));
  REQUIRE(engine.state() == ScriptRunState::kRunning);
  REQUIRE(engine.ResumeExternalWait("transition"));

  REQUIRE(engine.Step(100, &error) == ScriptRunState::kExited);
  INFO(error.file << ":" << error.line << ": " << error.message);
  REQUIRE_FALSE(error);
  REQUIRE(engine.variables().Get("g.event_ran").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.main_resumed").ToNumber() == 1);
}

TEST_CASE("Artemis transition completion rewinds a waiting event caret") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-underlying-transition-waiting-event-" +
       std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="g.main_resumed" data="1"]
    [exit]
  )IET");
  WriteTextFile(game.path / "system/event.iet", R"IET(
    *entry
    [var name="g.event_resumed" data="1"]
    [return]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  engine.BeginExternalWait("transition");

  RuntimeTag event;
  event.attributes["file"] = Value("system/event.iet");
  event.attributes["label"] = Value("entry");
  event.attributes["call"] = Value("1");
  REQUIRE(engine.DispatchEvent(event));
  // A nested ADV callback can publish a new input wait while the transition
  // it started is still active. Completion owns this live event caret, so it
  // must be rewound to RUN and allowed to return to the interrupted scenario.
  engine.BeginScenarioTextWait("transition", true);
  REQUIRE(engine.state() == ScriptRunState::kWaitingForInput);
  REQUIRE(engine.ResumeExternalWait("transition"));
  REQUIRE(engine.state() == ScriptRunState::kRunning);

  REQUIRE(engine.Step(100, &error) == ScriptRunState::kExited);
  INFO(error.file << ":" << error.line << ": " << error.message);
  REQUIRE_FALSE(error);
  REQUIRE(engine.variables().Get("g.event_resumed").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.main_resumed").ToNumber() == 1);
}

TEST_CASE("Artemis external transition restores an input wait after nested UI") {
  // Menu scripts temporarily replace a dialogue input wait with an external
  // transition, then publish a fresh input wait before the transition
  // callback returns. The callback must restore the original input state
  // instead of using the nested native status (which would leave STATUS 2
  // waiting forever with no external reason).
  ArtemisScriptEngine engine(nullptr, nullptr);
  engine.BeginScenarioTextWait("input", true);
  REQUIRE(engine.state() == ScriptRunState::kWaitingForInput);
  engine.BeginExternalWait("transition");
  REQUIRE(engine.state() == ScriptRunState::kWaitingForExternal);
  engine.BeginScenarioTextWait("transition", true);
  REQUIRE(engine.state() == ScriptRunState::kWaitingForInput);
  REQUIRE(engine.ResumeExternalWait("transition"));
  REQUIRE(engine.state() == ScriptRunState::kWaitingForInput);
  REQUIRE(engine.ScriptWaitReason() == "input");
}

TEST_CASE("Artemis underlying transition does not resume a stopped event caret") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-underlying-transition-stopped-event-" +
       std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="g.main_resumed" data="1"]
    [exit]
  )IET");
  WriteTextFile(game.path / "system/event.iet", R"IET(
    *entry
    [stop]
    [var name="g.past_event_stop" data="1"]
    [return]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  engine.BeginExternalWait("transition");

  RuntimeTag event;
  event.attributes["file"] = Value("system/event.iet");
  event.attributes["label"] = Value("entry");
  event.attributes["call"] = Value("1");
  REQUIRE(engine.DispatchEvent(event));
  REQUIRE(engine.Step(100, &error) == ScriptRunState::kStopped);

  // The completed transition belongs to the caret interrupted by the event.
  // Its snapshot must rewind to RUN, while the live event caret remains at
  // STOP until a real decide input resumes it.
  REQUIRE(engine.ResumeExternalWait("transition"));
  REQUIRE(engine.state() == ScriptRunState::kStopped);
  REQUIRE(engine.Step(100, &error) == ScriptRunState::kStopped);
  REQUIRE(engine.variables().Get("g.past_event_stop").ToNumber() == 0);
  REQUIRE(engine.variables().Get("g.main_resumed").ToNumber() == 0);
}

TEST_CASE("Artemis event transition restores an interrupted stopped status") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-stopped-event-rewind-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [stop]
    [var name="g.main_resumed" data="1"]
    [exit]
  )IET");
  WriteTextFile(game.path / "system/event.iet", R"IET(
    *entry
    [var name="g.event_finished" data="1"]
    [return]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kStopped);
  REQUIRE(engine.ScriptStatus() == 3);

  RuntimeTag event;
  event.attributes["file"] = Value("system/event.iet");
  event.attributes["label"] = Value("entry");
  event.attributes["call"] = Value("1");
  REQUIRE(engine.DispatchEvent(event));

  // StackIn saved the interrupted STOP caret and initialized the live event
  // caret with STATUS_RUN. The event's SetStatus(2) therefore remembers RUN,
  // and RewindStatus restores RUN so the event can finish. StackOut restores
  // the saved STOP only after the event returns.
  engine.BeginExternalWait("transition");
  REQUIRE(engine.ScriptStatus() == 2);
  REQUIRE(engine.ResumeExternalWait("transition"));
  REQUIRE(engine.ScriptStatus() == 0);
  REQUIRE(engine.state() == ScriptRunState::kRunning);

  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kStopped);
  INFO(error.file << ":" << error.line << ": " << error.message);
  REQUIRE_FALSE(error);
  REQUIRE(engine.variables().Get("g.event_finished").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.main_resumed").ToNumber() == 0);
}

TEST_CASE("Artemis event caret keeps its stopped snapshot across a zero wait") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-stopped-event-zero-wait-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [stop]
    [var name="g.main_resumed" data="1"]
    [exit]
  )IET");
  WriteTextFile(game.path / "system/event.iet", R"IET(
    *entry
    [call file="system/inner.iet" label="entry"]
    [var name="g.event_finished" data="1"]
    [return]
  )IET");
  WriteTextFile(game.path / "system/inner.iet", R"IET(
    *entry
    [wait time="0" input="0"]
    [return]
  )IET");

  ArtemisVfs vfs;
  PfError mount_error;
  REQUIRE(vfs.Mount(game.path, {}, &mount_error));
  RecordingCommandSink sink;
  ArtemisScriptEngine engine(&vfs, &sink);
  ScriptEngineError error;
  REQUIRE(engine.Boot("WINDOWS", &error));
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kStopped);

  RuntimeTag event;
  event.attributes["file"] = Value("system/event.iet");
  event.attributes["label"] = Value("entry");
  event.attributes["call"] = Value("1");
  REQUIRE(engine.DispatchEvent(event));

  // The Extra-page path performs a transition while the title screen is
  // stopped, then executes wt() (wait time=0) before its nested event carets
  // return.  Both waits may change the live caret status, but StackOut must
  // restore the immutable STOP snapshot captured by StackIn.
  engine.BeginExternalWait("transition");
  REQUIRE(engine.ResumeExternalWait("transition"));
  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kWaitingForTime);
  REQUIRE(engine.ScriptStatus() == 4);
  engine.AdvanceTime(1);

  REQUIRE(engine.Step(1000, &error) == ScriptRunState::kStopped);
  INFO(error.file << ":" << error.line << ": " << error.message);
  REQUIRE_FALSE(error);
  REQUIRE(engine.ScriptStatus() == 3);
  REQUIRE(engine.variables().Get("g.event_finished").ToNumber() == 1);
  REQUIRE(engine.variables().Get("g.main_resumed").ToNumber() == 0);
}

TEST_CASE("Artemis E-mote surface publishes its first configured frame atomically") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(8, 8);
  std::string error;

  renderer.EnsureEmoteLayer("hero");
  REQUIRE(renderer.HasEmoteLayer("hero"));

  RuntimeTag position;
  position.name = "lyprop";
  position.attributes["id"] = Value("hero");
  position.attributes["left"] = Value(int64_t{3});
  position.attributes["top"] = Value(int64_t{2});
  REQUIRE(renderer.Execute(position, nullptr, &error));

  auto image = std::make_shared<RgbaImage>();
  image->width = 2;
  image->height = 2;
  image->pixels.assign(16u, 0xffu);
  renderer.SetEmoteFrame("hero", image);

  double left = 0;
  double top = 0;
  double width = 0;
  double height = 0;
  REQUIRE(renderer.GetLayerBounds(
      "hero", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(3));
  REQUIRE(top == Catch::Approx(2));
  REQUIRE(width == Catch::Approx(2));
  REQUIRE(height == Catch::Approx(2));

  // Replacing a same-id native player must not expose an empty surface while
  // Lua configures the replacement proxy. Its first configured frame swaps in
  // during the following runtime update.
  renderer.EnsureEmoteLayer("hero");
  renderer.Update(0);
  const auto& retained = renderer.frame();
  REQUIRE(renderer.width() == 8);
  REQUIRE(renderer.height() == 8);
  const size_t pixel = (2u * renderer.width() + 3u) * 4u;
  REQUIRE(pixel + 3u < retained.size());
  REQUIRE(retained[pixel + 3u] == 0xffu);
}

TEST_CASE("Artemis alpha bounds preserve transparent margins and interior holes") {
  for (const uint32_t width : {1u, 15u, 16u, 17u, 32u, 67u}) {
    RgbaImage image;
    image.width = width;
    image.height = 3;
    image.pixels.assign(width * 3u * 4u, 255);
    image.AnalyzeAlpha();
    REQUIRE(image.alpha_opaque);
    REQUIRE(image.alpha_right == width);
    REQUIRE(image.alpha_bottom == 3u);

    const size_t middle = width + width / 2;
    image.pixels[middle * 4 + 3] = 127;
    image.AnalyzeAlpha();
    REQUIRE_FALSE(image.alpha_opaque);
    REQUIRE(image.alpha_right == width);
    REQUIRE(image.alpha_bottom == 3u);

    // Transparent pixels may have nonzero RGB values.
    for (size_t alpha = 3; alpha < image.pixels.size(); alpha += 4) {
      image.pixels[alpha] = 0;
    }
    image.AnalyzeAlpha();
    REQUIRE(image.alpha_bounds_known);
    REQUIRE_FALSE(image.alpha_opaque);
    REQUIRE(image.alpha_right == 0u);
    REQUIRE(image.alpha_bottom == 0u);
    image.pixels[middle * 4 + 3] = 1;
    image.AnalyzeAlpha();
    REQUIRE(image.alpha_left == width / 2);
    REQUIRE(image.alpha_right == width / 2 + 1);
    REQUIRE(image.alpha_top == 1u);
    REQUIRE(image.alpha_bottom == 2u);
  }
}

TEST_CASE("Artemis E-mote cropped frames retain full-canvas coordinates") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(8, 8);
  std::string error;

  renderer.EnsureEmoteLayer("hero");
  RuntimeTag position;
  position.name = "lyprop";
  position.attributes["id"] = Value("hero");
  position.attributes["left"] = Value(int64_t{1});
  position.attributes["top"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(position, nullptr, &error));

  auto image = std::make_shared<RgbaImage>();
  image->width = 2;
  image->height = 2;
  image->canvas_width = 8;
  image->canvas_height = 8;
  image->origin_x = 3;
  image->origin_y = 2;
  image->alpha_bounds_known = true;
  image->alpha_opaque = true;
  image->alpha_right = 2;
  image->alpha_bottom = 2;
  image->pixels.assign(16u, 0xffu);
  renderer.SetEmoteFrame("hero", image);
  renderer.Update(0);

  const auto& frame = renderer.frame();
  const auto alpha_at = [&](uint32_t x, uint32_t y) {
    return frame[(static_cast<size_t>(y) * renderer.width() + x) * 4u + 3u];
  };
  REQUIRE(alpha_at(3, 2) == 0u);
  REQUIRE(alpha_at(4, 3) == 0xffu);
  REQUIRE(alpha_at(5, 4) == 0xffu);
  REQUIRE(alpha_at(6, 5) == 0u);

  double left = 0;
  double top = 0;
  double width = 0;
  double height = 0;
  REQUIRE(renderer.GetLayerBounds("hero", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(1));
  REQUIRE(top == Catch::Approx(1));
  REQUIRE(width == Catch::Approx(8));
  REQUIRE(height == Catch::Approx(8));
}

TEST_CASE("Artemis scaled E-mote samples match the general compositor") {
  auto image = std::make_shared<RgbaImage>();
  image->width = 3;
  image->height = 2;
  image->canvas_width = 5;
  image->canvas_height = 4;
  image->origin_x = 1;
  image->origin_y = 1;
  image->alpha_premultiplied = true;
  image->pixels = {0, 0, 0, 0, 64, 64, 64, 128, 16, 16, 16, 255,
                   8, 8, 8, 32, 0, 0, 0, 0, 255, 255, 255, 255};
  image->AnalyzeAlpha();
  const auto render = [&](int left, bool mirrored, bool grayscale) {
    ArtemisRenderer renderer(nullptr);
    renderer.Resize(16, 12);
    renderer.SetEmoteFrame("hero", image);
    RuntimeTag transform;
    transform.name = "lyprop";
    transform.attributes = {{"id", Value("hero")}, {"left", Value(int64_t{left})},
                            {"top", Value(int64_t{1})}, {"xscale", Value(int64_t{175})},
                            {"yscale", Value(int64_t{150})},
                            {"reversex", Value(static_cast<int64_t>(mirrored))},
                            {"grayscale", Value(static_cast<int64_t>(grayscale))}};
    std::string error;
    REQUIRE(renderer.Execute(transform, nullptr, &error));
    renderer.Update(0);
    return renderer.frame();
  };
  // Grayscale leaves these samples unchanged and exercises the general
  // transform and blend path, including for fully offscreen placements.
  for (int left : {-40, -2, 5, 12, 40}) {
    for (bool mirrored : {false, true}) {
      const auto pixels = render(left, mirrored, false);
      REQUIRE(pixels == render(left, mirrored, true));
      if (left == 5 && !mirrored) {
        REQUIRE(std::count(pixels.begin(), pixels.end(), uint8_t{128}) > 0);
      }
    }
  }
}

TEST_CASE("Artemis GPU E-mote crops retain full-canvas coordinates") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(8, 8);
  std::string error;

  renderer.EnsureEmoteLayer("hero");
  RuntimeTag position;
  position.name = "lyprop";
  position.attributes["id"] = Value("hero");
  position.attributes["left"] = Value(int64_t{1});
  position.attributes["top"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(position, nullptr, &error));

  ArtemisEmoteGpuFrame gpu_frame;
  gpu_frame.texture = 1;
  gpu_frame.lifetime = std::make_shared<int>(1);
  gpu_frame.flipped_y = true;
  gpu_frame.metadata.canvas_width = 8;
  gpu_frame.metadata.canvas_height = 8;
  gpu_frame.metadata.frame_left = 3;
  gpu_frame.metadata.frame_top = 2;
  gpu_frame.metadata.frame_width = 2;
  gpu_frame.metadata.frame_height = 2;
  renderer.SetEmoteGpuFrame("hero", std::move(gpu_frame));

  ArtemisGpuCompositionPlan plan;
  REQUIRE(renderer.BuildGpuCompositionPlan(&plan));
  REQUIRE(plan.entries.size() == 1u);
  const auto& entry = plan.entries.front();
  REQUIRE(entry.gpu_frame.valid());
  REQUIRE(entry.destination[0].x == Catch::Approx(4));
  REQUIRE(entry.destination[0].y == Catch::Approx(3));
  REQUIRE(entry.destination[5].x == Catch::Approx(6));
  REQUIRE(entry.destination[5].y == Catch::Approx(5));
  REQUIRE(entry.source[0].x == Catch::Approx(0));
  REQUIRE(entry.source[0].y == Catch::Approx(2));
  REQUIRE(entry.source[5].x == Catch::Approx(2));
  REQUIRE(entry.source[5].y == Catch::Approx(0));
}

TEST_CASE("Artemis GPU E-mote texture replacement keeps cached plan geometry") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1920, 1080);

  ArtemisEmoteGpuFrame first;
  first.texture = 101;
  first.lifetime = std::make_shared<int>(1);
  first.flipped_y = true;
  first.metadata.alpha_premultiplied = true;
  first.metadata.canvas_width = 1920;
  first.metadata.canvas_height = 1080;
  first.metadata.frame_left = 200;
  first.metadata.frame_top = 0;
  first.metadata.frame_width = 900;
  first.metadata.frame_height = 1080;
  first.metadata.texture_width = 900;
  first.metadata.texture_height = 1080;
  renderer.SetEmoteGpuFrame("character", first);

  ArtemisGpuCompositionPlan initial;
  REQUIRE(renderer.BuildGpuCompositionPlan(&initial));
  REQUIRE(initial.entries.size() == 1u);
  REQUIRE(initial.entries[0].gpu_frame.texture == 101u);

  ArtemisEmoteGpuFrame second = first;
  second.texture = 202;
  second.lifetime = std::make_shared<int>(2);
  renderer.SetEmoteGpuFrame("character", second);

  ArtemisGpuCompositionPlan updated;
  REQUIRE(renderer.BuildGpuCompositionPlan(&updated));
  REQUIRE(updated.entries.size() == 1u);
  REQUIRE(updated.entries[0].gpu_frame.texture == 202u);
  for (size_t point = 0; point < 6u; ++point) {
    REQUIRE(updated.entries[0].destination[point].x ==
            initial.entries[0].destination[point].x);
    REQUIRE(updated.entries[0].destination[point].y ==
            initial.entries[0].destination[point].y);
    REQUIRE(updated.entries[0].source[point].x ==
            initial.entries[0].source[point].x);
    REQUIRE(updated.entries[0].source[point].y ==
            initial.entries[0].source[point].y);
  }
}

TEST_CASE("Artemis GPU E-mote ignores hidden layered message surfaces") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1920, 1080);
  VariableStore variables;
  std::string error;

  RuntimeTag change;
  change.name = "chgmsg";
  change.attributes["id"] = Value("choice.hidden");
  change.attributes["layered"] = Value("1");
  REQUIRE(renderer.Execute(change, &variables, &error));

  RuntimeTag font;
  font.name = "font";
  font.attributes["stack"] = Value("0");
  font.attributes["visible"] = Value(int64_t{0});
  REQUIRE(renderer.Execute(font, &variables, &error));

  RuntimeTag print;
  print.name = "print";
  // An empty print still materializes the message surface without requiring
  // a VFS-backed font in this focused renderer test.
  print.attributes["data"] = Value("");
  REQUIRE(renderer.Execute(print, &variables, &error));

  ArtemisEmoteGpuFrame gpu_frame;
  gpu_frame.texture = 101;
  gpu_frame.lifetime = std::make_shared<int>(1);
  gpu_frame.metadata.canvas_width = 1920;
  gpu_frame.metadata.canvas_height = 1080;
  gpu_frame.metadata.frame_width = 1920;
  gpu_frame.metadata.frame_height = 1080;
  renderer.SetEmoteGpuFrame("character", std::move(gpu_frame));

  ArtemisGpuCompositionPlan plan;
  REQUIRE(renderer.BuildGpuCompositionPlan(&plan));
  REQUIRE(renderer.gpu_plan_reject_reason().empty());
  REQUIRE(plan.entries.size() == 1u);
  REQUIRE(plan.entries.front().gpu_frame.valid());
}

TEST_CASE("Artemis GPU E-mote keeps the complete plan during surface barriers") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1920, 1080);

  ArtemisEmoteGpuFrame left;
  left.texture = 101;
  left.lifetime = std::make_shared<int>(1);
  left.metadata.canvas_width = 1920;
  left.metadata.canvas_height = 1080;
  left.metadata.frame_width = 1920;
  left.metadata.frame_height = 1080;
  renderer.SetEmoteGpuFrame("character.left", left);

  ArtemisEmoteGpuFrame right = left;
  right.texture = 202;
  right.lifetime = std::make_shared<int>(2);
  renderer.SetEmoteGpuFrame("character.right", right);

  ArtemisGpuCompositionPlan complete;
  REQUIRE(renderer.BuildGpuCompositionPlan(&complete));
  REQUIRE(complete.entries.size() == 2u);

  renderer.BeginSurfaceBarrierStage();
  renderer.DeleteEmoteFrame("character.right");

  ArtemisEmoteGpuFrame advanced = left;
  advanced.texture = 303;
  advanced.lifetime = std::make_shared<int>(3);
  renderer.SetEmoteGpuFrame("character.left", advanced);

  ArtemisGpuCompositionPlan held;
  REQUIRE(renderer.BuildGpuCompositionPlan(&held));
  REQUIRE(held.entries.size() == 2u);
  // Refresh is all-or-nothing: the incomplete replacement stage must expose
  // neither the advanced left frame nor a missing right frame.
  REQUIRE(held.entries[0].gpu_frame.texture == 101u);
  REQUIRE(held.entries[1].gpu_frame.texture == 202u);
}

TEST_CASE("Artemis GPU E-mote retires its final cached transition layer") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1920, 1080);
  std::string error;

  ArtemisEmoteGpuFrame character;
  character.texture = 101;
  character.lifetime = std::make_shared<int>(1);
  character.metadata.canvas_width = 1920;
  character.metadata.canvas_height = 1080;
  character.metadata.frame_width = 1920;
  character.metadata.frame_height = 1080;
  renderer.SetEmoteGpuFrame("character", character, 1);

  ArtemisGpuCompositionPlan initial;
  REQUIRE(renderer.BuildGpuCompositionPlan(&initial));
  REQUIRE(initial.entries.size() == 1u);

  renderer.DeleteEmoteFrame("character");
  RuntimeTag event_cg;
  event_cg.name = "lyc";
  event_cg.attributes["id"] = Value("event");
  event_cg.attributes["color"] = Value("ff0000ff");
  event_cg.attributes["width"] = Value(int64_t{1920});
  event_cg.attributes["height"] = Value(int64_t{1080});
  REQUIRE(renderer.Execute(event_cg, nullptr, &error));

  RuntimeTag transition;
  transition.name = "trans";
  transition.attributes["type"] = Value(int64_t{1});
  transition.attributes["time"] = Value(int64_t{100});
  REQUIRE(renderer.Execute(transition, nullptr, &error));
  REQUIRE(renderer.transition_active());
  REQUIRE(renderer.gpu_emote_frame_count() == 0u);

  ArtemisGpuCompositionPlan retired;
  REQUIRE_FALSE(renderer.BuildGpuCompositionPlan(&retired));
  REQUIRE(renderer.gpu_plan_reject_reason() ==
          "transition_without_live_gpu_frame");
}

TEST_CASE("Artemis GPU E-mote holds the cached plan for a pending replacement") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1920, 1080);

  ArtemisEmoteGpuFrame old_frame;
  old_frame.texture = 101;
  old_frame.lifetime = std::make_shared<int>(1);
  old_frame.metadata.canvas_width = 1920;
  old_frame.metadata.canvas_height = 1080;
  old_frame.metadata.frame_width = 1920;
  old_frame.metadata.frame_height = 1080;
  renderer.SetEmoteGpuFrame("character", old_frame, 1);

  ArtemisGpuCompositionPlan initial;
  REQUIRE(renderer.BuildGpuCompositionPlan(&initial));
  REQUIRE(initial.entries.size() == 1u);

  // A same-id replacement removes the old layer before the new SDK surface
  // publishes its first frame. The complete old plan must remain visible in
  // this gap instead of exposing a transparent/default-pose CPU frame.
  renderer.BeginSurfaceBarrierStage();
  renderer.DeleteEmoteFrame("character");
  renderer.EnsureEmoteLayer("character");

  ArtemisGpuCompositionPlan held;
  REQUIRE(renderer.BuildGpuCompositionPlan(&held));
  REQUIRE(held.entries.size() == 1u);
  REQUIRE(held.entries.front().gpu_frame.texture == 101u);

  ArtemisEmoteGpuFrame new_frame = old_frame;
  new_frame.texture = 202;
  new_frame.lifetime = std::make_shared<int>(2);
  renderer.SetEmoteGpuFrame("character", new_frame, 2);
  renderer.CommitSurfaceBarrierStage();

  ArtemisGpuCompositionPlan replacement;
  REQUIRE(renderer.BuildGpuCompositionPlan(&replacement));
  REQUIRE(replacement.entries.size() == 2u);
  REQUIRE(replacement.entries[0].gpu_frame.texture == 202u);
  REQUIRE(replacement.entries[1].gpu_frame.texture == 101u);
}

TEST_CASE("Artemis GPU E-mote holds the cache for a published replacement id") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1920, 1080);

  ArtemisEmoteGpuFrame old_frame;
  old_frame.texture = 301;
  old_frame.lifetime = std::make_shared<int>(3);
  old_frame.metadata.canvas_width = 1920;
  old_frame.metadata.canvas_height = 1080;
  old_frame.metadata.frame_width = 1920;
  old_frame.metadata.frame_height = 1080;
  renderer.SetEmoteGpuFrame("old-character", old_frame, 1);

  ArtemisGpuCompositionPlan initial;
  REQUIRE(renderer.BuildGpuCompositionPlan(&initial));
  REQUIRE(initial.entries.size() == 1u);

  // Some scripts use a new layer id for a face-difference replacement. The
  // replacement may publish its first GPU frame before the transition is
  // sampled, while the cached plan still refers to the retired id.
  renderer.BeginSurfaceBarrierStage();
  renderer.DeleteEmoteFrame("old-character");
  ArtemisEmoteGpuFrame new_frame = old_frame;
  new_frame.texture = 302;
  new_frame.lifetime = std::make_shared<int>(4);
  renderer.SetEmoteGpuFrame("new-character", new_frame, 2);

  ArtemisGpuCompositionPlan held;
  REQUIRE(renderer.BuildGpuCompositionPlan(&held));
  REQUIRE(held.entries.size() == 1u);
  REQUIRE(held.entries.front().gpu_frame.texture == 301u);

  renderer.CommitSurfaceBarrierStage();
  ArtemisGpuCompositionPlan replacement;
  REQUIRE(renderer.BuildGpuCompositionPlan(&replacement));
  REQUIRE(replacement.entries.size() == 1u);
  REQUIRE(replacement.entries.front().gpu_frame.texture == 302u);
}

TEST_CASE("Artemis event CG commands use the native reservation contract") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(4, 2);
  std::string error;

  RuntimeTag reserve;
  reserve.name = "イベントCG予約";
  reserve.attributes["id"] = Value("overlay");
  REQUIRE(renderer.Execute(reserve, nullptr, &error));

  RuntimeTag show;
  show.name = "イベントCG";
  show.attributes["id"] = Value("overlay");
  show.attributes["color"] = Value("white");
  show.attributes["alpha"] = Value(int64_t{128});
  REQUIRE(renderer.Execute(show, nullptr, &error));
  REQUIRE(renderer.layer_count() == 1u);

  RuntimeTag clear;
  clear.name = "イベントCG予約";
  clear.attributes["deleteid"] = Value("overlay");
  REQUIRE(renderer.Execute(clear, nullptr, &error));
  REQUIRE(renderer.layer_count() == 0u);
}

TEST_CASE("Artemis surface barriers retain the frame displayed before reset") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(2, 1);
  VariableStore variables;
  std::string error;

  RuntimeTag green;
  green.name = "lyc";
  green.attributes["id"] = Value("background");
  green.attributes["color"] = Value("ff00ff00");
  green.attributes["width"] = Value(int64_t{2});
  green.attributes["height"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(green, &variables, &error));
  renderer.Update(0);
  renderer.CaptureHostPresentedFrame();
  const std::vector<uint8_t> displayed = renderer.frame();

  RuntimeTag reset;
  reset.name = "reset";
  REQUIRE(renderer.Execute(reset, &variables, &error));
  REQUIRE(renderer.frame() != displayed);

  // Save restoration and event jumps can reset the writable stage before the
  // first uncached CommandLyc is discovered. That reset is part of the same
  // native script frame and must never become host-visible.
  renderer.BeginSurfaceBarrierStage();
  REQUIRE(renderer.frame() == displayed);
}

TEST_CASE(
    "Artemis surface barriers keep the writable stage hidden until evolution") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(2, 1);
  VariableStore variables;
  std::string error;

  const auto solid = [](const std::string& color) {
    RuntimeTag layer;
    layer.name = "lyc";
    layer.attributes["id"] = Value("background");
    layer.attributes["color"] = Value(color);
    layer.attributes["width"] = Value(int64_t{2});
    layer.attributes["height"] = Value(int64_t{1});
    return layer;
  };
  RuntimeTag flip;
  flip.name = "flip";
  REQUIRE(renderer.Execute(solid("ffff0000"), &variables, &error));
  REQUIRE(renderer.Execute(flip, &variables, &error));
  renderer.CaptureHostPresentedFrame();
  const std::vector<uint8_t> displayed = renderer.frame();
  REQUIRE(displayed ==
          std::vector<uint8_t>{255u, 0u, 0u, 255u,
                               255u, 0u, 0u, 255u});

  // An uncached image load completes behind the synchronous surface barrier.
  // Its decoded replacement belongs to CLayerSet::GetNextWritable and must
  // remain invisible throughout a script wait before the following trans.
  renderer.BeginSurfaceBarrierStage();
  REQUIRE(renderer.Execute(solid("ff0000ff"), &variables, &error));
  renderer.CommitSurfaceBarrierStage(false);
  REQUIRE(renderer.frame() == displayed);
  renderer.Update(1000);
  REQUIRE(renderer.frame() == displayed);

  RuntimeTag transition;
  transition.name = "trans";
  transition.attributes["type"] = Value(int64_t{1});
  transition.attributes["time"] = Value(int64_t{100});
  REQUIRE(renderer.Execute(transition, &variables, &error));
  REQUIRE(renderer.frame() == displayed);
  renderer.Update(50);
  REQUIRE(renderer.frame()[0] == Catch::Approx(128).margin(1));
  REQUIRE(renderer.frame()[2] == Catch::Approx(128).margin(1));
  renderer.Update(50);
  REQUIRE(renderer.frame() ==
          std::vector<uint8_t>{0u, 0u, 255u, 255u,
                               0u, 0u, 255u, 255u});
}

TEST_CASE("Artemis runtime compacts long chronological layer journals") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-journal-compaction-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", "[stop]\n");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  VariableStore variables;
  std::string error;

  RuntimeTag layer;
  layer.name = "lyc";
  layer.attributes["id"] = Value("scene");
  layer.attributes["color"] = Value("ffffffff");
  layer.attributes["width"] = Value(int64_t{2});
  layer.attributes["height"] = Value(int64_t{1});
  REQUIRE(runtime.Execute(layer, &variables, &error));

  RuntimeTag properties;
  properties.name = "lyprop";
  properties.attributes["id"] = Value("scene");
  for (int64_t index = 0; index < 5000; ++index) {
    properties.attributes["alpha"] = Value(index % 256);
    REQUIRE(runtime.Execute(properties, &variables, &error));
  }
  REQUIRE(runtime.runtime_journal_size() < 4096u);

  Value memory;
  REQUIRE(runtime.EngineOperation("saveToMemory", {}, &memory, &error));
  ArtemisRuntime restored;
  REQUIRE(restored.Open(game.path));
  Value ignored;
  REQUIRE(restored.EngineOperation("loadFromMemory", {memory}, &ignored,
                                   &error));
  RuntimeTag query;
  query.name = "var";
  query.attributes["system"] = Value("get_layer_info");
  query.attributes["name"] = Value("g.scene");
  query.attributes["id"] = Value("scene");
  REQUIRE(restored.Execute(query, &variables, &error));
  REQUIRE(variables.Get("g.scene.alpha").ToNumber() == 4999 % 256);
}

TEST_CASE("Artemis runtime font journal compaction is a fixed point") {
  std::vector<RuntimeTag> journal;
  RuntimeTag select;
  select.name = "chgmsg";
  select.attributes["id"] = Value("basefont.font01");
  select.attributes["stack"] = Value("0");
  journal.push_back(select);

  RuntimeTag base;
  base.name = "font";
  base.attributes["stack"] = Value("0");
  base.attributes["size"] = Value(int64_t{20});
  journal.push_back(base);
  for (int64_t size : {21, 22, 23}) {
    RuntimeTag pushed = base;
    pushed.attributes["stack"] = Value("1");
    pushed.attributes["size"] = Value(size);
    journal.push_back(std::move(pushed));
  }

  size_t compacted_font_count = 0;
  for (int cycle = 0; cycle < 8; ++cycle) {
    std::vector<RuntimeTag> compacted;
    std::string error;
    REQUIRE(ArtemisStateCodec::CompactRuntimeJournal(
        journal, &compacted, &error));
    INFO("compaction cycle: " << cycle);
    INFO("compacted commands: " << compacted.size());

    std::string current_message;
    std::vector<std::string> message_stack;
    size_t font_depth = 0;
    size_t font_count = 0;
    for (const RuntimeTag& tag : compacted) {
      const std::string& command = tag.name;
      if (command == "chgmsg") {
        const auto stack = tag.attributes.find("stack");
        if (stack == tag.attributes.end() || stack->second.ToString() != "0") {
          message_stack.push_back(current_message);
        }
        const auto id = tag.attributes.find("id");
        current_message =
            id == tag.attributes.end() ? std::string() : id->second.ToString();
      } else if (command == "/chgmsg") {
        if (!message_stack.empty()) {
          current_message = std::move(message_stack.back());
          message_stack.pop_back();
        }
      } else if (current_message == "basefont.font01" &&
                 command == "fontinit") {
        font_depth = 0;
      } else if (current_message == "basefont.font01" &&
                 command == "font") {
        ++font_count;
        const auto stack = tag.attributes.find("stack");
        if (stack == tag.attributes.end() || stack->second.ToBoolean()) {
          ++font_depth;
        }
      } else if (current_message == "basefont.font01" &&
                 command == "/font" && font_depth != 0) {
        --font_depth;
      }
    }
    REQUIRE(font_depth == 3u);
    if (cycle == 0) {
      compacted_font_count = font_count;
    } else {
      REQUIRE(font_count == compacted_font_count);
    }
    REQUIRE(compacted.size() < 32u);
    journal = std::move(compacted);
  }
}

TEST_CASE("Artemis GPU E-mote replacement cross-fades on the GPU") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1920, 1080);

  ArtemisEmoteGpuFrame old_frame;
  old_frame.texture = 101;
  old_frame.lifetime = std::make_shared<int>(1);
  old_frame.metadata.canvas_width = 1920;
  old_frame.metadata.canvas_height = 1080;
  old_frame.metadata.frame_width = 1920;
  old_frame.metadata.frame_height = 1080;
  renderer.SetEmoteGpuFrame("character", old_frame, 1);

  ArtemisGpuCompositionPlan initial;
  REQUIRE(renderer.BuildGpuCompositionPlan(&initial));
  REQUIRE(initial.entries.size() == 1u);

  renderer.BeginSurfaceBarrierStage();
  renderer.DeleteEmoteFrame("character");
  ArtemisEmoteGpuFrame new_frame = old_frame;
  new_frame.texture = 202;
  new_frame.lifetime = std::make_shared<int>(2);
  renderer.SetEmoteGpuFrame("character", new_frame, 2);
  renderer.CommitSurfaceBarrierStage();

  ArtemisGpuCompositionPlan started;
  REQUIRE(renderer.BuildGpuCompositionPlan(&started));
  REQUIRE(started.entries.size() == 2u);
  REQUIRE(started.entries[0].gpu_frame.texture == 202u);
  REQUIRE(started.entries[0].opacity == Catch::Approx(1.0f));
  REQUIRE(started.entries[1].gpu_frame.texture == 101u);
  REQUIRE(started.entries[1].opacity == Catch::Approx(1.0f));

  renderer.Update(60);
  ArtemisGpuCompositionPlan halfway;
  REQUIRE(renderer.BuildGpuCompositionPlan(&halfway));
  REQUIRE(halfway.entries.size() == 2u);
  REQUIRE(halfway.entries[0].gpu_frame.texture == 202u);
  REQUIRE(halfway.entries[0].opacity == Catch::Approx(1.0f));
  REQUIRE(halfway.entries[1].gpu_frame.texture == 101u);
  REQUIRE(halfway.entries[1].opacity == Catch::Approx(0.5f));

  renderer.Update(60);
  ArtemisGpuCompositionPlan completed;
  REQUIRE(renderer.BuildGpuCompositionPlan(&completed));
  REQUIRE(completed.entries.size() == 1u);
  REQUIRE(completed.entries[0].gpu_frame.texture == 202u);
  REQUIRE(completed.entries[0].opacity == Catch::Approx(1.0f));
}

TEST_CASE("Artemis GPU E-mote uses its logical canvas before layer scaling") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(8, 8);
  std::string error;

  renderer.EnsureEmoteLayer("hero");
  RuntimeTag transform;
  transform.name = "lyprop";
  transform.attributes["id"] = Value("hero");
  transform.attributes["xscale"] = Value(int64_t{50});
  transform.attributes["yscale"] = Value(int64_t{50});
  REQUIRE(renderer.Execute(transform, nullptr, &error));

  ArtemisEmoteGpuFrame gpu_frame;
  gpu_frame.texture = 1;
  gpu_frame.lifetime = std::make_shared<int>(1);
  gpu_frame.flipped_y = true;
  gpu_frame.metadata.canvas_width = 16;
  gpu_frame.metadata.canvas_height = 16;
  gpu_frame.metadata.frame_left = 2;
  gpu_frame.metadata.frame_top = 10;
  gpu_frame.metadata.frame_width = 4;
  gpu_frame.metadata.frame_height = 4;
  renderer.SetEmoteGpuFrame("hero", std::move(gpu_frame));

  ArtemisGpuCompositionPlan plan;
  REQUIRE(renderer.BuildGpuCompositionPlan(&plan));
  REQUIRE(plan.entries.size() == 1u);
  const auto& entry = plan.entries.front();
  REQUIRE(entry.destination[0].x == Catch::Approx(1));
  REQUIRE(entry.destination[0].y == Catch::Approx(5));
  REQUIRE(entry.destination[5].x == Catch::Approx(3));
  REQUIRE(entry.destination[5].y == Catch::Approx(7));
  REQUIRE(entry.source[0].x == Catch::Approx(0));
  REQUIRE(entry.source[0].y == Catch::Approx(4));
  REQUIRE(entry.source[5].x == Catch::Approx(4));
  REQUIRE(entry.source[5].y == Catch::Approx(0));
}

TEST_CASE("Artemis GPU E-mote flattens an opaque unmasked intermediate group") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(8, 8);
  std::string error;

  RuntimeTag group;
  group.name = "lyprop";
  group.attributes["id"] = Value("stage");
  group.attributes["intermediate_render"] = Value("1");
  REQUIRE(renderer.Execute(group, nullptr, &error));

  renderer.EnsureEmoteLayer("stage.hero");
  ArtemisEmoteGpuFrame gpu_frame;
  gpu_frame.texture = 1;
  gpu_frame.lifetime = std::make_shared<int>(1);
  gpu_frame.metadata.canvas_width = 8;
  gpu_frame.metadata.canvas_height = 8;
  gpu_frame.metadata.frame_width = 8;
  gpu_frame.metadata.frame_height = 8;
  renderer.SetEmoteGpuFrame("stage.hero", std::move(gpu_frame));

  REQUIRE(renderer.CanPresentGpuEmote("stage.hero"));
  ArtemisGpuCompositionPlan plan;
  REQUIRE(renderer.BuildGpuCompositionPlan(&plan));
  REQUIRE(plan.entries.size() == 1u);
  REQUIRE(plan.entries.front().gpu_frame.valid());
}

TEST_CASE("Artemis GPU E-mote keeps masked intermediate groups on CPU") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(8, 8);
  std::string error;

  RuntimeTag group;
  group.name = "lyprop";
  group.attributes["id"] = Value("stage");
  group.attributes["intermediate_render"] = Value("1");
  group.attributes["alpha"] = Value(int64_t{128});
  REQUIRE(renderer.Execute(group, nullptr, &error));

  renderer.EnsureEmoteLayer("stage.hero");
  REQUIRE_FALSE(renderer.CanPresentGpuEmote("stage.hero"));
}

TEST_CASE("Artemis layers use native number-string sibling order") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1, 1);
  const auto create = [&](const std::string& id, const std::string& color) {
    RuntimeTag layer;
    layer.name = "lyc";
    layer.attributes["id"] = Value(id);
    layer.attributes["color"] = Value(color);
    layer.attributes["width"] = Value(int64_t{1});
    layer.attributes["height"] = Value(int64_t{1});
    std::string error;
    REQUIRE(renderer.Execute(layer, nullptr, &error));
  };

  create("2", "ffffffff");
  create("500.10", "ff00ff00");
  create("500.2", "ff0000ff");
  renderer.Update(0);
  // SLessNumberString compares wholly numeric sibling names through atoi, so
  // 500.10 stays above 500.2 regardless of their creation order.
  REQUIRE(renderer.frame() == std::vector<uint8_t>{0u, 255u, 0u, 255u});

  RuntimeTag remove_ui;
  remove_ui.name = "lydel";
  remove_ui.attributes["id"] = Value("500");
  std::string error;
  REQUIRE(renderer.Execute(remove_ui, nullptr, &error));
  create("1.0", "ffff0000");
  renderer.Update(0);
  REQUIRE(renderer.frame() == std::vector<uint8_t>{255u, 255u, 255u, 255u});

  // A child renders after its own parent, while root 2 remains above root 1
  // according to the same comparator.
  create("2.1", "ff00ff00");
  renderer.Update(0);
  REQUIRE(renderer.frame() == std::vector<uint8_t>{0u, 255u, 0u, 255u});
}

TEST_CASE("Artemis background replacement stays below the message window") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1, 1);
  const auto create = [&](const std::string& id, const std::string& color) {
    RuntimeTag layer;
    layer.name = "lyc";
    layer.attributes["id"] = Value(id);
    layer.attributes["color"] = Value(color);
    layer.attributes["width"] = Value(int64_t{1});
    layer.attributes["height"] = Value(int64_t{1});
    std::string error;
    REQUIRE(renderer.Execute(layer, nullptr, &error));
  };

  create("0.1", "ff0000ff");
  create("80.0.0", "ff00ff00");
  renderer.Update(0);
  REQUIRE(renderer.frame() == std::vector<uint8_t>{0u, 255u, 0u, 255u});

  // Scenario background macros delete and recreate root 0 after system/msg
  // has initialized root 80. Native CLayerSet ordering keeps 80 above 0.
  create("0.1", "ffff0000");
  renderer.Update(0);
  REQUIRE(renderer.root_layer_order() ==
          std::vector<std::string>{"0", "80"});
  REQUIRE(renderer.frame() == std::vector<uint8_t>{0u, 255u, 0u, 255u});
}

TEST_CASE("Artemis save codec preserves legacy root order metadata") {
  const auto layer = [](const std::string& id, const std::string& color) {
    RuntimeTag tag;
    tag.name = "lyc";
    tag.attributes["id"] = Value(id);
    tag.attributes["color"] = Value(color);
    tag.attributes["width"] = Value(int64_t{1});
    tag.attributes["height"] = Value(int64_t{1});
    return tag;
  };

  ArtemisStateSnapshot snapshot;
  snapshot.runtime_journal.push_back(layer("2", "ffffffff"));
  snapshot.runtime_journal.push_back(layer("500.1", "ff00ff00"));
  RuntimeTag remove_menu;
  remove_menu.name = "lydel";
  remove_menu.attributes["id"] = Value("500");
  snapshot.runtime_journal.push_back(remove_menu);
  snapshot.runtime_journal.push_back(layer("1.0", "ffff0000"));
  RuntimeTag runtime_state;
  runtime_state.name = "__aether_restore_runtime_state";
  runtime_state.attributes["root_layer_order"] = Value("2,1");
  snapshot.runtime_journal.push_back(runtime_state);

  std::vector<uint8_t> encoded;
  std::string error;
  REQUIRE(ArtemisStateCodec::Encode(snapshot, &encoded, &error));
  ArtemisStateSnapshot decoded;
  REQUIRE(ArtemisStateCodec::Decode(encoded.data(), encoded.size(), &decoded,
                                    &error));
  const auto restored_state = std::find_if(
      decoded.runtime_journal.begin(), decoded.runtime_journal.end(),
      [](const RuntimeTag& tag) {
        return tag.name == "__aether_restore_runtime_state";
      });
  REQUIRE(restored_state != decoded.runtime_journal.end());
  REQUIRE(restored_state->attributes.at("root_layer_order").ToString() ==
          "2,1");

  std::vector<RuntimeTag> compacted;
  REQUIRE(ArtemisStateCodec::CompactRuntimeJournal(
      snapshot.runtime_journal, &compacted, &error));
  const auto compacted_state = std::find_if(
      compacted.begin(), compacted.end(), [](const RuntimeTag& tag) {
        return tag.name == "__aether_restore_runtime_state";
      });
  REQUIRE(compacted_state != compacted.end());
  REQUIRE(compacted_state->attributes.at("root_layer_order").ToString() ==
          "2,1");

}

TEST_CASE("Artemis composites premultiplied E-mote frames without darkening") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1, 1);

  auto background = std::make_shared<RgbaImage>();
  background->width = 1;
  background->height = 1;
  background->pixels = {20u, 40u, 200u, 255u};
  renderer.SetVideoFrame("00_background", background, true);

  auto emote = std::make_shared<RgbaImage>();
  emote->width = 1;
  emote->height = 1;
  emote->alpha_bounds_known = true;
  emote->alpha_premultiplied = true;
  emote->alpha_right = 1;
  emote->alpha_bottom = 1;
  // Straight RGB is approximately (199, 50, 0); the SDK surface stores it
  // premultiplied by alpha 128.
  emote->pixels = {100u, 25u, 0u, 128u};
  renderer.SetEmoteFrame("10_hero", emote);
  renderer.Update(0);

  const auto& frame = renderer.frame();
  REQUIRE(frame.size() == 4u);
  REQUIRE(frame[0] == 110u);
  REQUIRE(frame[1] == 45u);
  REQUIRE(frame[2] == 100u);
  REQUIRE(frame[3] == 255u);

  // The public stage buffer remains straight-alpha even when no opaque layer
  // precedes the SDK surface.
  ArtemisRenderer transparent(nullptr);
  transparent.Resize(1, 1);
  transparent.SetEmoteFrame("hero", emote);
  transparent.Update(0);
  const auto& transparent_frame = transparent.frame();
  REQUIRE(transparent_frame[0] == 199u);
  REQUIRE(transparent_frame[1] == 50u);
  REQUIRE(transparent_frame[2] == 0u);
  REQUIRE(transparent_frame[3] == 128u);
}

TEST_CASE("Artemis E-mote dirty updates clear the previous character bounds") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(8, 8);
  renderer.EnsureEmoteLayer("hero");

  const auto make_frame = [](int origin_x, int origin_y,
                             uint8_t red, uint8_t green) {
    auto image = std::make_shared<RgbaImage>();
    image->width = 2;
    image->height = 2;
    image->canvas_width = 8;
    image->canvas_height = 8;
    image->origin_x = origin_x;
    image->origin_y = origin_y;
    image->alpha_bounds_known = true;
    image->alpha_opaque = true;
    image->alpha_right = 2;
    image->alpha_bottom = 2;
    image->pixels.resize(16u);
    for (size_t offset = 0; offset < image->pixels.size(); offset += 4u) {
      image->pixels[offset] = red;
      image->pixels[offset + 1u] = green;
      image->pixels[offset + 3u] = 0xffu;
    }
    return image;
  };
  const auto pixel = [&renderer](uint32_t x, uint32_t y, uint32_t channel) {
    return renderer.frame()[
        (static_cast<size_t>(y) * renderer.width() + x) * 4u + channel];
  };

  renderer.SetEmoteFrame("hero", make_frame(1, 1, 0xffu, 0u));
  renderer.Update(0);
  REQUIRE(pixel(1, 1, 0) == 0xffu);
  REQUIRE(pixel(1, 1, 3) == 0xffu);

  // The replacement moves to a disjoint rectangle. Partial composition must
  // include both rectangles so stale eyes, mouths, or blush layers cannot
  // remain for one frame at the old character position.
  renderer.SetEmoteFrame("hero", make_frame(5, 5, 0u, 0xffu));
  renderer.Update(0);
  REQUIRE(pixel(1, 1, 3) == 0u);
  REQUIRE(pixel(5, 5, 0) == 0u);
  REQUIRE(pixel(5, 5, 1) == 0xffu);
  REQUIRE(pixel(5, 5, 3) == 0xffu);
}

TEST_CASE("Artemis message and backlog queries preserve native tag format") {
  ArtemisRenderer renderer(nullptr);
  VariableStore variables;
  std::string error;

  RuntimeTag change;
  change.name = "chgmsg";
  change.attributes["id"] = Value("adv");
  REQUIRE(renderer.Execute(change, &variables, &error));

  RuntimeTag link_state;
  link_state.name = "linkdisable";
  REQUIRE(renderer.Execute(link_state, &variables, &error));
  REQUIRE_FALSE(renderer.links_enabled());
  link_state.name = "linkenable";
  REQUIRE(renderer.Execute(link_state, &variables, &error));
  REQUIRE(renderer.links_enabled());

  RuntimeTag font_init;
  font_init.name = "fontinit";
  REQUIRE(renderer.Execute(font_init, &variables, &error));
  RuntimeTag font;
  font.name = "font";
  font.attributes["size"] = Value(int64_t{24});
  font.attributes["face"] = Value("name,with,commas");
  REQUIRE(renderer.Execute(font, &variables, &error));
  RuntimeTag print;
  print.name = "print";
  // CommandPrint's native parameter["data"] lookup materializes an empty
  // value even when a multilingual filter deliberately suppresses a block.
  // get_message_tags must therefore return a replayable print,data, tag
  // rather than a bare print that makes tagFilters.print call string.find
  // with nil during scenarioRePrint.
  REQUIRE(renderer.Execute(print, &variables, &error));

  RuntimeTag query;
  query.name = "var";
  query.attributes["name"] = Value("message.tags");
  query.attributes["system"] = Value("get_message_tags");
  query.attributes["id"] = Value("adv");
  query.attributes["allfont"] = Value(int64_t{0});
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("message.tags.size").ToNumber() == 3);
  REQUIRE(variables.Get("message.tags.0").ToString() == "fontinit");
  REQUIRE(variables.Get("message.tags.1").ToString() ==
          "font,face,name\\,with\\,commas,size,24");
  REQUIRE(variables.Get("message.tags.2").ToString() == "print,data,");

  query.attributes["name"] = Value("message.allfont");
  query.attributes["allfont"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("message.allfont.size").ToNumber() == 5);
  const std::string serialized_default =
      variables.Get("message.allfont.0").ToString();
  const std::string serialized_current =
      variables.Get("message.allfont.1").ToString();
  REQUIRE(serialized_default.rfind("font,left,50,top,50,width,700,height,500,"
                                   "entirealpha,255,", 0) == 0);
  REQUIRE(serialized_current.find(",shadow,0,outline,0,rubysize,12,"
                                  "rubyshadow,0,rubyoutline,0,") !=
          std::string::npos);
  REQUIRE(serialized_current.find(",face,name,with,commas,rubyface,") !=
          std::string::npos);
  REQUIRE(serialized_current.find(",anchorcenter,1,visible,1,vertical,0,"
                                  "hung,1,layermode,normal,align,left,style,") !=
          std::string::npos);

  query.attributes["name"] = Value("message.size");
  query.attributes["system"] = Value("get_message_size");
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("message.size").ToNumber() == 1);

  RuntimeTag rp;
  rp.name = "rp";
  rp.attributes["backlog"] = Value(int64_t{0});
  REQUIRE(renderer.Execute(rp, &variables, &error));
  query.attributes["name"] = Value("backlog.size");
  query.attributes["system"] = Value("get_backlog_size");
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("backlog.size").ToNumber() == 0);

  REQUIRE(renderer.Execute(print, &variables, &error));
  rp.attributes.clear();
  REQUIRE(renderer.Execute(rp, &variables, &error));
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("backlog.size").ToNumber() == 1);

  query.attributes["name"] = Value("backlog.tags");
  query.attributes["system"] = Value("get_backlog_tags");
  query.attributes["page"] = Value(int64_t{0});
  query.attributes["allfont"] = Value(int64_t{0});
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("backlog.tags.size").ToNumber() == 1);
  REQUIRE(variables.Get("backlog.tags.0").ToString() == "print,data,");

  RuntimeTag backlog;
  backlog.name = "backlog";
  backlog.attributes["clear"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(backlog, &variables, &error));
  query.attributes.clear();
  query.attributes["name"] = Value("backlog.size");
  query.attributes["system"] = Value("get_backlog_size");
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("backlog.size").ToNumber() == 0);

  // CommandWritebacklog is independent from rp's per-command backlog flag.
  RuntimeTag write_backlog;
  write_backlog.name = "writebacklog";
  write_backlog.attributes["mode"] = Value("0");
  REQUIRE(renderer.Execute(write_backlog, &variables, &error));
  REQUIRE(renderer.Execute(print, &variables, &error));
  REQUIRE(renderer.Execute(rp, &variables, &error));
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("backlog.size").ToNumber() == 0);

  // The native test is a literal string comparison with "0", not a general
  // boolean conversion.  Even "false" therefore enables backlog writing.
  write_backlog.attributes["mode"] = Value("false");
  REQUIRE(renderer.Execute(write_backlog, &variables, &error));
  REQUIRE(renderer.Execute(print, &variables, &error));
  REQUIRE(renderer.Execute(rp, &variables, &error));
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("backlog.size").ToNumber() == 1);
}

TEST_CASE("Artemis backloglayer mirrors native bind query and margin fields") {
  ArtemisRenderer renderer(nullptr);
  VariableStore variables;
  std::string error;

  RuntimeTag change;
  change.name = "chgmsg";
  change.attributes["id"] = Value("adv");
  REQUIRE(renderer.Execute(change, &variables, &error));
  RuntimeTag font_init;
  font_init.name = "fontinit";
  REQUIRE(renderer.Execute(font_init, &variables, &error));
  RuntimeTag print;
  print.name = "print";
  print.attributes["data"] = Value("");
  REQUIRE(renderer.Execute(print, &variables, &error));
  variables.Set("s.backlog.annotation", Value("chapter-one"));
  RuntimeTag page_break;
  page_break.name = "rp";
  REQUIRE(renderer.Execute(page_break, &variables, &error));

  RuntimeTag backlog_layer;
  backlog_layer.name = "backloglayer";
  backlog_layer.attributes["id"] = Value("90.backlog");
  backlog_layer.attributes["bind"] = Value("1");
  backlog_layer.attributes["page"] = Value("0");
  backlog_layer.attributes["get_page_size"] = Value("q.size");
  backlog_layer.attributes["get_displayed_page_min"] = Value("q.min");
  backlog_layer.attributes["get_displayed_page_max"] = Value("q.max");
  backlog_layer.attributes["get_scroll_max"] = Value("q.scroll");
  backlog_layer.attributes["get_page_annotation"] = Value("q.annotation");
  backlog_layer.attributes["get_page_offset"] = Value("q.offset");
  backlog_layer.attributes["set_margin_top"] = Value("12.5");
  backlog_layer.attributes["set_margin_middle"] = Value("3.25");
  backlog_layer.attributes["set_margin_bottom"] = Value("7.5");
  REQUIRE(renderer.Execute(backlog_layer, &variables, &error));
  REQUIRE(variables.Get("q.size").ToNumber() == 1);
  // Native evaluates all get_* attributes before bind changes the displayed
  // range, so the first call observes the unbound -1/-1 state.
  REQUIRE(variables.Get("q.min").ToNumber() == -1);
  REQUIRE(variables.Get("q.max").ToNumber() == -1);
  REQUIRE(variables.Get("q.annotation").ToString() == "chapter-one");
  REQUIRE(variables.Get("q.offset").ToNumber() == 0);
  const auto bound_ids = renderer.layer_ids();
  REQUIRE(std::find(bound_ids.begin(), bound_ids.end(), "90.backlog") !=
          bound_ids.end());

  backlog_layer.attributes.clear();
  backlog_layer.attributes["get_displayed_page_min"] = Value("q.min");
  backlog_layer.attributes["get_displayed_page_max"] = Value("q.max");
  REQUIRE(renderer.Execute(backlog_layer, &variables, &error));
  REQUIRE(variables.Get("q.min").ToNumber() == 0);
  REQUIRE(variables.Get("q.max").ToNumber() == 0);

  backlog_layer.attributes.clear();
  backlog_layer.attributes["bind"] = Value("0");
  REQUIRE(renderer.Execute(backlog_layer, &variables, &error));
  const auto unbound_ids = renderer.layer_ids();
  REQUIRE(std::find(unbound_ids.begin(), unbound_ids.end(), "90.backlog") ==
          unbound_ids.end());
}

TEST_CASE("Artemis backloglayer stacks every page and navigates native roles") {
  ArtemisRenderer renderer(nullptr);
  VariableStore variables;
  std::string error;

  RuntimeTag change;
  change.name = "chgmsg";
  change.attributes["id"] = Value("adv");
  REQUIRE(renderer.Execute(change, &variables, &error));
  RuntimeTag font;
  font.name = "font";
  font.attributes["height"] = Value(int64_t{40});
  font.attributes["stack"] = Value(int64_t{0});
  REQUIRE(renderer.Execute(font, &variables, &error));

  RuntimeTag locate;
  locate.name = "locate";
  locate.attributes["y"] = Value(int64_t{30});
  RuntimeTag print;
  print.name = "print";
  print.attributes["data"] = Value("");
  RuntimeTag page_break;
  page_break.name = "rp";
  for (int page = 0; page < 3; ++page) {
    REQUIRE(renderer.Execute(locate, &variables, &error));
    REQUIRE(renderer.Execute(print, &variables, &error));
    variables.Set("s.backlog.annotation",
                  Value("page-" + std::to_string(page)));
    REQUIRE(renderer.Execute(page_break, &variables, &error));
  }

  RuntimeTag backlog_layer;
  backlog_layer.name = "backloglayer";
  backlog_layer.attributes["id"] = Value("90.backlog");
  backlog_layer.attributes["bind"] = Value("1");
  backlog_layer.attributes["set_margin_top"] = Value("12.5");
  backlog_layer.attributes["set_margin_middle"] = Value("3.25");
  backlog_layer.attributes["set_margin_bottom"] = Value("7.5");
  REQUIRE(renderer.Execute(backlog_layer, &variables, &error));

  RuntimeTag query;
  query.name = "backloglayer";
  query.attributes["page"] = Value(int64_t{1});
  query.attributes["get_page_offset"] = Value("q.offset");
  query.attributes["get_page_annotation"] = Value("q.annotation");
  query.attributes["get_displayed_page_min"] = Value("q.min");
  query.attributes["get_displayed_page_max"] = Value("q.max");
  query.attributes["get_scroll_max"] = Value("q.scroll");
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("q.offset").ToNumber() == 46);
  REQUIRE(variables.Get("q.annotation").ToString() == "page-1");
  REQUIRE(variables.Get("q.scroll").ToNumber() == -82);
  REQUIRE(variables.Get("q.min").ToNumber() == 2);
  REQUIRE(variables.Get("q.max").ToNumber() == 2);

  REQUIRE(renderer.NavigateBacklog(true, &error));
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("q.min").ToNumber() == 1);
  REQUIRE(variables.Get("q.max").ToNumber() == 2);
  REQUIRE(renderer.NavigateBacklog(true, &error));
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("q.min").ToNumber() == 0);
  REQUIRE(renderer.NavigateBacklog(true, &error));
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("q.min").ToNumber() == 0);
  REQUIRE(renderer.NavigateBacklog(false, &error));
  REQUIRE(renderer.NavigateBacklog(false, &error));
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("q.max").ToNumber() == 2);
}

TEST_CASE("Artemis voice tags remain in native backlog script blocks") {
  ArtemisRenderer renderer(nullptr);
  VariableStore variables;
  std::string error;

  RuntimeTag change;
  change.name = "chgmsg";
  change.attributes["id"] = Value("adv");
  REQUIRE(renderer.Execute(change, &variables, &error));
  RuntimeTag voice;
  voice.name = "voice";
  voice.attributes["id"] = Value("100");
  voice.attributes["file"] = Value("voice/line001");
  REQUIRE(renderer.Execute(voice, &variables, &error));
  RuntimeTag print;
  print.name = "print";
  print.attributes["data"] = Value("");
  REQUIRE(renderer.Execute(print, &variables, &error));
  RuntimeTag close;
  close.name = "/voice";
  REQUIRE(renderer.Execute(close, &variables, &error));
  RuntimeTag page_break;
  page_break.name = "rp";
  REQUIRE(renderer.Execute(page_break, &variables, &error));

  RuntimeTag query;
  query.name = "var";
  query.attributes["name"] = Value("q.tags");
  query.attributes["system"] = Value("get_backlog_tags");
  query.attributes["page"] = Value(int64_t{0});
  query.attributes["allfont"] = Value(int64_t{0});
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("q.tags.size").ToNumber() == 3);
  REQUIRE(variables.Get("q.tags.0").ToString() ==
          "voice,file,voice/line001,id,100");
  REQUIRE(variables.Get("q.tags.1").ToString() == "print,data,");
  REQUIRE(variables.Get("q.tags.2").ToString() == "/voice");
}

TEST_CASE("Artemis chgmsg restores the native empty message-layer sentinel") {
  ArtemisTextRenderer renderer(nullptr);
  VariableStore variables;
  std::string error;
  REQUIRE(renderer.current_message().empty());

  RuntimeTag change;
  change.name = "chgmsg";
  change.attributes["id"] = Value("adv");
  REQUIRE(renderer.Execute(change, &variables, nullptr, &error));
  REQUIRE(renderer.current_message() == "adv");
  REQUIRE(variables.Get("s.current_message_layer").ToString() == "adv");

  change.attributes["id"] = Value("name");
  REQUIRE(renderer.Execute(change, &variables, nullptr, &error));
  RuntimeTag close;
  close.name = "/chgmsg";
  REQUIRE(renderer.Execute(close, &variables, nullptr, &error));
  REQUIRE(renderer.current_message() == "adv");
  REQUIRE(renderer.Execute(close, &variables, nullptr, &error));
  REQUIRE(renderer.current_message().empty());
  REQUIRE(variables.Get("s.current_message_layer").ToString().empty());

  // stack=0 replaces the selected layer without adding a restoration frame.
  change.attributes["id"] = Value("novel");
  REQUIRE(renderer.Execute(change, &variables, nullptr, &error));
  change.attributes["id"] = Value("temporary");
  change.attributes["stack"] = Value("0");
  REQUIRE(renderer.Execute(change, &variables, nullptr, &error));
  REQUIRE(renderer.Execute(close, &variables, nullptr, &error));
  REQUIRE(renderer.current_message().empty());
}

TEST_CASE("Artemis load restores dialogue selection after a stale notification") {
  ArtemisRuntime runtime;
  VariableStore variables;
  std::string error;

  RuntimeTag change;
  change.name = "chgmsg";
  change.attributes["id"] = Value("1.mw.adv");
  change.attributes["stack"] = Value("0");
  REQUIRE(runtime.Execute(change, &variables, &error));

  RuntimeTag print;
  print.name = "print";
  // The script block is enough to identify the live dialogue layer; keeping
  // the payload empty makes this test independent of a game font file.
  print.attributes["data"] = Value("");
  REQUIRE(runtime.Execute(print, &variables, &error));

  change.attributes["id"] = Value("znotify");
  REQUIRE(runtime.Execute(change, &variables, &error));
  REQUIRE(ArtemisRuntimeTestAccessor::CurrentMessage(&runtime) == "znotify");

  REQUIRE(ArtemisRuntimeTestAccessor::RestoreLegacyStaleSelection(
      &runtime, &error));
  REQUIRE(error.empty());
  REQUIRE(ArtemisRuntimeTestAccessor::CurrentMessage(&runtime) == "1.mw.adv");

  RuntimeTag clear;
  clear.name = "rp";
  clear.attributes["backlog"] = Value("0");
  REQUIRE(runtime.Execute(clear, &variables, &error));
  REQUIRE(ArtemisRuntimeTestAccessor::MessageScriptBlocks(&runtime,
                                                          "1.mw.adv")
              .empty());
}

TEST_CASE("Artemis scene commands address the empty message-layer sentinel") {
  ArtemisTextRenderer renderer(nullptr);
  VariableStore variables;
  std::string changed;
  std::string error;

  RuntimeTag print;
  print.name = "print";
  // Empty text still materializes the default surface without requiring a
  // VFS-backed font in this focused renderer test.
  print.attributes["data"] = Value("");
  REQUIRE(renderer.Execute(print, &variables, &changed, &error));

  RuntimeTag tween;
  tween.name = "scetween";
  tween.attributes["mode"] = Value("init");
  tween.attributes["type"] = Value("hide");
  REQUIRE(renderer.Execute(tween, &variables, &changed, &error));
  tween.attributes["mode"] = Value("add");
  tween.attributes["param"] = Value("alpha");
  tween.attributes["diff"] = Value(int64_t{-255});
  tween.attributes["msec"] = Value(int64_t{0});
  REQUIRE(renderer.Execute(tween, &variables, &changed, &error));

  RuntimeTag scene_out;
  scene_out.name = "sceout";
  REQUIRE(renderer.Execute(scene_out, &variables, &changed, &error));
  REQUIRE(changed == "message");
}

TEST_CASE("Artemis chgmsg layered toggles the native stage wrapper") {
  ArtemisRenderer renderer(nullptr);
  VariableStore variables;
  std::string error;

  RuntimeTag change;
  change.name = "chgmsg";
  change.attributes["id"] = Value("adv");
  REQUIRE(renderer.Execute(change, &variables, &error));
  const auto initially_unlayered = renderer.layer_ids();
  REQUIRE(std::find(initially_unlayered.begin(), initially_unlayered.end(),
                    "adv") != initially_unlayered.end());

  change.attributes["layered"] = Value("1");
  REQUIRE(renderer.Execute(change, &variables, &error));
  const auto installed = renderer.layer_ids();
  REQUIRE(std::find(installed.begin(), installed.end(), "adv") !=
          installed.end());

  // Native code compares against the literal one-byte string "0".
  change.attributes["layered"] = Value("false");
  REQUIRE(renderer.Execute(change, &variables, &error));
  const auto still_installed = renderer.layer_ids();
  REQUIRE(std::find(still_installed.begin(), still_installed.end(), "adv") !=
          still_installed.end());

  change.attributes["layered"] = Value("0");
  REQUIRE(renderer.Execute(change, &variables, &error));
  const auto still_current = renderer.layer_ids();
  REQUIRE(std::find(still_current.begin(), still_current.end(), "adv") !=
          still_current.end());

  change.attributes["id"] = Value("name");
  change.attributes.erase("layered");
  REQUIRE(renderer.Execute(change, &variables, &error));
  const auto persistent = renderer.layer_ids();
  REQUIRE(std::find(persistent.begin(), persistent.end(), "adv") !=
          persistent.end());
  REQUIRE(std::find(persistent.begin(), persistent.end(), "name") !=
          persistent.end());
}

TEST_CASE("Artemis lydel preserves named text layer formatting") {
  ArtemisRenderer renderer(nullptr);
  VariableStore variables;
  std::string error;

  RuntimeTag change;
  change.name = "chgmsg";
  change.attributes["id"] = Value("500.bt.tx.1.1");
  change.attributes["layered"] = Value("1");
  REQUIRE(renderer.Execute(change, &variables, &error));

  RuntimeTag font;
  font.name = "font";
  font.attributes["stack"] = Value("0");
  font.attributes["left"] = Value(int64_t{235});
  font.attributes["top"] = Value(int64_t{65});
  font.attributes["width"] = Value(int64_t{680});
  font.attributes["height"] = Value(int64_t{500});
  font.attributes["size"] = Value(int64_t{32});
  font.attributes["color"] = Value("0xffffffff");
  font.attributes["outlinecolor"] = Value("0xff623733");
  REQUIRE(renderer.Execute(font, &variables, &error));

  RuntimeTag close;
  close.name = "/chgmsg";
  REQUIRE(renderer.Execute(close, &variables, &error));

  RuntimeTag remove;
  remove.name = "lydel";
  remove.attributes["id"] = Value("500.bt.tx");
  REQUIRE(renderer.Execute(remove, &variables, &error));
  const auto removed = renderer.layer_ids();
  REQUIRE(std::find(removed.begin(), removed.end(), "500.bt.tx.1.1") ==
          removed.end());

  REQUIRE(renderer.Execute(change, &variables, &error));
  RuntimeTag query;
  query.name = "var";
  query.attributes["system"] = Value("get_layer_info");
  query.attributes["name"] = Value("q.layer");
  query.attributes["id"] = Value("500.bt.tx.1.1");
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("q.layer.left").ToNumber() == 235);
  REQUIRE(variables.Get("q.layer.top").ToNumber() == 65);
  REQUIRE(variables.Get("q.layer.width").ToNumber() == 680);
  REQUIRE(variables.Get("q.layer.height").ToNumber() == 500);
}


TEST_CASE("Artemis renderer rejects unimplemented commands") {
  ArtemisRenderer renderer(nullptr);
  RuntimeTag unknown;
  unknown.name = "native_command_without_an_implementation";
  std::string error;
  REQUIRE_FALSE(renderer.Execute(unknown, nullptr, &error));
  REQUIRE(error ==
          "unsupported Artemis renderer command: " + unknown.name);
}

TEST_CASE("Artemis script engine ignores an unknown command after macro lookup") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-unknown-command-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=64
    HEIGHT=64
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="g.before_unknown" data="1"]
    [sewait_dlgyes]
    [var name="g.after_unknown" data="1"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
  REQUIRE(runtime.debug_variable("g.before_unknown") == "1");
  REQUIRE(runtime.debug_variable("g.after_unknown") == "1");
}

TEST_CASE("Artemis conditional jump takes only its true path") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-conditional-jump-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
      jump_filters = {}
      function jump_filter_cond(e, expression)
        e:tag{"var", name="t.cond", data=("$" .. expression)}
        return tonumber(e:var("t.cond")) or 0
      end
      function jump_filters.jump(e, param)
        if param.cond and jump_filter_cond(e, param.cond) == 0 then
          return 1
        end
        return 0
      end
      function install_jump_filter(e, param)
        e:setTagFilter(jump_filters)
      end
    [/lua]
    [calllua function="install_jump_filter"]
    [var name="g.take" data="0"]
    [jump cond="$g.take==0" label="taken"]
    [var name="g.true_fell_through" data="1"]
    *taken
    [var name="g.taken" data="1"]
    [jump cond="$g.taken==0" label="wrong"]
    [var name="g.false_fell_through" data="1"]
    [stop]
    *wrong
    [var name="g.false_jump_taken" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.debug_variable("g.taken") == "1");
  REQUIRE(runtime.debug_variable("g.true_fell_through") == "0");
  REQUIRE(runtime.debug_variable("g.false_fell_through") == "1");
  REQUIRE(runtime.debug_variable("g.false_jump_taken") == "0");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis missing jump labels preserve the current caret") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-missing-jump-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="g.before_missing" data="1"]
    [jump label="missing"]
    [var name="g.after_missing" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.debug_variable("g.before_missing") == "1");
  REQUIRE(runtime.debug_variable("g.after_missing") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis missing load files fall through to the scripted error path") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-missing-load-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="g.before_missing" data="1"]
    [load file="missing-slot.dat"]
    [var name="g.after_missing" data="1"]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  INFO(runtime.last_error());
  REQUIRE(runtime.debug_variable("g.before_missing") == "1");
  REQUIRE(runtime.debug_variable("g.after_missing") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.last_error().empty());
}

TEST_CASE("Artemis legacy choice-message saves resume in the dialogue layer") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-stale-choice-save-" + std::to_string(unique))};
  const std::filesystem::path writable = game.path / "writable";
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=1136
    HEIGHT=640
    BOOT=system/first.iet
    SAVEPATH=save
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [fontdefault left="150" top="433" width="720" height="200"]
    [chgmsg id="message" stack="0"]
    [fontinit]
    [chgmsg id="81.select" stack="0"]
    [fontinit]
    [font stack="0" left="0" top="66" width="1136" height="600"]
    [print data=""]
    [wait time="10000" input="1"]
    [stop]
  )IET");

  {
    ArtemisRuntime runtime;
    runtime.SetWritablePath(writable);
    REQUIRE(runtime.Open(game.path));
    REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
    REQUIRE(runtime.debug_variable("s.current_message_layer") ==
            "81.select");
    RuntimeTag save;
    save.name = "save";
    save.attributes["file"] = Value("save0.dat");
    std::string error;
    REQUIRE(runtime.Execute(save, nullptr, &error));
    INFO(error);
  }

  ArtemisRuntime restored;
  restored.SetWritablePath(writable);
  REQUIRE(restored.Open(game.path));
  RuntimeTag load;
  load.name = "load";
  load.attributes["file"] = Value("save0.dat");
  std::string error;
  REQUIRE(restored.Execute(load, nullptr, &error));
  INFO(error);
  REQUIRE(restored.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(restored.debug_variable("s.current_message_layer").empty());

  const auto message_tag_count = [&](const char* id) {
    VariableStore values;
    RuntimeTag query;
    query.name = "var";
    query.attributes["name"] = Value("q.message");
    query.attributes["system"] = Value("get_message_tags");
    query.attributes["id"] = Value(id);
    query.attributes["allfont"] = Value("0");
    REQUIRE(restored.Execute(query, &values, &error));
    return values.Get("q.message.size").ToNumber();
  };
  REQUIRE(message_tag_count("message") == 1);
  REQUIRE(message_tag_count("81.select") == 0);

  VariableStore geometry;
  RuntimeTag query;
  query.name = "var";
  query.attributes["name"] = Value("q.layer");
  query.attributes["system"] = Value("get_layer_info");
  query.attributes["id"] = Value("message");
  REQUIRE(restored.Execute(query, &geometry, &error));
  REQUIRE(geometry.Get("q.layer.left").ToNumber() == 150);
  REQUIRE(geometry.Get("q.layer.top").ToNumber() == 433);
}

TEST_CASE("Artemis platform stub commands match all three native no-ops") {
  ArtemisRuntime runtime;
  VariableStore variables;
  std::string error;
  for (const char* name : {"caption", "ime", "vibrate", "trophy"}) {
    RuntimeTag command;
    command.name = name;
    command.attributes["data"] = Value("ignored");
    REQUIRE(runtime.Execute(command, &variables, &error));
    REQUIRE(error.empty());
  }
}

TEST_CASE("Artemis debug command mirrors native optional attributes") {
  ArtemisRuntime runtime;
  VariableStore variables;
  RuntimeTag debug;
  debug.name = "debug";
  debug.attributes["mode"] = Value("2");
  debug.attributes["level"] = Value("4");
  debug.attributes["server"] = Value("12345");
  debug.attributes["server_root"] = Value("debug-root");
  std::string error;
  REQUIRE(runtime.Execute(debug, &variables, &error));
  REQUIRE(runtime.debug_mode() == 2);
  REQUIRE(runtime.debug_level() == 4);

  RuntimeTag mode_only;
  mode_only.name = "debug";
  mode_only.attributes["mode"] = Value("0");
  REQUIRE(runtime.Execute(mode_only, &variables, &error));
  REQUIRE(runtime.debug_mode() == 0);
  REQUIRE(runtime.debug_level() == 4);
}

TEST_CASE("Artemis glyph follows native message and rp configuration") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(100, 100);
  std::string error;
  const auto create = [&](const std::string& id, int64_t left,
                          int64_t top) {
    RuntimeTag layer;
    layer.name = "lyc";
    layer.attributes["id"] = Value(id);
    layer.attributes["color"] = Value("ffffffff");
    layer.attributes["width"] = Value(int64_t{4});
    layer.attributes["height"] = Value(int64_t{4});
    layer.attributes["left"] = Value(left);
    layer.attributes["top"] = Value(top);
    return layer;
  };
  REQUIRE(renderer.Execute(create("90.0.0", 1, 2), nullptr, &error));
  REQUIRE(renderer.Execute(create("91.0.0", 3, 4), nullptr, &error));

  RuntimeTag glyph;
  glyph.name = "glyph";
  glyph.attributes["layer"] = Value("90");
  glyph.attributes["left"] = Value(int64_t{10});
  glyph.attributes["top"] = Value(int64_t{20});
  glyph.attributes["rplayer"] = Value("91");
  glyph.attributes["rpleft"] = Value(int64_t{30});
  glyph.attributes["rptop"] = Value(int64_t{40});
  glyph.attributes["homing"] = Value("enabled");
  REQUIRE(renderer.Execute(glyph, nullptr, &error));
  REQUIRE(renderer.HitTest(2, 3).empty());
  REQUIRE(renderer.HitTest(4, 5).empty());

  double left = 0;
  double top = 0;
  double width = 0;
  double height = 0;
  renderer.SetInputWaiting(true);
  REQUIRE(renderer.GetLayerBounds("90.0.0", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(11));
  REQUIRE(top == Catch::Approx(22));
  const auto normal_hits = renderer.HitTest(12, 23);
  REQUIRE(std::find(normal_hits.begin(), normal_hits.end(), "90.0.0") !=
          normal_hits.end());

  renderer.SetInputWaiting(false);
  REQUIRE(renderer.HitTest(12, 23).empty());
  renderer.SetInputWaiting(true, true);
  REQUIRE(renderer.GetLayerBounds("91.0.0", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(33));
  REQUIRE(top == Catch::Approx(44));
  const auto rp_hits = renderer.HitTest(34, 45);
  REQUIRE(std::find(rp_hits.begin(), rp_hits.end(), "91.0.0") !=
          rp_hits.end());

  renderer.SetInputWaiting(false);
  RuntimeTag disable;
  disable.name = "glyph";
  REQUIRE(renderer.Execute(disable, nullptr, &error));
  renderer.SetInputWaiting(true);
  REQUIRE(renderer.HitTest(12, 23).empty());
}

TEST_CASE("Artemis wait glyph stays hidden during interruptible timed waits") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
      ("aether-artemis-timed-wait-glyph-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=32
    HEIGHT=32
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="icon" color="ffffffff" width="4" height="4" left="4" top="4"]
    [glyph layer="icon" homing="0"]
    [wait time="1000" input="1"]
    [var name="g.first_wait_done" data="1"]
    [@]
    [wait time="1000" input="1"]
    [var name="g.second_wait_done" data="1"]
    [@]
    [stop]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  const auto glyph_alpha = [&]() {
    REQUIRE(runtime.frame().size() == 32u * 32u * 4u);
    return runtime.frame()[(5u * 32u + 5u) * 4u + 3u];
  };
  const auto click = [&]() {
    RuntimeInput input;
    input.x = 20;
    input.y = 20;
    input.button = 0;
    input.type = RuntimeInputType::kPointerDown;
    runtime.SendInput(input);
    REQUIRE(runtime.Tick(1));
    input.type = RuntimeInputType::kPointerUp;
    runtime.SendInput(input);
    REQUIRE(runtime.Tick(1));
  };
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(glyph_alpha() == 0u);
  REQUIRE(runtime.Tick(200));
  REQUIRE(glyph_alpha() == 0u);
  REQUIRE(runtime.debug_variable("g.first_wait_done") != "1");

  SECTION("Timeout advances to a normal dialogue click wait") {
    REQUIRE(runtime.Tick(800));
    REQUIRE(runtime.debug_variable("g.first_wait_done") != "1");
    REQUIRE(glyph_alpha() == 0u);
    REQUIRE(runtime.Tick(1));
  }
  SECTION("Clicking still skips the timed wait") {
    click();
  }
  REQUIRE(runtime.debug_variable("g.first_wait_done") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(glyph_alpha() == 255u);

  // Re-entering a timed wait must remove an already-visible icon, even
  // though both commands use the same public STATUS_CLICK_WAIT value.
  click();
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_variable("g.second_wait_done") != "1");
  REQUIRE(glyph_alpha() == 0u);
  REQUIRE(runtime.Tick(1000));
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.debug_variable("g.second_wait_done") == "1");
  REQUIRE(glyph_alpha() == 255u);
}


TEST_CASE("Artemis layer events use transformed bounds for transparent buttons") {
  ArtemisRenderer renderer(nullptr);
  RuntimeTag transparent;
  transparent.name = "lyc";
  transparent.attributes["id"] = Value("96.0");
  transparent.attributes["color"] = Value("00000000");
  transparent.attributes["width"] = Value(int64_t{1});
  transparent.attributes["height"] = Value(int64_t{1});
  std::string error;
  REQUIRE(renderer.Execute(transparent, nullptr, &error));

  RuntimeTag bounds;
  bounds.name = "lyprop";
  bounds.attributes["id"] = Value("96.0");
  bounds.attributes["left"] = Value(int64_t{100});
  bounds.attributes["top"] = Value(int64_t{200});
  bounds.attributes["xscale"] = Value(int64_t{30000});
  bounds.attributes["yscale"] = Value(int64_t{40000});
  REQUIRE(renderer.Execute(bounds, nullptr, &error));
  const auto hits = renderer.HitTest(250, 400);
  REQUIRE(std::find(hits.begin(), hits.end(), "96.0") != hits.end());
}

TEST_CASE("Artemis layer anchors are native scale pivots across nested layers") {
  ArtemisRenderer renderer(nullptr);
  std::string error;

  RuntimeTag parent;
  parent.name = "lyc";
  parent.attributes["id"] = Value("97");
  parent.attributes["color"] = Value("ffffffff");
  parent.attributes["width"] = Value(int64_t{20});
  parent.attributes["height"] = Value(int64_t{10});
  parent.attributes["left"] = Value(int64_t{100});
  parent.attributes["top"] = Value(int64_t{50});
  parent.attributes["anchorx"] = Value(int64_t{10});
  parent.attributes["anchory"] = Value(int64_t{5});
  REQUIRE(renderer.Execute(parent, nullptr, &error));

  double left = 0;
  double top = 0;
  double width = 0;
  double height = 0;
  REQUIRE(renderer.GetLayerBounds("97", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(100));
  REQUIRE(top == Catch::Approx(50));
  REQUIRE(width == Catch::Approx(20));
  REQUIRE(height == Catch::Approx(10));

  RuntimeTag scale;
  scale.name = "lyprop";
  scale.attributes["id"] = Value("97");
  scale.attributes["xscale"] = Value(int64_t{200});
  scale.attributes["yscale"] = Value(int64_t{200});
  REQUIRE(renderer.Execute(scale, nullptr, &error));
  REQUIRE(renderer.GetLayerBounds("97", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(90));
  REQUIRE(top == Catch::Approx(45));
  REQUIRE(width == Catch::Approx(40));
  REQUIRE(height == Catch::Approx(20));

  RuntimeTag child;
  child.name = "lyc";
  child.attributes["id"] = Value("97.1");
  child.attributes["color"] = Value("ffffffff");
  child.attributes["width"] = Value(int64_t{2});
  child.attributes["height"] = Value(int64_t{2});
  child.attributes["left"] = Value(int64_t{10});
  child.attributes["top"] = Value(int64_t{5});
  REQUIRE(renderer.Execute(child, nullptr, &error));
  REQUIRE(renderer.GetLayerBounds("97.1", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(110));
  REQUIRE(top == Catch::Approx(55));
  REQUIRE(width == Catch::Approx(4));
  REQUIRE(height == Catch::Approx(4));
}

TEST_CASE("Artemis layers compose parent transforms reverse and clip") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(320, 240);
  std::string error;
  RuntimeTag parent;
  parent.name = "lyc";
  parent.attributes["id"] = Value("10");
  parent.attributes["left"] = Value(int64_t{100});
  parent.attributes["top"] = Value(int64_t{100});
  parent.attributes["xscale"] = Value(int64_t{200});
  parent.attributes["yscale"] = Value(int64_t{200});
  parent.attributes["rotate"] = Value(int64_t{90});
  REQUIRE(renderer.Execute(parent, nullptr, &error));

  RuntimeTag child;
  child.name = "lyc";
  child.attributes["id"] = Value("10.1");
  child.attributes["color"] = Value("ffffffff");
  child.attributes["width"] = Value(int64_t{10});
  child.attributes["height"] = Value(int64_t{20});
  child.attributes["left"] = Value(int64_t{10});
  child.attributes["clip"] = Value("2,3,4,5");
  REQUIRE(renderer.Execute(child, nullptr, &error));

  double left = 0;
  double top = 0;
  double width = 0;
  double height = 0;
  REQUIRE(renderer.GetLayerBounds("10.1", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(90));
  REQUIRE(top == Catch::Approx(120));
  REQUIRE(width == Catch::Approx(10));
  REQUIRE(height == Catch::Approx(8));
  const auto inside_hits = renderer.HitTest(95, 124);
  REQUIRE(std::find(inside_hits.begin(), inside_hits.end(), "10.1") !=
          inside_hits.end());
  const auto outside_hits = renderer.HitTest(84, 124);
  REQUIRE(std::find(outside_hits.begin(), outside_hits.end(), "10.1") ==
          outside_hits.end());

  RuntimeTag reverse;
  reverse.name = "lyprop";
  reverse.attributes["id"] = Value("10.1");
  reverse.attributes["reversex"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(reverse, nullptr, &error));
  REQUIRE(renderer.GetLayerBounds("10.1", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(90));
  REQUIRE(top == Catch::Approx(112));
  REQUIRE(width == Catch::Approx(10));
  REQUIRE(height == Catch::Approx(8));
}

TEST_CASE("Artemis clip selects an atlas frame at the layer local origin") {
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-clip-origin-" +
                      std::to_string(std::chrono::steady_clock::now()
                                         .time_since_epoch()
                                         .count()))};
  WriteTextFile(game.path / "system/first.iet", "[exit]\n");

  ArtemisRenderer atlas_source(nullptr);
  atlas_source.Resize(4, 8);
  RuntimeTag top_frame;
  top_frame.name = "lyc";
  top_frame.attributes["id"] = Value("0");
  top_frame.attributes["color"] = Value("ffff0000");
  top_frame.attributes["width"] = Value(int64_t{4});
  top_frame.attributes["height"] = Value(int64_t{4});
  std::string error;
  REQUIRE(atlas_source.Execute(top_frame, nullptr, &error));
  RuntimeTag bottom_frame = top_frame;
  bottom_frame.attributes["id"] = Value("1");
  bottom_frame.attributes["color"] = Value("ff0000ff");
  bottom_frame.attributes["top"] = Value(int64_t{4});
  REQUIRE(atlas_source.Execute(bottom_frame, nullptr, &error));
  atlas_source.Update(0);
  std::vector<uint8_t> atlas_png;
  REQUIRE(atlas_source.EncodeFramePng(4, 8, &atlas_png, &error));
  WriteBinaryFile(game.path / "atlas.png", atlas_png);

  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  ArtemisRenderer renderer(&vfs);
  renderer.Resize(32, 32);
  RuntimeTag button;
  button.name = "lyc";
  button.attributes["id"] = Value("button");
  button.attributes["file"] = Value("atlas.png");
  button.attributes["left"] = Value(int64_t{10});
  button.attributes["top"] = Value(int64_t{20});
  button.attributes["clip"] = Value("0,4,4,4");
  REQUIRE(renderer.Execute(button, nullptr, &error));
  renderer.Update(0);

  double left = 0;
  double top = 0;
  double width = 0;
  double height = 0;
  REQUIRE(renderer.GetLayerBounds("button", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(10));
  REQUIRE(top == Catch::Approx(20));
  REQUIRE(width == Catch::Approx(4));
  REQUIRE(height == Catch::Approx(4));
  double hit_x = 0;
  double hit_y = 0;
  REQUIRE(renderer.GetLayerHitPoint("button", &hit_x, &hit_y));
  REQUIRE(hit_x == Catch::Approx(10.5));
  REQUIRE(hit_y == Catch::Approx(20.5));
  const auto hits = renderer.HitTest(11, 21);
  REQUIRE(std::find(hits.begin(), hits.end(), "button") != hits.end());

  const auto& frame = renderer.frame();
  const size_t visible = (20u * 32u + 10u) * 4u;
  REQUIRE(frame[visible] == 0u);
  REQUIRE(frame[visible + 1u] == 0u);
  REQUIRE(frame[visible + 2u] == 255u);
  REQUIRE(frame[visible + 3u] == 255u);
  const size_t former_offset = (24u * 32u + 10u) * 4u;
  REQUIRE(frame[former_offset + 3u] == 0u);
}

TEST_CASE("Artemis stage transitions match native evolution and mask shader") {
  const auto make_solid = [](const std::string& color) {
    RuntimeTag tag;
    tag.name = "lyc";
    tag.attributes["id"] = Value("0");
    tag.attributes["color"] = Value(color);
    tag.attributes["width"] = Value(int64_t{2});
    tag.attributes["height"] = Value(int64_t{1});
    return tag;
  };
  RuntimeTag flip;
  flip.name = "flip";
  std::string error;

  ArtemisRenderer dissolve(nullptr);
  dissolve.Resize(2, 1);
  REQUIRE(dissolve.Execute(make_solid("ffff0000"), nullptr, &error));
  REQUIRE(dissolve.Execute(flip, nullptr, &error));
  REQUIRE(dissolve.Execute(make_solid("ff0000ff"), nullptr, &error));
  RuntimeTag trans;
  trans.name = "trans";
  trans.attributes["type"] = Value(int64_t{1});
  trans.attributes["time"] = Value(int64_t{100});
  trans.attributes["input"] = Value(int64_t{1});
  REQUIRE(dissolve.Execute(trans, nullptr, &error));
  REQUIRE(dissolve.transition_active());
  REQUIRE(dissolve.transition_skippable());
  REQUIRE(dissolve.frame()[0] == 255u);
  REQUIRE(dissolve.frame()[2] == 0u);
  dissolve.Update(50);
  REQUIRE(dissolve.frame()[0] == Catch::Approx(128).margin(1));
  REQUIRE(dissolve.frame()[2] == Catch::Approx(128).margin(1));
  dissolve.Update(50);
  REQUIRE_FALSE(dissolve.transition_active());
  REQUIRE(dissolve.DrainTransitionCompletion());
  REQUIRE(dissolve.frame()[0] == 0u);
  REQUIRE(dissolve.frame()[2] == 255u);

  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-transition-" + std::to_string(unique))};
  WriteTextFile(game.path / "system/first.iet", "[exit]\n");
  ArtemisRenderer rule_source(nullptr);
  rule_source.Resize(2, 1);
  RuntimeTag black_mask;
  black_mask.name = "lyc";
  black_mask.attributes["id"] = Value("0");
  black_mask.attributes["color"] = Value("ff000000");
  black_mask.attributes["width"] = Value(int64_t{2});
  black_mask.attributes["height"] = Value(int64_t{1});
  REQUIRE(rule_source.Execute(black_mask, nullptr, &error));
  RuntimeTag opaque_mask;
  opaque_mask.name = "lyc";
  opaque_mask.attributes["id"] = Value("1");
  opaque_mask.attributes["color"] = Value("ffffffff");
  opaque_mask.attributes["width"] = Value(int64_t{1});
  opaque_mask.attributes["height"] = Value(int64_t{1});
  opaque_mask.attributes["left"] = Value(int64_t{1});
  REQUIRE(rule_source.Execute(opaque_mask, nullptr, &error));
  rule_source.Update(0);
  std::vector<uint8_t> rule_png;
  REQUIRE(rule_source.EncodeFramePng(2, 1, &rule_png, &error));
  {
    std::ofstream output(game.path / "rule.png", std::ios::binary);
    output.write(reinterpret_cast<const char*>(rule_png.data()),
                 static_cast<std::streamsize>(rule_png.size()));
  }
  ArtemisRenderer fore_source(nullptr);
  fore_source.Resize(2, 1);
  REQUIRE(fore_source.Execute(make_solid("ffffffff"), nullptr, &error));
  fore_source.Update(0);
  std::vector<uint8_t> fore_png;
  REQUIRE(fore_source.EncodeFramePng(2, 1, &fore_png, &error));
  {
    std::ofstream output(game.path / "fore.png", std::ios::binary);
    output.write(reinterpret_cast<const char*>(fore_png.data()),
                 static_cast<std::streamsize>(fore_png.size()));
  }

  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  ArtemisRenderer masked(&vfs);
  masked.Resize(2, 1);
  REQUIRE(masked.Execute(make_solid("ffff0000"), nullptr, &error));
  REQUIRE(masked.Execute(flip, nullptr, &error));
  REQUIRE(masked.Execute(make_solid("ff0000ff"), nullptr, &error));
  trans.attributes["type"] = Value(int64_t{2});
  trans.attributes["rule"] = Value("rule");
  trans.attributes["vague"] = Value(int64_t{32});
  trans.attributes["input"] = Value(int64_t{0});
  REQUIRE(masked.Execute(trans, nullptr, &error));
  REQUIRE_FALSE(masked.transition_skippable());
  masked.Update(50);
  // CLayer::TransitionMask consumes a one-byte grayscale rule surface. Both
  // encoded PNG pixels are opaque, but black must reveal the next frame
  // before white at the same transition step.
  REQUIRE(masked.frame()[0] == 0u);
  REQUIRE(masked.frame()[2] == 255u);
  REQUIRE(masked.frame()[4] == 255u);
  REQUIRE(masked.frame()[6] == 0u);
  masked.FinishTransition();
  REQUIRE(masked.DrainTransitionCompletion());
  REQUIRE(masked.frame()[4] == 0u);
  REQUIRE(masked.frame()[6] == 255u);

  RuntimeTag masked_layer;
  masked_layer.name = "lyc";
  masked_layer.attributes["id"] = Value("10");
  masked_layer.attributes["file"] = Value("fore");
  masked_layer.attributes["mask"] = Value("rule");
  ArtemisRenderer mask_layer_renderer(&vfs);
  mask_layer_renderer.Resize(2, 1);
  REQUIRE(mask_layer_renderer.Execute(masked_layer, nullptr, &error));
  mask_layer_renderer.Update(0);
  // CommandLyc installs the second surface as textureMask. All native shader
  // variants multiply fore.a by mask.a using the same normalized coordinate.
  REQUIRE(mask_layer_renderer.frame()[3] == 0u);
  REQUIRE(mask_layer_renderer.frame()[7] == 255u);

  ArtemisRenderer intermediate_mask_renderer(&vfs);
  intermediate_mask_renderer.Resize(4, 1);
  RuntimeTag intermediate_root;
  intermediate_root.name = "lyc";
  intermediate_root.attributes["id"] = Value("20");
  REQUIRE(intermediate_mask_renderer.Execute(intermediate_root, nullptr,
                                             &error));
  RuntimeTag intermediate_properties;
  intermediate_properties.name = "lyprop";
  intermediate_properties.attributes["id"] = Value("20");
  intermediate_properties.attributes["intermediate_render"] = Value("2");
  intermediate_properties.attributes["intermediate_render_mask"] =
      Value("rule");
  REQUIRE(intermediate_mask_renderer.Execute(intermediate_properties, nullptr,
                                             &error));
  RuntimeTag intermediate_child;
  intermediate_child.name = "lyc";
  intermediate_child.attributes["id"] = Value("20.1");
  intermediate_child.attributes["color"] = Value("ffffffff");
  intermediate_child.attributes["width"] = Value(int64_t{4});
  intermediate_child.attributes["height"] = Value(int64_t{1});
  REQUIRE(intermediate_mask_renderer.Execute(intermediate_child, nullptr,
                                             &error));
  intermediate_mask_renderer.Update(0);
  // CLayerSet::DisplayChildren uses the mask dimensions for the intermediate
  // target and renders children at local (0,0). The 2-pixel mask therefore
  // clips, rather than stretches over, this 4-pixel child.
  REQUIRE(intermediate_mask_renderer.frame()[3] == 0u);
  REQUIRE(intermediate_mask_renderer.frame()[7] == 255u);
  REQUIRE(intermediate_mask_renderer.frame()[11] == 0u);
  REQUIRE(intermediate_mask_renderer.frame()[15] == 0u);

  ArtemisRenderer grouped_alpha(nullptr);
  grouped_alpha.Resize(1, 1);
  RuntimeTag group_root;
  group_root.name = "lyc";
  group_root.attributes["id"] = Value("30");
  REQUIRE(grouped_alpha.Execute(group_root, nullptr, &error));
  RuntimeTag group_properties;
  group_properties.name = "lyprop";
  group_properties.attributes["id"] = Value("30");
  group_properties.attributes["intermediate_render"] = Value("1");
  group_properties.attributes["alpha"] = Value(int64_t{128});
  REQUIRE(grouped_alpha.Execute(group_properties, nullptr, &error));
  RuntimeTag group_child = intermediate_child;
  group_child.attributes["id"] = Value("30.1");
  group_child.attributes["width"] = Value(int64_t{1});
  REQUIRE(grouped_alpha.Execute(group_child, nullptr, &error));
  group_child.attributes["id"] = Value("30.2");
  REQUIRE(grouped_alpha.Execute(group_child, nullptr, &error));
  grouped_alpha.Update(0);
  // The two opaque children are flattened first; the parent's half alpha is
  // applied once to the resulting surface, not independently to each child.
  REQUIRE(grouped_alpha.frame()[0] == 255u);
  REQUIRE(grouped_alpha.frame()[3] == 128u);

  const uint64_t cache_hits = grouped_alpha.intermediate_cache_hits();
  RuntimeTag unrelated;
  unrelated.name = "lyc";
  unrelated.attributes["id"] = Value("40");
  unrelated.attributes["color"] = Value("00000000");
  unrelated.attributes["width"] = Value(int64_t{1});
  unrelated.attributes["height"] = Value(int64_t{1});
  REQUIRE(grouped_alpha.Execute(unrelated, nullptr, &error));
  grouped_alpha.Update(0);
  REQUIRE(grouped_alpha.intermediate_cache_hits() > cache_hits);

  const uint64_t cache_misses = grouped_alpha.intermediate_cache_misses();
  RuntimeTag hide_child;
  hide_child.name = "lyprop";
  hide_child.attributes["id"] = Value("30.1");
  hide_child.attributes["visible"] = Value(int64_t{0});
  REQUIRE(grouped_alpha.Execute(hide_child, nullptr, &error));
  hide_child.attributes["id"] = Value("30.2");
  REQUIRE(grouped_alpha.Execute(hide_child, nullptr, &error));
  grouped_alpha.Update(0);
  REQUIRE(grouped_alpha.intermediate_cache_misses() > cache_misses);
  REQUIRE(grouped_alpha.frame()[3] == 0u);
}

TEST_CASE("Artemis ordinary groups pass opacity to their descendants") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1, 1);
  std::string error;

  RuntimeTag parent;
  parent.name = "lyc";
  parent.attributes["id"] = Value("1");
  REQUIRE(renderer.Execute(parent, nullptr, &error));

  RuntimeTag hide_parent_surface;
  hide_parent_surface.name = "lyprop";
  hide_parent_surface.attributes["id"] = Value("1");
  hide_parent_surface.attributes["alpha"] = Value(int64_t{0});
  REQUIRE(renderer.Execute(hide_parent_surface, nullptr, &error));

  RuntimeTag child;
  child.name = "lyc";
  child.attributes["id"] = Value("1.1");
  child.attributes["color"] = Value("ffffffff");
  child.attributes["width"] = Value(int64_t{1});
  child.attributes["height"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(child, nullptr, &error));
  renderer.Update(0);
  REQUIRE(renderer.frame()[3] == 0u);

  // Opacity is inherited at display time, including children created after
  // the parent was hidden. A child alpha update cannot bypass that parent.
  RuntimeTag child_alpha;
  child_alpha.name = "lyprop";
  child_alpha.attributes["id"] = Value("1.1");
  child_alpha.attributes["alpha"] = Value(int64_t{128});
  REQUIRE(renderer.Execute(child_alpha, nullptr, &error));
  hide_parent_surface.attributes["alpha"] = Value(int64_t{128});
  REQUIRE(renderer.Execute(hide_parent_surface, nullptr, &error));
  renderer.Update(0);
  REQUIRE(renderer.frame()[3] == 64u);

  // An intermediate-render layer is an explicit whole-group surface, so its
  // local alpha still applies after the descendants have been flattened.
  hide_parent_surface.attributes["intermediate_render"] = Value("1");
  REQUIRE(renderer.Execute(hide_parent_surface, nullptr, &error));
  renderer.Update(0);
  REQUIRE(renderer.frame()[3] == 64u);

  hide_parent_surface.attributes["alpha"] = Value(int64_t{0});
  REQUIRE(renderer.Execute(hide_parent_surface, nullptr, &error));
  renderer.Update(0);
  REQUIRE(renderer.frame()[3] == 0u);
}

TEST_CASE("Artemis GPU layers inherit ordinary group opacity") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(8, 8);
  renderer.EnsureEmoteLayer("group.child");
  ArtemisEmoteGpuFrame frame;
  frame.texture = 1;
  frame.lifetime = std::make_shared<int>(1);
  frame.metadata.canvas_width = 8;
  frame.metadata.canvas_height = 8;
  frame.metadata.frame_width = 8;
  frame.metadata.frame_height = 8;
  renderer.SetEmoteGpuFrame("group.child", std::move(frame));

  RuntimeTag opacity;
  opacity.name = "lyprop";
  opacity.attributes["id"] = Value("group");
  opacity.attributes["alpha"] = Value(int64_t{128});
  std::string error;
  REQUIRE(renderer.Execute(opacity, nullptr, &error));
  opacity.attributes["id"] = Value("group.child");
  REQUIRE(renderer.Execute(opacity, nullptr, &error));
  ArtemisGpuCompositionPlan plan;
  REQUIRE(renderer.BuildGpuCompositionPlan(&plan));
  REQUIRE(plan.entries.size() == 1u);
  REQUIRE(plan.entries.front().opacity ==
          Catch::Approx(128.0 * 128.0 / (255.0 * 255.0)));

  opacity.attributes["id"] = Value("group");
  opacity.attributes["alpha"] = Value(int64_t{0});
  REQUIRE(renderer.Execute(opacity, nullptr, &error));
  REQUIRE_FALSE(renderer.BuildGpuCompositionPlan(&plan));
  REQUIRE(renderer.gpu_plan_reject_reason() == "empty_plan");
}

TEST_CASE("Artemis intermediate groups isolate descendant blend modes") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1, 1);
  std::string error;

  RuntimeTag background;
  background.name = "lyc";
  background.attributes["id"] = Value("0");
  background.attributes["color"] = Value("ff808080");
  background.attributes["width"] = Value(int64_t{1});
  background.attributes["height"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(background, nullptr, &error));

  RuntimeTag group;
  group.name = "lyc";
  group.attributes["id"] = Value("10");
  REQUIRE(renderer.Execute(group, nullptr, &error));
  RuntimeTag group_properties;
  group_properties.name = "lyprop";
  group_properties.attributes["id"] = Value("10");
  group_properties.attributes["intermediate_render"] = Value("1");
  REQUIRE(renderer.Execute(group_properties, nullptr, &error));

  RuntimeTag child;
  child.name = "lyc";
  child.attributes["id"] = Value("10.1");
  child.attributes["color"] = Value("ffff0000");
  child.attributes["width"] = Value(int64_t{1});
  child.attributes["height"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(child, nullptr, &error));
  RuntimeTag child_properties;
  child_properties.name = "lyprop";
  child_properties.attributes["id"] = Value("10.1");
  child_properties.attributes["layermode"] = Value("multiply");
  REQUIRE(renderer.Execute(child_properties, nullptr, &error));

  renderer.Update(0);
  // All three native CLayerSet::DisplayChildren implementations redirect
  // descendants into an offscreen target whenever intermediate rendering is
  // active, then composite the completed group onto the stage. Multiply must
  // therefore see the transparent group surface, not the gray stage pixel.
  REQUIRE(renderer.frame()[0] == 0u);
  REQUIRE(renderer.frame()[1] == 0u);
  REQUIRE(renderer.frame()[2] == 0u);
  REQUIRE(renderer.frame()[3] == 255u);
}

TEST_CASE("Artemis transition destination follows live layer tweens") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(2, 1);
  std::string error;

  RuntimeTag layer;
  layer.name = "lyc";
  layer.attributes["id"] = Value("0");
  layer.attributes["color"] = Value("ffff0000");
  layer.attributes["width"] = Value(int64_t{1});
  layer.attributes["height"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(layer, nullptr, &error));

  RuntimeTag flip;
  flip.name = "flip";
  REQUIRE(renderer.Execute(flip, nullptr, &error));

  RuntimeTag tween;
  tween.name = "lytween";
  tween.attributes["id"] = Value("0");
  tween.attributes["param"] = Value("left");
  tween.attributes["from"] = Value(int64_t{0});
  tween.attributes["to"] = Value(int64_t{1});
  tween.attributes["time"] = Value(int64_t{100});
  REQUIRE(renderer.Execute(tween, nullptr, &error));

  RuntimeTag transition;
  transition.name = "trans";
  transition.attributes["type"] = Value(int64_t{1});
  transition.attributes["time"] = Value(int64_t{100});
  REQUIRE(renderer.Execute(transition, nullptr, &error));
  renderer.Update(0);
  renderer.Update(100);

  REQUIRE_FALSE(renderer.transition_active());
  REQUIRE(renderer.frame()[3] == 0u);
  REQUIRE(renderer.frame()[4] == 255u);
  REQUIRE(renderer.frame()[7] == 255u);
}

TEST_CASE("Artemis transition source follows the last presented tween frame") {
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(2, 1);
  std::string error;

  RuntimeTag layer;
  layer.name = "lyc";
  layer.attributes["id"] = Value("0");
  layer.attributes["color"] = Value("ffff0000");
  layer.attributes["width"] = Value(int64_t{1});
  layer.attributes["height"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(layer, nullptr, &error));

  RuntimeTag flip;
  flip.name = "flip";
  REQUIRE(renderer.Execute(flip, nullptr, &error));

  RuntimeTag tween;
  tween.name = "lytween";
  tween.attributes["id"] = Value("0");
  tween.attributes["param"] = Value("left");
  tween.attributes["from"] = Value(int64_t{0});
  tween.attributes["to"] = Value(int64_t{1});
  tween.attributes["time"] = Value(int64_t{100});
  REQUIRE(renderer.Execute(tween, nullptr, &error));
  renderer.Update(0);
  renderer.Update(100);
  REQUIRE(renderer.frame()[3] == 0u);
  REQUIRE(renderer.frame()[7] == 255u);

  RuntimeTag remove;
  remove.name = "lydel";
  remove.attributes["id"] = Value("0");
  REQUIRE(renderer.Execute(remove, nullptr, &error));

  RuntimeTag transition;
  transition.name = "trans";
  transition.attributes["type"] = Value(int64_t{1});
  transition.attributes["time"] = Value(int64_t{100});
  REQUIRE(renderer.Execute(transition, nullptr, &error));
  renderer.Update(0);

  // The transition starts from the layer's last visible tween position. It
  // must not resurrect the pre-tween frame captured by the earlier flip.
  REQUIRE(renderer.frame()[3] == 0u);
  REQUIRE(renderer.frame()[7] == 255u);
}

TEST_CASE("Artemis anime follows native frame sentinels and repeat counts") {
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-anime-" +
                      std::to_string(std::chrono::steady_clock::now()
                                         .time_since_epoch()
                                         .count()))};
  WriteTextFile(game.path / "system/first.iet", "[exit]\n");
  const auto write_frame = [&](const std::string& name,
                               const std::string& color) {
    ArtemisRenderer source(nullptr);
    source.Resize(2, 2);
    RuntimeTag solid;
    solid.name = "lyc";
    solid.attributes["id"] = Value("0");
    solid.attributes["color"] = Value(color);
    solid.attributes["width"] = Value(int64_t{2});
    solid.attributes["height"] = Value(int64_t{2});
    std::string error;
    REQUIRE(source.Execute(solid, nullptr, &error));
    std::vector<uint8_t> png;
    REQUIRE(source.EncodeFramePng(2, 2, &png, &error));
    std::ofstream output(game.path / name, std::ios::binary);
    output.write(reinterpret_cast<const char*>(png.data()),
                 static_cast<std::streamsize>(png.size()));
  };
  write_frame("red.png", "ffff0000");
  write_frame("blue.png", "ff0000ff");

  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  ArtemisRenderer renderer(&vfs);
  renderer.Resize(3, 3);
  std::string error;
  RuntimeTag anime;
  anime.name = "anime";
  anime.attributes["id"] = Value("anim");
  anime.attributes["mode"] = Value("init");
  anime.attributes["file"] = Value("red.png");
  anime.attributes["loop"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(anime, nullptr, &error));
  anime.attributes["mode"] = Value("add");
  anime.attributes["file"] = Value("blue.png");
  anime.attributes["time"] = Value(int64_t{100});
  REQUIRE(renderer.Execute(anime, nullptr, &error));
  anime.attributes["mode"] = Value("end");
  anime.attributes.erase("file");
  anime.attributes["time"] = Value(int64_t{200});
  REQUIRE(renderer.Execute(anime, nullptr, &error));
  RuntimeTag position;
  position.name = "lyprop";
  position.attributes["id"] = Value("anim");
  position.attributes["left"] = Value(int64_t{1});
  position.attributes["top"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(position, nullptr, &error));

  double left = 0;
  double top = 0;
  double width = 0;
  double height = 0;
  REQUIRE(renderer.GetLayerBounds("anim", &left, &top, &width, &height));
  REQUIRE(left == Catch::Approx(1));
  REQUIRE(top == Catch::Approx(1));
  REQUIRE(width == Catch::Approx(2));
  REQUIRE(height == Catch::Approx(2));

  const auto animation_pixel = [&]() {
    const auto& frame = renderer.frame();
    const size_t offset = (1u * 3u + 1u) * 4u;
    return std::array<uint8_t, 3>{
        frame[offset], frame[offset + 1u], frame[offset + 2u]};
  };
  renderer.Update(0);
  REQUIRE(renderer.frame()[3] == 0u);
  REQUIRE(animation_pixel() == std::array<uint8_t, 3>{255, 0, 0});
  renderer.Update(99);
  REQUIRE(animation_pixel() == std::array<uint8_t, 3>{255, 0, 0});
  renderer.Update(1);
  REQUIRE(animation_pixel() == std::array<uint8_t, 3>{0, 0, 255});
  renderer.Update(100);
  REQUIRE(animation_pixel() == std::array<uint8_t, 3>{255, 0, 0});
  renderer.Update(100);
  REQUIRE(animation_pixel() == std::array<uint8_t, 3>{0, 0, 255});
  renderer.Update(500);
  REQUIRE(animation_pixel() == std::array<uint8_t, 3>{0, 0, 255});
}

TEST_CASE("Artemis surface bindings mirror native sync and async queues") {
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-surface-bind-" +
                      std::to_string(std::chrono::steady_clock::now()
                                         .time_since_epoch()
                                         .count()))};
  WriteTextFile(game.path / "system/first.iet", "[exit]\n");
  ArtemisRenderer source(nullptr);
  source.Resize(2, 2);
  RuntimeTag solid;
  solid.name = "lyc";
  solid.attributes["id"] = Value("0");
  solid.attributes["color"] = Value("ff123456");
  solid.attributes["width"] = Value(int64_t{2});
  solid.attributes["height"] = Value(int64_t{2});
  std::string error;
  REQUIRE(source.Execute(solid, nullptr, &error));
  std::vector<uint8_t> png;
  REQUIRE(source.EncodeFramePng(2, 2, &png, &error));
  {
    std::ofstream output(game.path / "surface.png", std::ios::binary);
    output.write(reinterpret_cast<const char*>(png.data()),
                 static_cast<std::streamsize>(png.size()));
  }

  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  ArtemisRenderer renderer(&vfs);
  REQUIRE(renderer.BindSurface("surface", true, &error));
  REQUIRE(renderer.IsLoadingSurface());
  REQUIRE(renderer.IsLoadingSurface(std::string("surface")));
  REQUIRE(renderer.cached_surface_bytes() == 0);
  const auto load_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (renderer.IsLoadingSurface() &&
         std::chrono::steady_clock::now() < load_deadline) {
    renderer.Update(0);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE_FALSE(renderer.IsLoadingSurface());
  REQUIRE_FALSE(renderer.IsLoadingSurface(std::string("surface")));
  REQUIRE(renderer.cached_surface_bytes() == 16);

  REQUIRE(renderer.BindSurface("surface.png", false, &error));
  renderer.UnbindSurface("surface");
  renderer.UnbindSurface("surface.png");
  REQUIRE(renderer.BindSurface("surface", true, &error));
  REQUIRE(renderer.BindSurface("surface", true, &error));
  // The image is already cached, so the native manager returns immediately
  // instead of placing duplicate work in the asynchronous queue.
  REQUIRE_FALSE(renderer.IsLoadingSurface());
  renderer.UnbindSurface("surface");
  renderer.UnbindSurface("surface");

  renderer.ClearSurfaceLoadQueue();
  REQUIRE_FALSE(renderer.IsLoadingSurface());
  REQUIRE_FALSE(renderer.BindSurface("missing", false, &error));
  REQUIRE(error == "Artemis image was not found: missing");
}

TEST_CASE("Artemis surface cache releases decoded payloads behind bindings") {
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-surface-cache-trim-" +
                      std::to_string(std::chrono::steady_clock::now()
                                         .time_since_epoch()
                                         .count()))};
  WriteTextFile(game.path / "system/first.iet", "[exit]\n");

  // A decoded 2048x2048 RGBA surface is 16 MiB. Seventeen unique files put
  // the cache over its 256 MiB budget without making the test fixture large
  // on disk (the solid PNG compresses to a few KiB).
  ArtemisRenderer source(nullptr);
  source.Resize(2048, 2048);
  RuntimeTag solid;
  solid.name = "lyc";
  solid.attributes["id"] = Value("0");
  solid.attributes["color"] = Value("ff123456");
  solid.attributes["width"] = Value(int64_t{2048});
  solid.attributes["height"] = Value(int64_t{2048});
  std::string error;
  REQUIRE(source.Execute(solid, nullptr, &error));
  source.Update(0);
  std::vector<uint8_t> png;
  REQUIRE(source.EncodeFramePng(2048, 2048, &png, &error));
  constexpr size_t surface_count = 17;
  for (size_t index = 0; index < surface_count; ++index) {
    const std::string name =
        std::string("cache/surface") + (index < 10 ? "0" : "") +
        std::to_string(index) + ".png";
    WriteBinaryFile(game.path / name, png);
  }

  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  ArtemisRenderer renderer(&vfs);
  renderer.Resize(1, 1);
  for (size_t index = 0; index < surface_count; ++index) {
    const std::string name =
        std::string("cache/surface") + (index < 10 ? "0" : "") +
        std::to_string(index) + ".png";
    REQUIRE(renderer.BindSurface(name, true, &error));
  }
  const auto load_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (renderer.IsLoadingSurface() &&
         std::chrono::steady_clock::now() < load_deadline) {
    renderer.Update(0);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE_FALSE(renderer.IsLoadingSurface());

  // Binding counts survive correction, but decoded payloads must fit the
  // budget and be reloadable when a later layer needs an evicted surface.
  renderer.Update(0);
  REQUIRE(renderer.cached_surface_bytes() <= 256u * 1024u * 1024u);
  REQUIRE(renderer.surface_cache_binding_count() == surface_count);
  const std::string first = "cache/surface00.png";
  REQUIRE(renderer.BindSurface(first, false, &error));
  RuntimeTag layer;
  layer.name = "lyc";
  layer.attributes["id"] = Value("visible");
  layer.attributes["file"] = Value(first);
  REQUIRE(renderer.Execute(layer, nullptr, &error));
  renderer.Update(0);
  REQUIRE(renderer.frame().size() == 4);
  REQUIRE(renderer.frame()[0] == 0x12);
  REQUIRE(renderer.frame()[1] == 0x34);
  REQUIRE(renderer.frame()[2] == 0x56);
  REQUIRE(renderer.frame()[3] == 0xff);
  renderer.Update(0);
  REQUIRE(renderer.cached_surface_bytes() <= 256u * 1024u * 1024u);
}

TEST_CASE("Artemis scenario surface barriers preserve emitted command order") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-surface-barrier-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", "[stop]\n");

  ArtemisRenderer source(nullptr);
  source.Resize(1, 1);
  RuntimeTag red;
  red.name = "lyc";
  red.attributes["id"] = Value("0");
  red.attributes["color"] = Value("ffff0000");
  red.attributes["width"] = Value(int64_t{1});
  red.attributes["height"] = Value(int64_t{1});
  std::string error;
  REQUIRE(source.Execute(red, nullptr, &error));
  std::vector<uint8_t> png;
  REQUIRE(source.EncodeFramePng(1, 1, &png, &error));
  WriteBinaryFile(game.path / "bg/scene.png", png);

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  VariableStore variables;
  RuntimeTag green;
  green.name = "lyc";
  green.attributes["id"] = Value("0");
  green.attributes["color"] = Value("ff00ff00");
  green.attributes["width"] = Value(int64_t{2});
  green.attributes["height"] = Value(int64_t{1});
  REQUIRE(runtime.Execute(green, &variables, &error));
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.frame().size() == 8);
  const std::vector<uint8_t> presented_before_barrier = runtime.frame();

  RuntimeTag clear;
  clear.name = "lydel";
  clear.attributes["id"] = Value("0");
  REQUIRE(runtime.Execute(clear, &variables, &error));
  RuntimeTag scene;
  scene.name = "lyc";
  scene.attributes["id"] = Value("0");
  scene.attributes["file"] = Value("bg/scene");
  REQUIRE(runtime.Execute(scene, &variables, &error));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);
  REQUIRE(runtime.script_wait_reason() == "surface");

  RuntimeTag position;
  position.name = "lyprop";
  position.attributes["id"] = Value("0");
  position.attributes["left"] = Value(int64_t{1});
  REQUIRE(runtime.Execute(position, &variables, &error));
  RuntimeTag blue;
  blue.name = "lyc";
  blue.attributes["id"] = Value("1");
  blue.attributes["color"] = Value("ff0000ff");
  blue.attributes["width"] = Value(int64_t{1});
  blue.attributes["height"] = Value(int64_t{1});
  REQUIRE(runtime.Execute(blue, &variables, &error));

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (runtime.script_wait_reason() == "surface" &&
         std::chrono::steady_clock::now() < deadline) {
    REQUIRE(runtime.Tick(1));
    if (runtime.script_wait_reason() == "surface") {
      // Polling a native-synchronous surface barrier must retain the last
      // fully presented frame. The clear + unloaded replacement are one
      // atomic script batch and cannot leak as a transparent/black frame.
      REQUIRE(runtime.frame() == presented_before_barrier);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(runtime.script_wait_reason() != "surface");
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.frame().size() == 8);
  REQUIRE((std::array<uint8_t, 4>{
               runtime.frame()[0], runtime.frame()[1],
               runtime.frame()[2], runtime.frame()[3]} ==
           std::array<uint8_t, 4>{0, 0, 255, 255}));
  REQUIRE((std::array<uint8_t, 4>{
               runtime.frame()[4], runtime.frame()[5],
               runtime.frame()[6], runtime.frame()[7]} ==
           std::array<uint8_t, 4>{255, 0, 0, 255}));

  ArtemisRenderer blue_source(nullptr);
  blue_source.Resize(2, 1);
  RuntimeTag blue_scene;
  blue_scene.name = "lyc";
  blue_scene.attributes["id"] = Value("0");
  blue_scene.attributes["color"] = Value("ff0000ff");
  blue_scene.attributes["width"] = Value(int64_t{2});
  blue_scene.attributes["height"] = Value(int64_t{1});
  REQUIRE(blue_source.Execute(blue_scene, nullptr, &error));
  png.clear();
  REQUIRE(blue_source.EncodeFramePng(2, 1, &png, &error));
  WriteBinaryFile(game.path / "bg/scene2.png", png);

  RuntimeTag flip;
  flip.name = "flip";
  REQUIRE(runtime.Execute(flip, &variables, &error));
  RuntimeTag clear_second;
  clear_second.name = "lydel";
  clear_second.attributes["id"] = Value("");
  REQUIRE(runtime.Execute(clear_second, &variables, &error));
  RuntimeTag old_transition;
  old_transition.name = "trans";
  old_transition.attributes["type"] = Value(int64_t{1});
  old_transition.attributes["time"] = Value(int64_t{100});
  REQUIRE(runtime.Execute(old_transition, &variables, &error));
  const std::vector<uint8_t> transition_frame_before_barrier = runtime.frame();

  RuntimeTag replacement;
  replacement.name = "lyc";
  replacement.attributes["id"] = Value("0");
  replacement.attributes["file"] = Value("bg/scene2");
  REQUIRE(runtime.Execute(replacement, &variables, &error));
  REQUIRE(runtime.script_wait_reason() == "surface");
  RuntimeTag ignored_new_transition;
  ignored_new_transition.name = "trans";
  ignored_new_transition.attributes["type"] = Value(int64_t{1});
  ignored_new_transition.attributes["time"] = Value(int64_t{100});
  REQUIRE(runtime.Execute(ignored_new_transition, &variables, &error));

  const auto transition_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (runtime.script_wait_reason() == "surface" &&
         std::chrono::steady_clock::now() < transition_deadline) {
    REQUIRE(runtime.Tick(1));
    if (runtime.script_wait_reason() == "surface") {
      REQUIRE(runtime.frame() == transition_frame_before_barrier);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(runtime.script_wait_reason() != "surface");
  REQUIRE(runtime.Tick(200));
  REQUIRE(runtime.frame().size() == 8);
  for (size_t offset = 0; offset < runtime.frame().size(); offset += 4) {
    REQUIRE((std::array<uint8_t, 4>{
                 runtime.frame()[offset], runtime.frame()[offset + 1],
                 runtime.frame()[offset + 2], runtime.frame()[offset + 3]} ==
             std::array<uint8_t, 4>{0, 0, 255, 255}));
  }
}

TEST_CASE("Artemis queues click edges across a scenario surface barrier") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-surface-input-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="old" color="ff00ff00" width="2" height="1"]
    [flip]
    [wait time="1"]
    [lydel id="old"]
    [lyc id="face" file="fa/expression"]
    @
    [var name="g.advanced" data="1"]
    [stop]
  )IET");

  ArtemisRenderer source(nullptr);
  source.Resize(2, 1);
  RuntimeTag solid;
  solid.name = "lyc";
  solid.attributes["id"] = Value("0");
  solid.attributes["color"] = Value("ffff0000");
  solid.attributes["width"] = Value(int64_t{2});
  solid.attributes["height"] = Value(int64_t{1});
  std::string error;
  REQUIRE(source.Execute(solid, nullptr, &error));
  std::vector<uint8_t> png;
  REQUIRE(source.EncodeFramePng(2, 1, &png, &error));
  WriteBinaryFile(game.path / "fa/expression.png", png);

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  const auto barrier_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (runtime.script_wait_reason() != "surface" &&
         std::chrono::steady_clock::now() < barrier_deadline) {
    REQUIRE(runtime.Tick(1));
  }
  REQUIRE(runtime.script_wait_reason() == "surface");
  REQUIRE(runtime.debug_variable("g.advanced") == "0");

  RuntimeInput input;
  input.pointer_id = 0;
  input.x = 1;
  input.y = 0;
  input.button = 0;
  input.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(input);
  input.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(input);
  REQUIRE(runtime.debug_deferred_surface_input_count() == 2u);

  // A synchronous native surface barrier cannot observe taps until its image
  // is decoded. Preserve a bounded set of complete taps and replay them in
  // order after the barrier completes.
  for (size_t click = 0; click < 5; ++click) {
    input.type = RuntimeInputType::kPointerDown;
    runtime.SendInput(input);
    input.type = RuntimeInputType::kPointerUp;
    runtime.SendInput(input);
  }
  REQUIRE(runtime.debug_deferred_surface_input_count() == 12u);

  const auto replay_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while ((runtime.debug_deferred_surface_input_count() != 0u ||
          runtime.script_state() != ScriptRunState::kStopped) &&
         std::chrono::steady_clock::now() < replay_deadline) {
    REQUIRE(runtime.Tick(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(runtime.debug_deferred_surface_input_count() == 0u);
  REQUIRE(runtime.debug_variable("g.advanced") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
}

TEST_CASE("Artemis Lua direct tags observe freshly loaded scenario layers") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-lua-synchronous-surface-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=3
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lua]
      function loadAndQuery(e, param)
        e:tag{"lyc", id="600.1.m.a", file="bg/scene"}
        e:tag{"var", name="t.ly", system="get_layer_info",
              id="600.1.m.a", style="map"}
        e:tag{"var", name="g.queried_height", data=e:var("t.ly.height")}
      end
    [/lua]
    [calllua function="loadAndQuery"]
    [stop]
  )IET");

  ArtemisRenderer source(nullptr);
  source.Resize(2, 3);
  RuntimeTag solid;
  solid.name = "lyc";
  solid.attributes["id"] = Value("0");
  solid.attributes["color"] = Value("ff123456");
  solid.attributes["width"] = Value(int64_t{2});
  solid.attributes["height"] = Value(int64_t{3});
  std::string error;
  REQUIRE(source.Execute(solid, nullptr, &error));
  std::vector<uint8_t> png;
  REQUIRE(source.EncodeFramePng(2, 3, &png, &error));
  WriteBinaryFile(game.path / "bg/scene.png", png);

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.Tick(1));
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.debug_variable("g.queried_height") == "3");
}

TEST_CASE(
    "Artemis sequential scenario surface loads remain one native frame") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-sequential-face-barrier-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="old" color="ff00ff00" width="2" height="1"]
    [flip]
    [wait time="1"]
    [lydel id="old"]
    [lyc id="face.0" file="fa/base"]
    [lyc id="face.1" file="fa/eyes"]
    [stop]
  )IET");

  std::string error;
  ArtemisRenderer base_source(nullptr);
  base_source.Resize(2, 1);
  RuntimeTag base;
  base.name = "lyc";
  base.attributes["id"] = Value("0");
  base.attributes["color"] = Value("ffff0000");
  base.attributes["width"] = Value(int64_t{2});
  base.attributes["height"] = Value(int64_t{1});
  REQUIRE(base_source.Execute(base, nullptr, &error));
  std::vector<uint8_t> base_png;
  REQUIRE(base_source.EncodeFramePng(2, 1, &base_png, &error));
  WriteBinaryFile(game.path / "fa/base.png", base_png);

  ArtemisRenderer eyes_source(nullptr);
  eyes_source.Resize(2, 1);
  RuntimeTag eyes;
  eyes.name = "lyc";
  eyes.attributes["id"] = Value("0");
  eyes.attributes["color"] = Value("ff0000ff");
  eyes.attributes["width"] = Value(int64_t{1});
  eyes.attributes["height"] = Value(int64_t{1});
  REQUIRE(eyes_source.Execute(eyes, nullptr, &error));
  std::vector<uint8_t> eyes_png;
  REQUIRE(eyes_source.EncodeFramePng(2, 1, &eyes_png, &error));
  WriteBinaryFile(game.path / "fa/eyes.png", eyes_png);

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.frame().size() == 8);
  const std::vector<uint8_t> frame_before_face = runtime.frame();
  for (size_t offset = 0; offset < frame_before_face.size(); offset += 4) {
    REQUIRE((std::array<uint8_t, 4>{
                 frame_before_face[offset], frame_before_face[offset + 1],
                 frame_before_face[offset + 2],
                 frame_before_face[offset + 3]} ==
             std::array<uint8_t, 4>{0, 255, 0, 255}));
  }

  const auto wait_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (runtime.script_wait_reason() != "surface" &&
         std::chrono::steady_clock::now() < wait_deadline) {
    REQUIRE(runtime.Tick(1));
  }
  REQUIRE(runtime.script_wait_reason() == "surface");
  REQUIRE(runtime.frame() == frame_before_face);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (runtime.script_state() != ScriptRunState::kStopped &&
         std::chrono::steady_clock::now() < deadline) {
    REQUIRE(runtime.frame() == frame_before_face);
    REQUIRE(runtime.Tick(1));
    if (runtime.script_state() != ScriptRunState::kStopped) {
      // Loading the base can finish before the eyes layer. That intermediate
      // base-only face is private to the resumed native CommandLyc batch.
      REQUIRE(runtime.frame() == frame_before_face);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
  REQUIRE(runtime.frame().size() == 8);
  REQUIRE((std::array<uint8_t, 4>{
               runtime.frame()[0], runtime.frame()[1],
               runtime.frame()[2], runtime.frame()[3]} ==
           std::array<uint8_t, 4>{0, 0, 255, 255}));
  REQUIRE((std::array<uint8_t, 4>{
               runtime.frame()[4], runtime.frame()[5],
               runtime.frame()[6], runtime.frame()[7]} ==
           std::array<uint8_t, 4>{255, 0, 0, 255}));
}

TEST_CASE("Artemis restores native font cache atlas and index bundles") {
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-font-cache-" +
       std::to_string(std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count()))};
  WriteTextFile(game.path / "system/first.iet", "[exit]\n");

  ArtemisRenderer atlas_source(nullptr);
  atlas_source.Resize(2, 2);
  RuntimeTag solid;
  solid.name = "lyc";
  solid.attributes["id"] = Value("0");
  solid.attributes["color"] = Value("ff123456");
  solid.attributes["width"] = Value(int64_t{2});
  solid.attributes["height"] = Value(int64_t{2});
  std::string error;
  REQUIRE(atlas_source.Execute(solid, nullptr, &error));
  std::vector<uint8_t> atlas_png;
  REQUIRE(atlas_source.EncodeFramePng(2, 2, &atlas_png, &error));
  WriteBinaryFile(game.path / "cache/font0.png", atlas_png);

  // CFontCacheDumper serializes: count, face string, seven CProperty words,
  // atlas index, and an inclusive float rectangle.
  std::vector<uint8_t> index;
  AppendLe32(&index, 1);
  const std::string face = "_data/font/game.ttf";
  AppendLe32(&index, static_cast<uint32_t>(face.size()));
  index.insert(index.end(), face.begin(), face.end());
  AppendLe32(&index, 24);
  AppendLe32(&index, 0);
  AppendLe32(&index, 0);
  AppendLe32(&index, 0xff123456u);
  AppendLe32(&index, 0);
  AppendLe32(&index, 0);
  AppendLe32(&index, static_cast<uint32_t>('A'));
  AppendLe32(&index, 0);
  AppendLeFloat(&index, 0);
  AppendLeFloat(&index, 0);
  AppendLeFloat(&index, 1);
  AppendLeFloat(&index, 1);
  WriteBinaryFile(game.path / "cache/fontindex.dat", index);

  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  ArtemisTextRenderer text(&vfs);
  REQUIRE(text.RestoreFontCache("cache/font", &error));
  REQUIRE(error.empty());
  // Native Restore is deliberately a no-op when a requested cache is absent.
  REQUIRE(text.RestoreFontCache("cache/missing", &error));
  REQUIRE(error.empty());

  index.pop_back();
  WriteBinaryFile(game.path / "cache/brokenindex.dat", index);
  REQUIRE_FALSE(text.RestoreFontCache("cache/broken", &error));
  REQUIRE(error == "invalid Artemis font-cache surface");
}


TEST_CASE("Artemis runtime blocks script execution until transition evolution") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-transition-runtime-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="0" color="ffff0000" width="2" height="1"]
    [flip]
    [lyc id="0" color="ff0000ff" width="2" height="1"]
    [trans type="1" time="100" input="0"]
    [var name="g.after_transition" data="1"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);
  REQUIRE(runtime.debug_variable("g.after_transition") == "0");
  REQUIRE(runtime.Tick(50));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);
  REQUIRE(runtime.debug_variable("g.after_transition") == "0");
  REQUIRE(runtime.Tick(50));
  REQUIRE(runtime.debug_variable("g.after_transition") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
}

TEST_CASE("Artemis type-two transition loads its rule synchronously") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-transition-rule-sync-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="0" color="ffff0000" width="2" height="1"]
    [flip]
    [lyc id="0" color="ff0000ff" width="2" height="1"]
    [trans type="2" rule="image/rule/msgon" vague="16" time="100" input="0"]
    [var name="g.after_transition" data="1"]
    [exit]
  )IET");

  ArtemisRenderer source(nullptr);
  source.Resize(2, 1);
  RuntimeTag solid;
  solid.name = "lyc";
  solid.attributes["id"] = Value("0");
  solid.attributes["color"] = Value("ffffffff");
  solid.attributes["width"] = Value(int64_t{2});
  solid.attributes["height"] = Value(int64_t{1});
  std::string error;
  REQUIRE(source.Execute(solid, nullptr, &error));
  std::vector<uint8_t> png;
  REQUIRE(source.EncodeFramePng(2, 1, &png, &error));
  WriteBinaryFile(game.path / "image/rule/msgon.png", png);

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  // CArtemis::CommandTrans calls CSurfaceManager::Load(rule) directly. The
  // mask must never wait behind bindSurfaceAsync's scenario-image queue.
  REQUIRE(runtime.script_wait_reason() == "transition");
  REQUIRE(runtime.debug_deferred_surface_input_count() == 0u);
  REQUIRE(runtime.Tick(100));
  REQUIRE(runtime.debug_variable("g.after_transition") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
}

TEST_CASE("Artemis native read history survives global sidecars") {
  std::map<std::string, std::set<uint32_t>> history{
      {"scenario/chapter.asb", {0, 3, 91}}, {"system/ui.iet", {4}}};
  VariableStore::Frame variables;
  variables["g.route"] = Value("route1");
  std::vector<uint8_t> bytes;
  std::string error;
  REQUIRE(ArtemisStateCodec::EncodeNativeVariables(
      variables, 'G', 1003, &bytes, &error, history));
  ArtemisStateSnapshot decoded;
  REQUIRE(ArtemisStateCodec::Decode(bytes.data(), bytes.size(), &decoded, &error));
  REQUIRE(decoded.read_script_nodes == history);
  REQUIRE(decoded.persistent_variables.at("g.route").ToString() == "route1");
}

TEST_CASE("Artemis read-only skip stops on new nodes and survives restart") {
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-read-skip-" + std::to_string(
                         std::chrono::steady_clock::now().time_since_epoch().count()))};
  WriteTextFile(game.path / "system.ini", "[WINDOWS]\nWIDTH=2\nHEIGHT=1\nBOOT=system/first.iet\n");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [alreadyread mode="1"]
    [skip allow="1" unread="0"]
    [exec command="skip" mode="1"]
    [var name="g.was_read" data="$s.status.alreadyread"]
    [var name="g.skip_active" data="$s.status.commandskip"]
    [save]
    [stop]
  )IET");
  ArtemisRuntime first;
  first.SetWritablePath(game.path);
  const bool opened = first.Open(game.path);
  INFO(first.last_error());
  REQUIRE(opened);
  REQUIRE(first.debug_variable("g.was_read") == "0");
  REQUIRE(first.debug_variable("g.skip_active") == "0");
  ArtemisRuntime second;
  second.SetWritablePath(game.path);
  REQUIRE(second.Open(game.path));
  REQUIRE(second.debug_variable("g.was_read") == "1");
  REQUIRE(second.debug_variable("g.skip_active") == "1");
}

TEST_CASE("Artemis skippable transition publishes native clickskip state") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-transition-clickskip-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="s.clickskip" data="0"]
    [lyc id="0" color="ffff0000" width="2" height="1"]
    [flip]
    [lyc id="0" color="ff0000ff" width="2" height="1"]
    [trans type="1" time="1000" input="1"]
    [var name="g.after_transition" data="1"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);
  REQUIRE(runtime.debug_variable("s.clickskip") == "0");

  RuntimeInput input;
  input.type = RuntimeInputType::kPointerDown;
  input.x = 1;
  input.y = 0;
  runtime.SendInput(input);
  // Native writes s.clickskip in the same transition-status dispatch that
  // consumes the decide edge, before the resumed scenario can inspect it.
  REQUIRE(runtime.debug_variable("s.clickskip") == "1");
  REQUIRE(runtime.Tick(0));
  REQUIRE(runtime.debug_variable("g.after_transition") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
}

TEST_CASE("Artemis host visual delta cap preserves transition frames") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-visual-delta-cap-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="0" color="ffff0000" width="2" height="1"]
    [flip]
    [lyc id="0" color="ff0000ff" width="2" height="1"]
    [trans type="1" time="100" input="0"]
    [var name="g.after_transition" data="1"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  runtime.SetMaxVisualDeltaMs(34);
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForExternal);

  REQUIRE(runtime.Tick(500));
  REQUIRE(runtime.transition_active());
  REQUIRE(runtime.transition_elapsed_ms() == 34);
  REQUIRE(runtime.debug_variable("g.after_transition") == "0");

  REQUIRE(runtime.Tick(500));
  REQUIRE(runtime.transition_active());
  REQUIRE(runtime.transition_elapsed_ms() == 68);
  REQUIRE(runtime.debug_variable("g.after_transition") == "0");

  REQUIRE(runtime.Tick(500));
  REQUIRE(runtime.debug_variable("g.after_transition") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
}

TEST_CASE("Artemis runtime exposes capabilities and rejects unknown var systems") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-var-runtime-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="t.exe" system="get_exe_parameter"]
    [var name="g.exe_exists" system="var_exist" target="t.exe"]
    [var name="g.is_emote" system="is_emote"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.debug_variable("g.exe_exists") == "0");
  REQUIRE(runtime.debug_variable("g.is_emote") == "1");

  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="g.value" system="not_an_artemis_operation"]
  )IET");
  ArtemisRuntime invalid;
  REQUIRE_FALSE(invalid.Open(game.path));
  REQUIRE(invalid.last_error().find("unsupported Artemis var system operation") !=
          std::string::npos);
}

TEST_CASE("Artemis var deletion accepts native id target alias") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-var-delete-id-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [var name="t.config_sample" data="stale"]
    [var id="t.config_sample" system="delete"]
    [var name="g.deleted" system="var_exist" target="t.config_sample"]
    [var name="t.config_single" data="stale"]
    [var id="t.config_single" system="deletesingle"]
    [var name="g.single_deleted" system="var_exist" target="t.config_single"]
    [var name="g.after" data="1"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
  REQUIRE(runtime.debug_variable("g.deleted") == "0");
  REQUIRE(runtime.debug_variable("g.single_deleted") == "0");
  REQUIRE(runtime.debug_variable("g.after") == "1");
}

TEST_CASE("Artemis audio open failures log without aborting the script") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-missing-audio-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [seplay file="sound/does-not-exist.ogg"]
    [var name="g.after_missing_audio" data="1"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
  REQUIRE(runtime.debug_variable("g.after_missing_audio") == "1");
}


TEST_CASE("Artemis image and video open failures do not abort the script") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-missing-visual-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="missing" file="image/does-not-exist"]
    [video file="video/does-not-exist"]
    [var name="g.after_missing_visuals" data="1"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
  REQUIRE(runtime.debug_variable("g.after_missing_visuals") == "1");
}

TEST_CASE("Artemis opening macro advances past missing cut-in waits") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-missing-opening-cut-in-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=240
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [call file="system/mymacro.iet" label="mymacro"]
    [exit]
  )IET");
  WriteTextFile(game.path / "system/mymacro.iet", R"IET(
    *mymacro
    [lyc id="opening" file="_data/evimage/CUTIN/ab_missing_tex"]
    @
    [var name="g.after_missing_cut_in" data="1"]
    @
    [return]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_variable("g.after_missing_cut_in") == "0");

  REQUIRE(runtime.Tick(16));
  REQUIRE(runtime.debug_variable("g.after_missing_cut_in") == "1");
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
}

TEST_CASE("Artemis file command failures and cache clears do not abort") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-file-command-" +
                      std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=2
    HEIGHT=1
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [file command="copy" src="missing.bin" dst="copy.bin"]
    [file command="delete" target="missing.bin" save="1"]
    [file command="clear_cache"]
    [file command="unknown-native-fallthrough"]
    [var name="g.after_file_commands" data="1"]
    [exit]
  )IET");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kExited);
  REQUIRE(runtime.debug_variable("g.after_file_commands") == "1");
}

TEST_CASE("Artemis layer info matches native direct array and map layouts") {
  ArtemisRenderer renderer(nullptr);
  VariableStore variables;
  std::string error;

  RuntimeTag layer;
  layer.name = "lyc";
  layer.attributes["id"] = Value("10");
  layer.attributes["color"] = Value("ffffffff");
  layer.attributes["width"] = Value(int64_t{4});
  layer.attributes["height"] = Value(int64_t{3});
  REQUIRE(renderer.Execute(layer, &variables, &error));

  layer.attributes["id"] = Value("2");
  layer.attributes["width"] = Value(int64_t{2});
  layer.attributes["height"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(layer, &variables, &error));

  RuntimeTag property;
  property.name = "lyprop";
  property.attributes["id"] = Value("10");
  property.attributes["left"] = Value(int64_t{12});
  property.attributes["top"] = Value(int64_t{-3});
  property.attributes["alpha"] = Value(int64_t{123});
  property.attributes["xscale"] = Value(int64_t{80});
  property.attributes["yscale"] = Value(int64_t{120});
  property.attributes["rotate"] = Value(int64_t{15});
  property.attributes["layermode"] = Value("screen");
  property.attributes["negative"] = Value(int64_t{1});
  property.attributes["grayscale"] = Value(int64_t{1});
  property.attributes["colormultiply"] = Value("80402010");
  property.attributes["shader"] = Value("native-test-shader");
  REQUIRE(renderer.Execute(property, &variables, &error));

  RuntimeTag query;
  query.name = "var";
  query.attributes["system"] = Value("get_layer_info");
  query.attributes["name"] = Value("g.direct");
  query.attributes["id"] = Value("10");
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE_FALSE(variables.Exists("g.direct.size"));
  REQUIRE_FALSE(variables.Exists("g.direct.id"));
  REQUIRE(variables.Get("g.direct.left").ToNumber() == 12);
  REQUIRE(variables.Get("g.direct.top").ToNumber() == -3);
  REQUIRE(variables.Get("g.direct.width").ToNumber() == 4);
  REQUIRE(variables.Get("g.direct.height").ToNumber() == 3);
  REQUIRE(variables.Get("g.direct.alpha").ToNumber() == 123);
  REQUIRE(variables.Get("g.direct.xscale").ToNumber() == 80);
  REQUIRE(variables.Get("g.direct.yscale").ToNumber() == 120);
  REQUIRE(variables.Get("g.direct.rotate").ToNumber() == 15);
  REQUIRE(variables.Get("g.direct.layermode").ToNumber() == 4);
  REQUIRE(variables.Get("g.direct.negative").ToNumber() == 1);
  REQUIRE(variables.Get("g.direct.grayscale").ToNumber() == 1);
  REQUIRE(variables.Get("g.direct.colormultiply").ToNumber() ==
          int64_t{0x80402010u});
  REQUIRE(variables.Get("g.direct.shader").ToString() ==
          "native-test-shader");
  REQUIRE(variables.Get("g.direct.visible").ToNumber() == 1);

  variables.Set("g.missing.visible", Value(int64_t{77}));
  query.attributes["name"] = Value("g.missing");
  query.attributes["id"] = Value("not-present");
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("g.missing.visible").ToNumber() == 77);
  REQUIRE_FALSE(variables.Exists("g.missing.size"));

  query.attributes.erase("id");
  query.attributes["name"] = Value("g.array");
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("g.array.size").ToNumber() == 2);
  REQUIRE(variables.Get("g.array.0.id").ToString() == "2");
  REQUIRE(variables.Get("g.array.1.id").ToString() == "10");
  REQUIRE(variables.Get("g.array.1.layermode").ToNumber() == 4);

  query.attributes["name"] = Value("g.map");
  query.attributes["style"] = Value("map");
  REQUIRE(renderer.Execute(query, &variables, &error));
  REQUIRE(variables.Get("g.map.size").ToNumber() == 2);
  REQUIRE(variables.Get("g.map.2.id").ToString() == "2");
  REQUIRE(variables.Get("g.map.10.id").ToString() == "10");
  REQUIRE(variables.Get("g.map.10.width").ToNumber() == 4);
}

TEST_CASE("Artemis tweens follow native timing easing queue and finish semantics") {
  ArtemisRenderer renderer(nullptr);
  std::string error;
  RuntimeTag layer;
  layer.name = "lyc";
  layer.attributes["id"] = Value("20");
  layer.attributes["color"] = Value("ffffffff");
  layer.attributes["width"] = Value(int64_t{4});
  layer.attributes["height"] = Value(int64_t{4});
  REQUIRE(renderer.Execute(layer, nullptr, &error));

  VariableStore variables;
  const auto property = [&](const char* field) {
    RuntimeTag query;
    query.name = "var";
    query.attributes["system"] = Value("get_layer_info");
    query.attributes["name"] = Value("g.layer");
    query.attributes["id"] = Value("20");
    REQUIRE(renderer.Execute(query, &variables, &error));
    return variables.Get(std::string("g.layer.") + field).ToNumber();
  };

  RuntimeTag tween;
  tween.name = "lytween";
  tween.attributes["id"] = Value("20");
  tween.attributes["param"] = Value("left");
  tween.attributes["from"] = Value(int64_t{0});
  tween.attributes["to"] = Value(int64_t{100});
  tween.attributes["time"] = Value(int64_t{100});
  tween.attributes["delay"] = Value(int64_t{20});
  tween.attributes["loop"] = Value(int64_t{1});
  tween.attributes["yoyo"] = Value(int64_t{1});
  tween.attributes["loopdelay"] = Value(int64_t{10});
  tween.attributes["ease"] = Value("easein_quad");
  tween.attributes["sync"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(tween, &variables, &error));
  REQUIRE(property("left") == Catch::Approx(0));
  renderer.Update(0);
  renderer.Update(20);
  REQUIRE(property("left") == Catch::Approx(0));
  renderer.Update(50);
  REQUIRE(property("left") == Catch::Approx(25));
  const uint64_t tween_frame_serial = renderer.frame_serial();
  renderer.Update(0);
  REQUIRE(renderer.frame_serial() == tween_frame_serial);
  renderer.Update(50);
  REQUIRE(property("left") == Catch::Approx(0));
  renderer.Update(10);
  renderer.Update(50);
  REQUIRE(property("left") == Catch::Approx(25));
  renderer.Update(50);
  REQUIRE(property("left") == Catch::Approx(100));
  renderer.Update(10);
  renderer.Update(50);
  REQUIRE(property("left") == Catch::Approx(75));
  renderer.Update(50);
  REQUIRE(property("left") == Catch::Approx(0));
  const auto completions = renderer.DrainTweenCompletions();
  REQUIRE(completions.size() == 1u);
  REQUIRE(completions.front().sync);

  RuntimeTag open;
  open.name = "tweenset";
  REQUIRE(renderer.Execute(open, &variables, &error));
  tween.attributes.clear();
  tween.attributes["id"] = Value("20");
  tween.attributes["param"] = Value("left");
  tween.attributes["from"] = Value(int64_t{0});
  tween.attributes["to"] = Value(int64_t{10});
  tween.attributes["time"] = Value(int64_t{10});
  REQUIRE(renderer.Execute(tween, &variables, &error));
  tween.attributes["param"] = Value("top");
  tween.attributes["to"] = Value(int64_t{20});
  REQUIRE(renderer.Execute(tween, &variables, &error));
  RuntimeTag close;
  close.name = "/tweenset";
  REQUIRE(renderer.Execute(close, &variables, &error));
  renderer.Update(0);
  renderer.Update(10);
  REQUIRE(property("left") == Catch::Approx(10));
  REQUIRE(property("top") == Catch::Approx(0));
  renderer.Update(10);
  REQUIRE(property("top") == Catch::Approx(20));

  REQUIRE(renderer.Execute(open, &variables, &error));
  tween.attributes["param"] = Value("left");
  tween.attributes["from"] = Value(int64_t{10});
  tween.attributes["to"] = Value(int64_t{30});
  tween.attributes["time"] = Value(int64_t{1000});
  REQUIRE(renderer.Execute(tween, &variables, &error));
  tween.attributes["param"] = Value("top");
  tween.attributes["from"] = Value(int64_t{20});
  tween.attributes["to"] = Value(int64_t{40});
  REQUIRE(renderer.Execute(tween, &variables, &error));
  REQUIRE(renderer.Execute(close, &variables, &error));
  renderer.Update(0);
  RuntimeTag finish;
  finish.name = "lytweendel";
  finish.attributes["id"] = Value("20");
  REQUIRE(renderer.Execute(finish, &variables, &error));
  REQUIRE(property("left") == Catch::Approx(30));
  REQUIRE(property("top") == Catch::Approx(40));
}

TEST_CASE("Artemis takess preserves the stage surface consumed by savess") {
  ArtemisVfs vfs;
  ArtemisRenderer renderer(&vfs);
  renderer.Resize(4, 4);
  VariableStore variables;
  std::string error;

  RuntimeTag create;
  create.name = "lyc";
  create.attributes["id"] = Value("scene");
  create.attributes["color"] = Value("ffff0000");
  create.attributes["width"] = Value(int64_t{4});
  create.attributes["height"] = Value(int64_t{4});
  REQUIRE(renderer.Execute(create, &variables, &error));
  renderer.TakeScreenshot();

  std::vector<uint8_t> cached_before;
  REQUIRE(renderer.EncodeScreenshotPng(2, 2, &cached_before, &error));

  create.attributes["color"] = Value("ff0000ff");
  REQUIRE(renderer.Execute(create, &variables, &error));
  std::vector<uint8_t> cached_after;
  std::vector<uint8_t> live_after;
  REQUIRE(renderer.EncodeScreenshotPng(2, 2, &cached_after, &error));
  REQUIRE(renderer.EncodeFramePng(2, 2, &live_after, &error));
  REQUIRE(cached_after == cached_before);
  REQUIRE(live_after != cached_before);
}

TEST_CASE("Artemis lyc reads absolute save screenshot paths like native CFile") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-absolute-save-screenshot-" +
       std::to_string(unique))};
  WriteTextFile(game.path / "system/first.iet", "[exit]\n");

  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  const auto writable = game.path / "save";
  vfs.SetWritableRoot(writable);

  ArtemisRenderer source(&vfs);
  source.Resize(4, 4);
  VariableStore variables;
  std::string error;
  RuntimeTag color;
  color.name = "lyc";
  color.attributes["id"] = Value("scene");
  color.attributes["color"] = Value("ff336699");
  color.attributes["width"] = Value(int64_t{4});
  color.attributes["height"] = Value(int64_t{4});
  REQUIRE(source.Execute(color, &variables, &error));
  RuntimeTag flip;
  flip.name = "flip";
  REQUIRE(source.Execute(flip, &variables, &error));
  std::vector<uint8_t> png;
  REQUIRE(source.EncodeFramePng(4, 4, &png, &error));
  REQUIRE(vfs.WriteAll("screens/save0001.png", png, &storage_error));

  const std::string absolute =
      (writable / "screens/save0001.png").generic_u8string();
  ArtemisRenderer restored(&vfs);
  restored.Resize(4, 4);
  RuntimeTag thumbnail;
  thumbnail.name = "lyc";
  thumbnail.attributes["id"] = Value("thumbnail");
  thumbnail.attributes["file"] = Value(absolute);
  REQUIRE(restored.Execute(thumbnail, &variables, &error));
  REQUIRE(restored.Execute(flip, &variables, &error));
  REQUIRE(restored.frame() == source.frame());
}

TEST_CASE("Artemis PSD loader matches native raw and PackBits composites") {
  const auto make_header = [](uint16_t channels, uint32_t width,
                              uint32_t height, uint16_t compression) {
    std::vector<uint8_t> psd{'8', 'B', 'P', 'S'};
    AppendBe16(&psd, 1);
    psd.insert(psd.end(), 6u, 0u);
    AppendBe16(&psd, channels);
    AppendBe32(&psd, height);
    AppendBe32(&psd, width);
    AppendBe16(&psd, 8);
    AppendBe16(&psd, 3);
    AppendBe32(&psd, 0);
    AppendBe32(&psd, 0);
    AppendBe32(&psd, 0);
    AppendBe16(&psd, compression);
    return psd;
  };

  std::string error;
  RgbaImage decoded;
  std::vector<uint8_t> raw = make_header(3, 2, 1, 0);
  raw.insert(raw.end(), {10, 20, 30, 40, 50, 60});
  REQUIRE(ImageDecoder::Decode(raw.data(), raw.size(), "raw.psd", &decoded,
                               &error));
  REQUIRE(decoded.width == 2u);
  REQUIRE(decoded.height == 1u);
  REQUIRE(decoded.pixels ==
          std::vector<uint8_t>{10, 30, 50, 255, 20, 40, 60, 255});

  std::vector<uint8_t> rle = make_header(4, 3, 1, 1);
  for (int channel = 0; channel < 4; ++channel) AppendBe16(&rle, 4);
  rle.insert(rle.end(), {2, 192, 20, 99});
  rle.insert(rle.end(), {2, 128, 40, 88});
  rle.insert(rle.end(), {2, 255, 60, 77});
  rle.insert(rle.end(), {2, 128, 255, 0});
  REQUIRE(ImageDecoder::Decode(rle.data(), rle.size(), "rle.psd", &decoded,
                               &error));
  REQUIRE(decoded.pixels ==
          std::vector<uint8_t>{129, 1,   255, 128, 20, 40,
                               60,  255, 99,  88,  77, 0});

  std::vector<uint8_t> empty_alpha = make_header(4, 1, 1, 0);
  empty_alpha.insert(empty_alpha.end(), {11, 22, 33, 0});
  REQUIRE(ImageDecoder::Decode(empty_alpha.data(), empty_alpha.size(),
                               "empty-alpha.PSD", &decoded, &error));
  REQUIRE(decoded.pixels == std::vector<uint8_t>{11, 22, 33, 255});

  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-psd-" + std::to_string(unique))};
  WriteTextFile(game.path / "system/first.iet", "");
  WriteBinaryFile(game.path / "surface.PSD", raw);
  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  ArtemisRenderer renderer(&vfs);
  VariableStore variables;
  RuntimeTag create;
  create.name = "lyc";
  create.attributes["id"] = Value("psd");
  create.attributes["file"] = Value("surface");
  REQUIRE(renderer.Execute(create, &variables, &error));
}

TEST_CASE("Artemis lysave follows native CPng bottom-up row serialization") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-lysave-" + std::to_string(unique))};
  WriteTextFile(game.path / "system/first.iet", "");
  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  ArtemisRenderer renderer(&vfs);
  renderer.Resize(1, 2);
  VariableStore variables;
  std::string error;

  RuntimeTag top;
  top.name = "lyc";
  top.attributes["id"] = Value("top");
  top.attributes["color"] = Value("ffff0000");
  top.attributes["width"] = Value(int64_t{1});
  top.attributes["height"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(top, &variables, &error));
  RuntimeTag bottom = top;
  bottom.attributes["id"] = Value("bottom");
  bottom.attributes["color"] = Value("ff0000ff");
  bottom.attributes["top"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(bottom, &variables, &error));

  std::vector<uint8_t> source_png;
  REQUIRE(renderer.EncodeFramePng(1, 2, &source_png, &error));
  {
    std::ofstream output(game.path / "source.png", std::ios::binary);
    output.write(reinterpret_cast<const char*>(source_png.data()),
                 static_cast<std::streamsize>(source_png.size()));
    REQUIRE(output.good());
  }

  RuntimeTag image;
  image.name = "lyc";
  image.attributes["id"] = Value("image");
  image.attributes["file"] = Value("source.png");
  REQUIRE(renderer.Execute(image, &variables, &error));
  std::vector<uint8_t> saved_png;
  REQUIRE(renderer.EncodeLayerPng("image", 0, 0, &saved_png, &error));
  RgbaImage decoded;
  REQUIRE(ImageDecoder::Decode(saved_png.data(), saved_png.size(), "saved.png",
                               &decoded, &error));
  REQUIRE(decoded.width == 1u);
  REQUIRE(decoded.height == 2u);
  REQUIRE(decoded.pixels[0] == 0u);
  REQUIRE(decoded.pixels[2] == 255u);
  REQUIRE(decoded.pixels[4] == 255u);
  REQUIRE(decoded.pixels[6] == 0u);
}

TEST_CASE("Artemis lyrename moves the complete layer and event subtree") {
  ArtemisRuntime runtime;
  VariableStore variables;
  std::string error;
  RuntimeTag create;
  create.name = "lyc";
  create.attributes["id"] = Value("10");
  create.attributes["color"] = Value("ffffffff");
  create.attributes["width"] = Value(int64_t{4});
  create.attributes["height"] = Value(int64_t{4});
  REQUIRE(runtime.Execute(create, &variables, &error));
  create.attributes["id"] = Value("10.child");
  create.attributes["width"] = Value(int64_t{2});
  create.attributes["height"] = Value(int64_t{2});
  REQUIRE(runtime.Execute(create, &variables, &error));

  RuntimeTag event;
  event.name = "lyevent";
  event.attributes["id"] = Value("10.child");
  event.attributes["type"] = Value("click");
  event.attributes["label"] = Value("clicked");
  REQUIRE(runtime.Execute(event, &variables, &error));

  RuntimeTag change_message;
  change_message.name = "chgmsg";
  change_message.attributes["id"] = Value("10.message");
  REQUIRE(runtime.Execute(change_message, &variables, &error));
  RuntimeTag font_init;
  font_init.name = "fontinit";
  REQUIRE(runtime.Execute(font_init, &variables, &error));

  RuntimeTag rename;
  rename.name = "lyrename";
  rename.attributes["id"] = Value("10");
  rename.attributes["to"] = Value("20");
  REQUIRE(runtime.Execute(rename, &variables, &error));
  const std::vector<std::string> ids = runtime.layer_ids();
  REQUIRE(std::find(ids.begin(), ids.end(), "10") == ids.end());
  REQUIRE(std::find(ids.begin(), ids.end(), "10.child") == ids.end());
  REQUIRE(std::find(ids.begin(), ids.end(), "10.message") == ids.end());
  REQUIRE(std::find(ids.begin(), ids.end(), "20") != ids.end());
  REQUIRE(std::find(ids.begin(), ids.end(), "20.child") != ids.end());
  REQUIRE(std::find(ids.begin(), ids.end(), "20.message") != ids.end());
  const std::vector<aetherinternal::artemis::runtime::RuntimeUiTarget> targets =
      runtime.click_targets();
  REQUIRE(targets.size() == 1u);
  REQUIRE(targets[0].id == "20.child");
}

TEST_CASE("Artemis lyedit matches native pixel modes and clipped blend") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-lyedit-" + std::to_string(unique))};
  WriteTextFile(game.path / "system/first.iet", "");
  ArtemisVfs vfs;
  PfError storage_error;
  REQUIRE(vfs.Mount(game.path, {}, &storage_error));
  ArtemisRenderer renderer(&vfs);
  renderer.Resize(2, 2);
  VariableStore variables;
  std::string error;

  const auto edit_pixel = [&](const std::string& source,
                              const std::string& mode,
                              const std::string& color = std::string()) {
    RuntimeTag create;
    create.name = "lyc";
    create.attributes["id"] = Value("edit");
    create.attributes["color"] = Value(source);
    create.attributes["width"] = Value(int64_t{1});
    create.attributes["height"] = Value(int64_t{1});
    REQUIRE(renderer.Execute(create, &variables, &error));
    RuntimeTag edit;
    edit.name = "lyedit";
    edit.attributes["id"] = Value("edit");
    edit.attributes["mode"] = Value(mode);
    if (!color.empty()) edit.attributes["color"] = Value(color);
    REQUIRE(renderer.Execute(edit, &variables, &error));
    std::vector<uint8_t> png;
    REQUIRE(renderer.EncodeLayerPng("edit", 0, 0, &png, &error));
    RgbaImage decoded;
    REQUIRE(ImageDecoder::Decode(png.data(), png.size(), "edit.png", &decoded,
                                 &error));
    REQUIRE(decoded.pixels.size() == 4u);
    return std::array<uint8_t, 4>{decoded.pixels[0], decoded.pixels[1],
                                  decoded.pixels[2], decoded.pixels[3]};
  };

  REQUIRE(edit_pixel("ff102030", "negative") ==
          std::array<uint8_t, 4>{0xef, 0xdf, 0xcf, 0xff});
  const int gray = static_cast<int>(0x64 * 0.29891f + 0x96 * 0.58661f +
                                    0xc8 * 0.11448f);
  REQUIRE(edit_pixel("ff6496c8", "gray") ==
          std::array<uint8_t, 4>{static_cast<uint8_t>(gray),
                                  static_cast<uint8_t>(gray),
                                  static_cast<uint8_t>(gray), 0xff});
  REQUIRE(edit_pixel("ff6496c8", "sepia") ==
          std::array<uint8_t, 4>{static_cast<uint8_t>((gray * 240) >> 8),
                                  static_cast<uint8_t>((gray * 200) >> 8),
                                  static_cast<uint8_t>((gray * 145) >> 8),
                                  0xff});
  REQUIRE(edit_pixel("400a141e", "add", "201e2832") ==
          std::array<uint8_t, 4>{40, 60, 80, 96});
  REQUIRE(edit_pixel("ff808080", "multiply", "ff808080") ==
          std::array<uint8_t, 4>{64, 64, 64, 0xff});

  ArtemisRenderer overlay_source(&vfs);
  overlay_source.Resize(2, 2);
  RuntimeTag red;
  red.name = "lyc";
  red.attributes["id"] = Value("red");
  red.attributes["color"] = Value("ffff0000");
  red.attributes["width"] = Value(int64_t{1});
  red.attributes["height"] = Value(int64_t{1});
  REQUIRE(overlay_source.Execute(red, &variables, &error));
  std::vector<uint8_t> overlay_png;
  REQUIRE(overlay_source.EncodeFramePng(2, 2, &overlay_png, &error));
  {
    std::ofstream output(game.path / "overlay.png", std::ios::binary);
    output.write(reinterpret_cast<const char*>(overlay_png.data()),
                 static_cast<std::streamsize>(overlay_png.size()));
    REQUIRE(output.good());
  }
  RuntimeTag destination;
  destination.name = "lyc";
  destination.attributes["id"] = Value("edit");
  destination.attributes["color"] = Value("ff000000");
  destination.attributes["width"] = Value(int64_t{2});
  destination.attributes["height"] = Value(int64_t{2});
  REQUIRE(renderer.Execute(destination, &variables, &error));
  RuntimeTag blend;
  blend.name = "lyedit";
  blend.attributes["id"] = Value("edit");
  blend.attributes["mode"] = Value("blend");
  blend.attributes["file"] = Value("overlay.png");
  blend.attributes["left"] = Value(int64_t{1});
  blend.attributes["top"] = Value(int64_t{1});
  REQUIRE(renderer.Execute(blend, &variables, &error));
  std::vector<uint8_t> live_png;
  REQUIRE(renderer.EncodeFramePng(2, 2, &live_png, &error));
  const std::vector<uint8_t>& frame = renderer.frame();
  REQUIRE(frame[4] == 0u);
  REQUIRE(frame[6] == 0u);
  REQUIRE(frame[12] == 255u);
  REQUIRE(frame[13] == 0u);
  REQUIRE(frame[14] == 0u);
}

TEST_CASE("Artemis save restores script variables stack and visual state") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-save-game-" + std::to_string(unique))};
  const auto writable = game.path / "writable";
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=320
    HEIGHT=180
    BOOT=system/first.iet
    SAVEPATH=vendor/title
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [lyc id="scene" color="ff336699" width="8" height="8"]
    [takess]
    [savess file="thumb" width="16" height="9"]
    [lysave id="scene" file="layer" width="4" height="4"]
    [file command="copy" src="vendor/title/thumb.png" dst="vendor/title/thumb-copy.png"]
    [var name="chapter" data="1"]
    [var name="g.value" data="1"]
    [var name="s.custom" data="1"]
    [var name="t.transient" data="1"]
    [save file="slot.dat"]
    @
    [var name="chapter" data="2"]
    [var name="g.value" data="2"]
    [var name="s.custom" data="2"]
    [var name="t.transient" data="2"]
    [lydel id="scene"]
    @
    [load file="slot.dat" type="0"]
  )IET");

  ArtemisRuntime runtime;
  runtime.SetWritablePath(writable);
  REQUIRE(runtime.Open(game.path));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_variable("chapter") == "1");
  REQUIRE(runtime.debug_variable("g.value") == "1");
  REQUIRE(runtime.debug_variable("s.custom") == "1");
  REQUIRE(runtime.debug_variable("t.transient") == "1");
  REQUIRE(runtime.layer_count() == 1u);
  REQUIRE(std::filesystem::is_regular_file(
      writable / "vendor/title/slot.dat"));
  REQUIRE(std::filesystem::is_regular_file(
      writable / "vendor/title/thumb.png"));
  REQUIRE(std::filesystem::is_regular_file(
      writable / "vendor/title/layer.png"));
  REQUIRE(std::filesystem::file_size(writable / "vendor/title/thumb.png") > 32u);
  std::ifstream layer_input(writable / "vendor/title/layer.png",
                            std::ios::binary);
  std::vector<uint8_t> layer_png((std::istreambuf_iterator<char>(layer_input)),
                                 std::istreambuf_iterator<char>());
  REQUIRE(layer_png.size() > 24u);
  const auto png_be32 = [&](size_t offset) {
    return (static_cast<uint32_t>(layer_png[offset]) << 24u) |
           (static_cast<uint32_t>(layer_png[offset + 1u]) << 16u) |
           (static_cast<uint32_t>(layer_png[offset + 2u]) << 8u) |
           static_cast<uint32_t>(layer_png[offset + 3u]);
  };
  REQUIRE(png_be32(16u) == 8u);
  REQUIRE(png_be32(20u) == 8u);
  REQUIRE(std::filesystem::file_size(writable / "vendor/title/thumb-copy.png") ==
          std::filesystem::file_size(writable / "vendor/title/thumb.png"));

  RuntimeInput press;
  press.type = RuntimeInputType::kPointerDown;
  press.pointer_id = 1;
  runtime.SendInput(press);
  press.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(press);
  REQUIRE(runtime.Tick(16));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_variable("chapter") == "2");
  REQUIRE(runtime.debug_variable("g.value") == "2");
  REQUIRE(runtime.debug_variable("s.custom") == "2");
  REQUIRE(runtime.debug_variable("t.transient") == "2");
  REQUIRE(runtime.layer_count() == 0u);

  press.type = RuntimeInputType::kPointerDown;
  runtime.SendInput(press);
  press.type = RuntimeInputType::kPointerUp;
  runtime.SendInput(press);
  REQUIRE(runtime.Tick(16));
  REQUIRE(runtime.script_state() == ScriptRunState::kWaitingForInput);
  REQUIRE(runtime.debug_variable("chapter") == "1");
  REQUIRE(runtime.debug_variable("g.value") == "2");
  REQUIRE(runtime.debug_variable("s.custom") == "2");
  REQUIRE(runtime.debug_variable("t.transient") == "0");
  REQUIRE(runtime.layer_count() == 1u);

  std::ifstream input(writable / "vendor/title/slot.dat", std::ios::binary);
  std::vector<uint8_t> encoded((std::istreambuf_iterator<char>(input)),
                               std::istreambuf_iterator<char>());
  REQUIRE(encoded.size() > 12u);
  REQUIRE(std::string(encoded.begin(), encoded.begin() + 3u) == "BOW");
  REQUIRE(encoded[3] == static_cast<uint8_t>('S'));
  REQUIRE((static_cast<uint32_t>(encoded[4]) |
           static_cast<uint32_t>(encoded[5]) << 8u |
           static_cast<uint32_t>(encoded[6]) << 16u |
           static_cast<uint32_t>(encoded[7]) << 24u) == 1003u);
  const auto little_u32 = [](const std::vector<uint8_t>& bytes,
                             size_t offset) {
    return static_cast<uint32_t>(bytes[offset]) |
           static_cast<uint32_t>(bytes[offset + 1u]) << 8u |
           static_cast<uint32_t>(bytes[offset + 2u]) << 16u |
           static_cast<uint32_t>(bytes[offset + 3u]) << 24u;
  };
  std::vector<uint8_t> serializer(little_u32(encoded, 8u));
  uLongf serializer_size = static_cast<uLongf>(serializer.size());
  REQUIRE(uncompress(serializer.data(), &serializer_size,
                     encoded.data() + 12u,
                     static_cast<uLong>(encoded.size() - 12u)) == Z_OK);
  REQUIRE(serializer_size == serializer.size());
  const uint32_t data_end =
      little_u32(serializer, serializer.size() - 4u);
  REQUIRE(data_end < serializer.size() - 4u);
  // Root CSaveData plus one CCaret, its local CArtemisVariables object, the
  // top-level variables/font/backlog/key-config objects, the two live script
  // blocks, and twelve always-serialized singleton CScriptBlock objects.
  REQUIRE(little_u32(serializer, data_end) == 21u);
  size_t root_directory = data_end + 4u;
  for (uint32_t scope = 1; scope < little_u32(serializer, data_end);
       ++scope) {
    root_directory +=
        8u + static_cast<size_t>(little_u32(serializer, root_directory + 4u)) *
                 8u;
  }
  // SerializePostwork stores completed children first and the root last.
  REQUIRE(little_u32(serializer, root_directory) == 0u);
  // CSaveData::Serialize writes 75 native root fields unconditionally. Aether
  // appends one extension field after them without disturbing native order.
  REQUIRE(little_u32(serializer, root_directory + 4u) == 76u);
  REQUIRE(little_u32(serializer, root_directory + 8u) == 1u);
  REQUIRE(little_u32(serializer, root_directory + 16u) == 72u);
  REQUIRE(little_u32(serializer, root_directory + 8u + 75u * 8u) ==
          0x48544541u);
  ArtemisStateSnapshot decoded;
  std::string codec_error;
  REQUIRE(ArtemisStateCodec::Decode(encoded.data(), encoded.size(), &decoded,
                                    &codec_error));
  REQUIRE(decoded.persistent_variables.at("chapter").ToString() == "1");
  REQUIRE(decoded.persistent_variables.find("g.value") ==
          decoded.persistent_variables.end());
  REQUIRE(decoded.persistent_variables.find("s.custom") ==
          decoded.persistent_variables.end());
  REQUIRE(decoded.persistent_variables.find("t.transient") ==
          decoded.persistent_variables.end());
  REQUIRE(decoded.script_frames.size() == 1u);
  // The Aether extension supplies the exact script snapshot, while runtime
  // state now comes from the compact native graph beside it.
  REQUIRE(decoded.runtime_journal.size() == 5u);
  REQUIRE(decoded.runtime_journal[0].name == "fontdefault");
  REQUIRE(decoded.runtime_journal[1].name == "lyc");
  REQUIRE(decoded.runtime_journal[2].name == "takess");
  REQUIRE(decoded.runtime_journal[3].name ==
          "__aether_restore_message_state");
  REQUIRE(decoded.runtime_journal[4].name ==
          "__aether_restore_runtime_state");

  // Versions 1000/1001 store the same serializer stream directly after the
  // eight-byte BOW header, without the 1002+ uncompressed-size word.
  std::vector<uint8_t> legacy = {'B', 'O', 'W', 'S'};
  AppendLe32(&legacy, 1001u);
  legacy.insert(legacy.end(), serializer.begin(), serializer.end());
  REQUIRE(ArtemisStateCodec::Decode(legacy.data(), legacy.size(), &decoded,
                                    &codec_error));
  REQUIRE(decoded.runtime_journal.size() == 5u);

  // Remove only the optional extension directory entry. The
  // remaining bytes are a native CSaveData field 3/4/30 object graph and
  // must still restore without relying on AETHSAVE.
  std::vector<uint8_t> native_only_serializer = serializer;
  const size_t extension_field = root_directory + 8u + 75u * 8u;
  native_only_serializer[extension_field] = 0xef;
  native_only_serializer[extension_field + 1u] = 0xbe;
  native_only_serializer[extension_field + 2u] = 0xad;
  native_only_serializer[extension_field + 3u] = 0xde;
  std::vector<uint8_t> native_only = {'B', 'O', 'W', 'S'};
  AppendLe32(&native_only, 1001u);
  native_only.insert(native_only.end(), native_only_serializer.begin(),
                     native_only_serializer.end());
  REQUIRE(ArtemisStateCodec::Decode(native_only.data(), native_only.size(),
                                    &decoded, &codec_error));
  REQUIRE(decoded.script_frames.size() == 1u);
  REQUIRE(decoded.local_variables.size() == 1u);
  REQUIRE(decoded.script_frames[0].file == "system/first.iet");
  REQUIRE(decoded.runtime_journal.size() == 5u);
  REQUIRE(decoded.runtime_journal[0].name == "fontdefault");
  REQUIRE(decoded.runtime_journal[1].name == "lyc");
  REQUIRE(decoded.runtime_journal[1].attributes.at("id").ToString() ==
          "scene");
  REQUIRE(decoded.runtime_journal[2].name == "takess");
  REQUIRE(decoded.runtime_journal[3].name ==
          "__aether_restore_message_state");
  REQUIRE(decoded.runtime_journal[3].attributes.at("current").ToString()
              .empty());
  REQUIRE(decoded.runtime_journal[4].name ==
          "__aether_restore_runtime_state");
  REQUIRE(decoded.runtime_journal[4]
              .attributes.at("automode_allowed")
              .ToNumber() == 0);

  encoded.back() ^= 0x80u;
  REQUIRE_FALSE(ArtemisStateCodec::Decode(encoded.data(), encoded.size(),
                                          &decoded, &codec_error));
  REQUIRE(codec_error == "Artemis save integrity check failed");
}

TEST_CASE(
    "Artemis memory save restores input configuration but clears live skip") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-runtime-state-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=64
    HEIGHT=64
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", "@");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  VariableStore variables;
  std::string error;

  RuntimeTag automode;
  automode.name = "automode";
  automode.attributes["allow"] = Value("1");
  automode.attributes["stopbyclick"] = Value("1");
  automode.attributes["stopbystop"] = Value("1");
  automode.attributes["syncse"] = Value("voice,system");
  REQUIRE(runtime.Execute(automode, &variables, &error));
  RuntimeTag skip;
  skip.name = "skip";
  skip.attributes["allow"] = Value("1");
  skip.attributes["unread"] = Value("1");
  REQUIRE(runtime.Execute(skip, &variables, &error));
  RuntimeTag execute;
  execute.name = "exec";
  execute.attributes["command"] = Value("automode");
  execute.attributes["mode"] = Value("1");
  REQUIRE(runtime.Execute(execute, &variables, &error));
  execute.attributes["command"] = Value("skip");
  REQUIRE(runtime.Execute(execute, &variables, &error));
  RuntimeTag autosave;
  autosave.name = "autosave";
  autosave.attributes["allow"] = Value("2");
  REQUIRE(runtime.Execute(autosave, &variables, &error));
  REQUIRE(runtime.debug_variable("s.status.automode") == "1");
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "1");

  Value memory;
  REQUIRE(runtime.EngineOperation("saveToMemory", {}, &memory, &error));
  REQUIRE(memory.is_string());
  REQUIRE(memory.ToString().size() > 32u);

  // Saves from older Aether builds included both live flags in the private
  // extension. Keep this migration case explicit: native Deserialize ignores
  // saved skip activity and clears both modes after loading.
  ArtemisStateSnapshot legacy_snapshot;
  const std::string memory_bytes = memory.ToString();
  REQUIRE(ArtemisStateCodec::Decode(memory_bytes.data(), memory_bytes.size(),
                                    &legacy_snapshot, &error));
  auto legacy_runtime_state = std::find_if(
      legacy_snapshot.runtime_journal.begin(),
      legacy_snapshot.runtime_journal.end(), [](const RuntimeTag& tag) {
        return tag.name == "__aether_restore_runtime_state";
      });
  REQUIRE(legacy_runtime_state != legacy_snapshot.runtime_journal.end());
  legacy_runtime_state->attributes["command_skip_enabled"] =
      Value(int64_t{1});
  legacy_runtime_state->attributes["control_skip_enabled"] =
      Value(int64_t{1});
  std::vector<uint8_t> legacy_encoded;
  REQUIRE(ArtemisStateCodec::Encode(legacy_snapshot, &legacy_encoded, &error));
  memory = Value(std::string(
      reinterpret_cast<const char*>(legacy_encoded.data()),
      legacy_encoded.size()));

  automode.attributes["allow"] = Value("0");
  REQUIRE(runtime.Execute(automode, &variables, &error));
  skip.attributes["allow"] = Value("0");
  REQUIRE(runtime.Execute(skip, &variables, &error));
  REQUIRE(runtime.debug_variable("s.status.automode") == "0");
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "0");

  Value ignored;
  REQUIRE(runtime.EngineOperation("loadFromMemory", {memory}, &ignored,
                                  &error));
  REQUIRE(runtime.debug_variable("s.status.automode") == "1");
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "0");
  REQUIRE(runtime.debug_variable("s.status.controlskip") == "0");

  // The persistent skip configuration is restored, so the mode remains
  // available even though its transient active state was cleared.
  execute.attributes["command"] = Value("skip");
  execute.attributes["mode"] = Value("1");
  REQUIRE(runtime.Execute(execute, &variables, &error));
  REQUIRE(runtime.debug_variable("s.status.commandskip") == "1");
  execute.attributes["mode"] = Value("0");
  REQUIRE(runtime.Execute(execute, &variables, &error));

  // A second save proves the internal restore tag is consumed rather than
  // accumulating as a fake native field-53 command.
  Value roundtrip;
  REQUIRE(runtime.EngineOperation("saveToMemory", {}, &roundtrip, &error));
  ArtemisStateSnapshot decoded;
  const std::string roundtrip_bytes = roundtrip.ToString();
  REQUIRE(ArtemisStateCodec::Decode(
      roundtrip_bytes.data(), roundtrip_bytes.size(), &decoded, &error));
  REQUIRE(std::count_if(
              decoded.runtime_journal.begin(),
              decoded.runtime_journal.end(),
              [](const RuntimeTag& tag) {
                return tag.name == "__aether_restore_runtime_state";
              }) == 1);
}

TEST_CASE("Artemis memory restore ignores an unknown journal command") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-unknown-journal-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=64
    HEIGHT=64
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", "[stop]\n");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  std::string error;
  Value memory;
  REQUIRE(runtime.EngineOperation("saveToMemory", {}, &memory, &error));

  ArtemisStateSnapshot snapshot;
  const std::string bytes = memory.ToString();
  REQUIRE(ArtemisStateCodec::Decode(bytes.data(), bytes.size(), &snapshot,
                                    &error));
  RuntimeTag unknown;
  unknown.name = "compatibility_macro_without_runtime_handler";
  snapshot.runtime_journal.push_back(std::move(unknown));
  std::vector<uint8_t> encoded;
  REQUIRE(ArtemisStateCodec::Encode(snapshot, &encoded, &error));

  ArtemisRuntime restored;
  REQUIRE(restored.Open(game.path));
  Value ignored;
  REQUIRE(restored.EngineOperation(
      "loadFromMemory",
      {Value(std::string(reinterpret_cast<const char*>(encoded.data()),
                         encoded.size()))},
      &ignored, &error));
  REQUIRE(error.empty());
  REQUIRE(restored.script_state() != ScriptRunState::kError);
}

TEST_CASE(
    "Artemis save omits fullscreen videos and scrubs legacy journal copies") {
  const auto unique =
      std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{
      std::filesystem::temp_directory_path() /
      ("aether-artemis-fullscreen-video-save-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    WIDTH=64
    HEIGHT=64
    BOOT=system/first.iet
  )INI");
  WriteTextFile(game.path / "system/first.iet", "[stop]\n");

  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  VariableStore variables;
  std::string error;

  // A missing fullscreen movie still exercises the command boundary. Native
  // CommandVideo returns after its open failure without adding the command to
  // CSaveData, and an id-less movie would not be serializable even if it had
  // opened successfully.
  RuntimeTag fullscreen;
  fullscreen.name = "video";
  fullscreen.attributes["file"] = Value("startup-logo-does-not-exist");
  REQUIRE(runtime.Execute(fullscreen, &variables, &error));

  Value memory;
  REQUIRE(runtime.EngineOperation("saveToMemory", {}, &memory, &error));
  ArtemisStateSnapshot decoded;
  const std::string bytes = memory.ToString();
  REQUIRE(ArtemisStateCodec::Decode(bytes.data(), bytes.size(), &decoded,
                                    &error));
  const auto is_fullscreen_video = [](const RuntimeTag& tag) {
    return tag.name == "video" &&
           tag.attributes.find("id") == tag.attributes.end();
  };
  REQUIRE(std::none_of(decoded.runtime_journal.begin(),
                       decoded.runtime_journal.end(),
                       is_fullscreen_video));

  // Recreate an old runtime save containing the historical bug. Loading
  // must neither execute the startup movie nor retain it in the next save.
  decoded.runtime_journal.insert(decoded.runtime_journal.begin(), fullscreen);
  std::vector<uint8_t> legacy_bytes;
  REQUIRE(ArtemisStateCodec::Encode(decoded, &legacy_bytes, &error));

  ArtemisRuntime restored;
  REQUIRE(restored.Open(game.path));
  Value ignored;
  REQUIRE(restored.EngineOperation(
      "loadFromMemory",
      {Value(std::string(reinterpret_cast<const char*>(legacy_bytes.data()),
                         legacy_bytes.size()))},
      &ignored, &error));
  const auto coverage = restored.native_command_coverage();
  REQUIRE(std::find(coverage.begin(), coverage.end(), "video") ==
          coverage.end());

  Value roundtrip;
  REQUIRE(restored.EngineOperation("saveToMemory", {}, &roundtrip, &error));
  const std::string roundtrip_bytes = roundtrip.ToString();
  REQUIRE(ArtemisStateCodec::Decode(roundtrip_bytes.data(),
                                    roundtrip_bytes.size(), &decoded, &error));
  REQUIRE(std::none_of(decoded.runtime_journal.begin(),
                       decoded.runtime_journal.end(),
                       is_fullscreen_video));
}

TEST_CASE("Artemis save compacts native BGM singleton and omits sound effects") {
  ArtemisStateSnapshot snapshot;
  snapshot.script_state = 1u;
  snapshot.script_frames.push_back(
      ArtemisSavedScriptFrame{"system/first.iet", 1u});
  snapshot.local_variables.emplace_back();

  RuntimeTag old_bgm;
  old_bgm.name = "splay";
  old_bgm.attributes["file"] = Value("sound/old-bgm.ogg");
  old_bgm.attributes["loop"] = Value(int64_t{1});
  RuntimeTag old_effect;
  old_effect.name = "seplay";
  old_effect.attributes["id"] = Value("old-effect");
  old_effect.attributes["file"] = Value("sound/old-effect.ogg");
  RuntimeTag new_bgm;
  new_bgm.name = "sxfade";
  new_bgm.attributes["file"] = Value("sound/current-bgm.ogg");
  new_bgm.attributes["loop"] = Value(int64_t{1});
  new_bgm.attributes["gain"] = Value(int64_t{800});
  RuntimeTag fade;
  fade.name = "sfade";
  fade.attributes["gain"] = Value(int64_t{650});
  RuntimeTag pan;
  pan.name = "span";
  pan.attributes["pan"] = Value(int64_t{-125});
  RuntimeTag current_layer;
  current_layer.name = "lyc";
  current_layer.attributes["id"] = Value("scene");
  current_layer.attributes["color"] = Value("ff010203");
  current_layer.attributes["width"] = Value(int64_t{1});
  current_layer.attributes["height"] = Value(int64_t{1});
  snapshot.runtime_journal = {
      old_bgm, old_effect, new_bgm, fade, pan, current_layer};

  std::vector<uint8_t> encoded;
  std::string error;
  REQUIRE(ArtemisStateCodec::Encode(snapshot, &encoded, &error));
  ArtemisStateSnapshot decoded;
  REQUIRE(ArtemisStateCodec::Decode(encoded.data(), encoded.size(), &decoded,
                                    &error));
  const auto bgm = std::find_if(
      decoded.runtime_journal.begin(), decoded.runtime_journal.end(),
      [](const RuntimeTag& tag) {
        return tag.name == "splay" || tag.name == "sxfade";
      });
  REQUIRE(bgm != decoded.runtime_journal.end());
  REQUIRE(bgm->name == "sxfade");
  REQUIRE(bgm->attributes.at("file").ToString() ==
          "sound/current-bgm.ogg");
  REQUIRE(bgm->attributes.at("gain").ToNumber() == 650);
  REQUIRE(bgm->attributes.at("pan").ToNumber() == -125);
  REQUIRE(std::count_if(
              decoded.runtime_journal.begin(), decoded.runtime_journal.end(),
              [](const RuntimeTag& tag) {
                return tag.name == "splay" || tag.name == "sxfade";
              }) == 1);
  REQUIRE(std::none_of(
      decoded.runtime_journal.begin(), decoded.runtime_journal.end(),
      [](const RuntimeTag& tag) { return tag.name == "seplay"; }));
  REQUIRE(std::any_of(
      decoded.runtime_journal.begin(), decoded.runtime_journal.end(),
      [](const RuntimeTag& tag) { return tag.name == "lyc"; }));
}

TEST_CASE("Artemis saved queue delimiters cannot capture later UI tweens") {
  const bool legacy = GENERATE(false, true);
  ArtemisStateSnapshot snapshot;
  snapshot.script_state = 1u;
  snapshot.script_frames.push_back(
      ArtemisSavedScriptFrame{"system/first.iet", 1u});
  snapshot.local_variables.emplace_back();
  RuntimeTag open;
  open.name = legacy ? "queuopen" : "tweenset";
  RuntimeTag close;
  close.name = legacy ? "/queuopen" : "/tweenset";
  snapshot.runtime_journal = {open, close};
  std::vector<uint8_t> bytes;
  std::string error;
  REQUIRE(ArtemisStateCodec::Encode(snapshot, &bytes, &error));
  if (legacy) {
    // Recreate field 53 from an older writer without relying on proprietary
    // save data. Equal-length placeholder names preserve all native offsets.
    const auto u32 = [](const std::vector<uint8_t>& data, size_t offset) {
      return static_cast<uint32_t>(data[offset]) |
             static_cast<uint32_t>(data[offset + 1u]) << 8u |
             static_cast<uint32_t>(data[offset + 2u]) << 16u |
             static_cast<uint32_t>(data[offset + 3u]) << 24u;
    };
    std::vector<uint8_t> serializer(u32(bytes, 8u));
    uLongf size = serializer.size();
    REQUIRE(uncompress(serializer.data(), &size, bytes.data() + 12u,
                       bytes.size() - 12u) == Z_OK);
    const uint32_t end = u32(serializer, serializer.size() - 4u);
    size_t root = end + 4u;
    for (uint32_t scope = 1; scope < u32(serializer, end); ++scope) {
      root += 8u + static_cast<size_t>(u32(serializer, root + 4u)) * 8u;
    }
    // Disable the optional Aether extension to exercise native graph import.
    for (uint32_t field = 0; field < u32(serializer, root + 4u); ++field) {
      const size_t offset = root + 8u + static_cast<size_t>(field) * 8u;
      if (u32(serializer, offset) == 0x48544541u) serializer[offset] = 0xef;
    }
    const std::string before = "queuopen";
    const std::string after = "tweenset";
    size_t replaced = 0;
    auto cursor = serializer.begin();
    while ((cursor = std::search(cursor, serializer.end(),
                                 before.begin(), before.end())) !=
           serializer.end()) {
      std::copy(after.begin(), after.end(), cursor);
      cursor += after.size();
      ++replaced;
    }
    REQUIRE(replaced >= 4u);  // Both map keys and both command names.
    bytes = {'B', 'O', 'W', 'S'};
    AppendLe32(&bytes, 1001u);
    bytes.insert(bytes.end(), serializer.begin(), serializer.end());
  }
  ArtemisStateSnapshot decoded;
  REQUIRE(ArtemisStateCodec::Decode(bytes.data(), bytes.size(), &decoded, &error));
  ArtemisRenderer renderer(nullptr);
  renderer.Resize(1, 1);
  for (const RuntimeTag& tag : decoded.runtime_journal) {
    if (tag.name == "tweenset" || tag.name == "/tweenset") {
      REQUIRE(renderer.Execute(tag, nullptr, &error));
    }
  }
  RuntimeTag layer;
  layer.name = "lyc";
  layer.attributes = {{"id", Value("dock.button")},
                      {"color", Value("ffffffff")},
                      {"width", Value(int64_t{1})},
                      {"height", Value(int64_t{1})}};
  REQUIRE(renderer.Execute(layer, nullptr, &error));
  RuntimeTag tween;
  tween.name = "lytween";
  tween.attributes = {{"id", Value("dock")}, {"param", Value("alpha")},
                      {"from", Value(int64_t{0})}, {"to", Value(int64_t{255})},
                      {"time", Value(int64_t{150})}};
  REQUIRE(renderer.Execute(tween, nullptr, &error));
  renderer.Update(0);
  REQUIRE(renderer.frame()[3] == 0u);
  renderer.Update(200);
  REQUIRE(renderer.frame()[3] == 255u);
}

TEST_CASE("Artemis saves persist tween endpoints and preserve live animations") {
  ArtemisStateSnapshot snapshot;
  snapshot.script_state = 1u;
  snapshot.script_frames.push_back({"system/first.iet", 1u});
  snapshot.local_variables.emplace_back();
  const auto add = [&](const std::string& command,
                       std::initializer_list<std::pair<const std::string, Value>> attributes) {
    RuntimeTag tag;
    tag.name = command;
    tag.attributes = attributes;
    snapshot.runtime_journal.push_back(tag);
  };
  add("lyc", {{"id", Value("intro.text")}, {"color", Value("ffffffff")},
              {"width", Value("2")}, {"height", Value("2")}});
  add("lytween", {{"id", Value("intro")}, {"param", Value("alpha")},
                  {"from", Value("255")}, {"to", Value("0")},
                  {"time", Value("500")}, {"delete", Value("1")}});
  add("lyc", {{"id", Value("scene")}, {"color", Value("ffffffff")},
              {"width", Value("2")}, {"height", Value("2")}});
  add("lytween", {{"id", Value("scene")}, {"param", Value("left")},
                  {"from", Value("0")}, {"to", Value("40")},
                  {"time", Value("500")}, {"handler", Value("finished")}});
  add("lytween", {{"id", Value("scene")}, {"param", Value("top")},
                  {"from", Value("10")}, {"to", Value("80")},
                  {"time", Value("500")}, {"yoyo", Value("1")}});
  for (const char* property : {"alpha", "rotate"}) {
    add("lytween", {{"id", Value("scene")}, {"param", Value(property)},
                    {"from", Value("0")}, {"to", Value("255")},
                    {"time", Value("500")}, {"yoyo", Value("-1")}});
  }
  std::string error;
  std::vector<uint8_t> encoded;
  REQUIRE(ArtemisStateCodec::Encode(snapshot, &encoded, &error));
  const auto u32 = [](const std::vector<uint8_t>& bytes, size_t offset) {
    return static_cast<uint32_t>(bytes[offset]) |
           static_cast<uint32_t>(bytes[offset + 1]) << 8 |
           static_cast<uint32_t>(bytes[offset + 2]) << 16 |
           static_cast<uint32_t>(bytes[offset + 3]) << 24;
  };
  std::vector<uint8_t> serializer(u32(encoded, 8));
  uLongf size = serializer.size();
  REQUIRE(uncompress(serializer.data(), &size, encoded.data() + 12,
                     encoded.size() - 12) == Z_OK);
  const int save_version = GENERATE(0, 3, 4);
  if (save_version == 3) {
    const std::string magic = "AETHSAVE";
    auto extension = std::search(serializer.begin(), serializer.end(),
                                  magic.begin(), magic.end());
    REQUIRE(extension != serializer.end());
    // The format is unchanged; only version 4 fixes deletion bookkeeping.
    *(extension + 8) = 3;
  } else if (save_version == 0) {
    const uint32_t end = u32(serializer, serializer.size() - 4);
    size_t root = end + 4;
    for (uint32_t scope = 1; scope < u32(serializer, end); ++scope) {
      root += 8 + static_cast<size_t>(u32(serializer, root + 4)) * 8;
    }
    for (uint32_t field = 0; field < u32(serializer, root + 4); ++field) {
      const size_t offset = root + 8 + static_cast<size_t>(field) * 8;
      if (u32(serializer, offset) == 0x48544541u) serializer[offset] = 0xef;
    }
  }
  encoded = {'B', 'O', 'W', 'S'};
  AppendLe32(&encoded, 1001u);
  encoded.insert(encoded.end(), serializer.begin(), serializer.end());
  ArtemisStateSnapshot decoded;
  REQUIRE(ArtemisStateCodec::Decode(encoded.data(), encoded.size(), &decoded, &error));
  size_t loops = 0;
  size_t intro_commands = 0;
  bool endpoint = false;
  for (const RuntimeTag& tag : decoded.runtime_journal) {
    const auto id = tag.attributes.find("id");
    if (id == tag.attributes.end()) continue;
    if (id->second.ToString().rfind("intro", 0) == 0) ++intro_commands;
    if (id->second.ToString() != "scene") continue;
    if (tag.name == "lytween") {
      ++loops;
      REQUIRE(tag.attributes.at("yoyo").ToNumber() == -1);
      REQUIRE(tag.attributes.find("handler") == tag.attributes.end());
    } else if (tag.name == "lyprop") {
      REQUIRE(tag.attributes.at("left").ToNumber() == 40);
      REQUIRE(tag.attributes.at("top").ToNumber() == 10);
      endpoint = true;
    }
  }
  REQUIRE(endpoint);
  REQUIRE(loops == 2);
  REQUIRE(intro_commands == (save_version == 3 ? 0 : 2));
}

TEST_CASE("Artemis completed delete tweens remove the saved layer subtree") {
  const bool finish_by_command = GENERATE(false, true);
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
      ("aether-artemis-delete-tween-" + std::to_string(unique))};
  WriteTextFile(game.path / "system.ini",
                "[WINDOWS]\nWIDTH=64\nHEIGHT=64\nBOOT=system/first.iet\n");
  WriteTextFile(game.path / "system/first.iet", "[stop]\n");
  ArtemisRuntime runtime;
  REQUIRE(runtime.Open(game.path));
  VariableStore variables;
  std::string error;
  RuntimeTag layer;
  layer.name = "lyc";
  layer.attributes = {{"id", Value("opening.text")},
                      {"color", Value("ffffffff")}, {"width", Value("2")},
                      {"height", Value("2")}};
  REQUIRE(runtime.Execute(layer, &variables, &error));
  RuntimeTag tween;
  tween.name = "lytween";
  tween.attributes = {{"id", Value("opening")}, {"param", Value("alpha")},
                      {"from", Value("255")}, {"to", Value("0")},
                      {"time", Value("10")}, {"delete", Value("1")}};
  REQUIRE(runtime.Execute(tween, &variables, &error));
  if (finish_by_command) {
    RuntimeTag finish;
    finish.name = "lytweendel";
    finish.attributes = {{"id", Value("opening")}};
    REQUIRE(runtime.Execute(finish, &variables, &error));
  } else {
    REQUIRE(runtime.Tick(0));
    REQUIRE(runtime.Tick(20));
  }
  const auto saved_layers = [&] {
    Value memory;
    REQUIRE(runtime.EngineOperation("saveToMemory", {}, &memory, &error));
    const std::string bytes = memory.ToString();
    ArtemisStateSnapshot decoded;
    REQUIRE(ArtemisStateCodec::Decode(bytes.data(), bytes.size(), &decoded, &error));
    return std::count_if(decoded.runtime_journal.begin(), decoded.runtime_journal.end(),
        [](const RuntimeTag& tag) {
          const auto id = tag.attributes.find("id");
          return id != tag.attributes.end() &&
                 id->second.ToString().rfind("opening", 0) == 0;
        });
  };
  REQUIRE(saved_layers() == 0);
  // Reusing the same ID after completion must survive the next tick/save.
  REQUIRE(runtime.Execute(layer, &variables, &error));
  REQUIRE(runtime.Tick(20));
  REQUIRE(saved_layers() == 1);
}

TEST_CASE("Artemis save compacts native layer state transitions") {
  ArtemisStateSnapshot snapshot;
  snapshot.script_state = 1u;
  snapshot.script_frames.push_back(
      ArtemisSavedScriptFrame{"system/first.iet", 1u});
  snapshot.local_variables.emplace_back();

  const auto layer_tag = [](const char* name, const char* id) {
    RuntimeTag tag;
    tag.name = name;
    tag.attributes["id"] = Value(id);
    return tag;
  };
  RuntimeTag create = layer_tag("lyc", "scene.hero");
  create.attributes["file"] = Value("fg/old");
  RuntimeTag replacement = layer_tag("lyc", "scene.hero");
  replacement.attributes["file"] = Value("fg/current");
  RuntimeTag first_property = layer_tag("lyprop", "scene.hero");
  first_property.attributes["left"] = Value(int64_t{12});
  RuntimeTag second_property = layer_tag("lyprop", "scene.hero");
  second_property.attributes["alpha"] = Value(int64_t{200});
  RuntimeTag old_event = layer_tag("lyevent", "scene.hero");
  old_event.attributes["type"] = Value("click");
  old_event.attributes["file"] = Value("system/old.iet");
  RuntimeTag current_event = layer_tag("lyevent", "scene.hero");
  current_event.attributes["type"] = Value("click");
  current_event.attributes["file"] = Value("system/current.iet");
  RuntimeTag temporary = layer_tag("lyc", "temporary");
  temporary.attributes["color"] = Value("ffffffff");
  RuntimeTag erase_temporary = layer_tag("lydel", "temporary");
  snapshot.runtime_journal = {
      create, replacement, first_property, second_property,
      old_event, current_event, temporary, erase_temporary};

  std::vector<uint8_t> encoded;
  std::string error;
  REQUIRE(ArtemisStateCodec::Encode(snapshot, &encoded, &error));
  ArtemisStateSnapshot decoded;
  REQUIRE(ArtemisStateCodec::Decode(encoded.data(), encoded.size(), &decoded,
                                    &error));

  const auto commands_for = [&](const char* name, const char* id) {
    std::vector<const RuntimeTag*> found;
    for (const RuntimeTag& tag : decoded.runtime_journal) {
      const auto saved_id = tag.attributes.find("id");
      if (tag.name == name && saved_id != tag.attributes.end() &&
          saved_id->second.ToString() == id) {
        found.push_back(&tag);
      }
    }
    return found;
  };
  const auto creates = commands_for("lyc", "scene.hero");
  REQUIRE(creates.size() == 1u);
  REQUIRE(creates[0]->attributes.at("file").ToString() == "fg/current");
  const auto properties = commands_for("lyprop", "scene.hero");
  REQUIRE(properties.size() == 1u);
  REQUIRE(properties[0]->attributes.at("left").ToNumber() == 12);
  REQUIRE(properties[0]->attributes.at("alpha").ToNumber() == 200);
  const auto events = commands_for("lyevent", "scene.hero");
  REQUIRE(events.size() == 1u);
  REQUIRE(events[0]->attributes.at("file").ToString() ==
          "system/current.iet");
  REQUIRE(commands_for("lyc", "temporary").empty());
  REQUIRE(commands_for("lydel", "temporary").empty());
}

TEST_CASE("Artemis native-only save graph restores message command streams") {
  ArtemisStateSnapshot snapshot;
  snapshot.script_state = 1u;
  snapshot.script_frames.push_back(
      ArtemisSavedScriptFrame{"system/parent.iet", 2u});
  snapshot.local_variables.emplace_back().emplace(
      "parent_local", Value("suspended"));
  snapshot.script_frames.push_back(
      ArtemisSavedScriptFrame{"system/first.iet", 4u});
  snapshot.local_variables.emplace_back().emplace(
      "current_local", Value("active"));
  RuntimeTag parent_pending;
  parent_pending.name = "trace";
  parent_pending.attributes["data"] = Value("parent");
  snapshot.command_queue.push_back(parent_pending);
  snapshot.command_queue_depths.push_back(1u);
  RuntimeTag current_pending;
  current_pending.name = "trace";
  current_pending.attributes["data"] = Value("current");
  snapshot.command_queue.push_back(current_pending);
  snapshot.command_queue_depths.push_back(2u);

  RuntimeTag select;
  select.name = "chgmsg";
  select.attributes["id"] = Value("message");
  select.attributes["stack"] = Value("0");
  snapshot.runtime_journal.push_back(select);
  RuntimeTag font;
  font.name = "font";
  font.attributes["size"] = Value("28");
  // Native schema-2 saves may keep numeric outline thickness at zero while
  // using style bit 0x4 to request the engine's one-pixel default outline.
  font.attributes["outline"] = Value(int64_t{0});
  font.attributes["outlinecolor"] = Value("0x00623733");
  font.attributes["style"] = Value("outline");
  snapshot.runtime_journal.push_back(font);
  RuntimeTag tween_init;
  tween_init.name = "scetween";
  tween_init.attributes["mode"] = Value("init");
  tween_init.attributes["type"] = Value("in");
  snapshot.runtime_journal.push_back(tween_init);
  RuntimeTag tween_add;
  tween_add.name = "scetween";
  tween_add.attributes["mode"] = Value("add");
  tween_add.attributes["type"] = Value("in");
  tween_add.attributes["param"] = Value("entirealpha");
  tween_add.attributes["diff"] = Value(int64_t{-255});
  tween_add.attributes["time"] = Value(int64_t{120});
  tween_add.attributes["delay"] = Value(int64_t{7});
  tween_add.attributes["randomdelay"] = Value(int64_t{1});
  tween_add.attributes["ease"] = Value("easeout_cubic");
  snapshot.runtime_journal.push_back(tween_add);
  RuntimeTag print;
  print.name = "print";
  print.attributes["data"] = Value("native text");
  snapshot.runtime_journal.push_back(print);
  RuntimeTag glyph;
  glyph.name = "glyph";
  glyph.attributes["homing"] = Value("1");
  glyph.attributes["layer"] = Value("98.wait");
  glyph.attributes["left"] = Value(int64_t{-12});
  glyph.attributes["top"] = Value(int64_t{34});
  glyph.attributes["rplayer"] = Value("98.page");
  glyph.attributes["rpleft"] = Value(int64_t{56});
  glyph.attributes["rptop"] = Value(int64_t{-78});
  snapshot.runtime_journal.push_back(glyph);
  RuntimeTag restore;
  restore.name = "/chgmsg";
  snapshot.runtime_journal.push_back(restore);
  RuntimeTag key_event;
  key_event.name = "setonpush";
  key_event.attributes["key"] = Value(int64_t{143});
  key_event.attributes["keyrepeat"] = Value(int64_t{1});
  key_event.attributes["file"] = Value("system/key.iet");
  snapshot.runtime_journal.push_back(key_event);
  RuntimeTag automode_event;
  automode_event.name = "setonautomodein";
  automode_event.attributes["file"] = Value("system/automode.iet");
  automode_event.attributes["__aether_source_file"] =
      Value("system/first.iet");
  snapshot.runtime_journal.push_back(automode_event);
  RuntimeTag default_window_event;
  default_window_event.name = "setonwindowbutton";
  default_window_event.attributes["file"] = Value("system/window.iet");
  snapshot.runtime_journal.push_back(default_window_event);
  RuntimeTag removed_event;
  removed_event.name = "setoncommandskipout";
  removed_event.attributes["file"] = Value("system/skip.iet");
  snapshot.runtime_journal.push_back(removed_event);
  removed_event.name = "deloncommandskipout";
  snapshot.runtime_journal.push_back(removed_event);
  RuntimeTag key_config;
  key_config.name = "keyconfig";
  key_config.attributes["role"] = Value("2");
  key_config.attributes["keys"] = Value("42,43");
  snapshot.runtime_journal.push_back(key_config);
  RuntimeTag backlog_layer;
  backlog_layer.name = "backloglayer";
  backlog_layer.attributes["id"] = Value("90.history");
  backlog_layer.attributes["bind"] = Value("1");
  backlog_layer.attributes["write"] = Value("0");
  snapshot.runtime_journal.push_back(backlog_layer);
  RuntimeTag native_runtime_state;
  native_runtime_state.name = "__aether_restore_runtime_state";
  native_runtime_state.attributes["rclick_active"] = Value(int64_t{1});
  native_runtime_state.attributes["rclick_depth"] = Value(int64_t{2});
  snapshot.runtime_journal.push_back(native_runtime_state);
  snapshot.native_backlog_present = true;
  auto& backlog_page = snapshot.native_backlog_pages.emplace_back();
  backlog_page.left = 12.5f;
  backlog_page.top = 24.25f;
  backlog_page.right = 612.5f;
  backlog_page.bottom = 144.25f;
  backlog_page.annotation = "chapter-4";
  backlog_page.font_properties.push_back(font);
  backlog_page.script_blocks.push_back(print);
  RuntimeTag backlog_tween = tween_add;
  backlog_tween.attributes["type"] = Value("backlog_down_in");
  backlog_tween.attributes["param"] = Value("top");
  backlog_tween.attributes["diff"] = Value(int64_t{36});
  snapshot.native_backlog_tweens[0].push_back(backlog_tween);

  std::vector<uint8_t> encoded;
  std::string error;
  REQUIRE(ArtemisStateCodec::Encode(snapshot, &encoded, &error));
  const auto little_u32 = [](const std::vector<uint8_t>& bytes,
                             size_t offset) {
    return static_cast<uint32_t>(bytes[offset]) |
           static_cast<uint32_t>(bytes[offset + 1u]) << 8u |
           static_cast<uint32_t>(bytes[offset + 2u]) << 16u |
           static_cast<uint32_t>(bytes[offset + 3u]) << 24u;
  };
  std::vector<uint8_t> serializer(little_u32(encoded, 8u));
  uLongf serializer_size = static_cast<uLongf>(serializer.size());
  REQUIRE(uncompress(serializer.data(), &serializer_size,
                     encoded.data() + 12u,
                     static_cast<uLong>(encoded.size() - 12u)) == Z_OK);
  REQUIRE(serializer_size == serializer.size());
  const uint32_t data_end =
      little_u32(serializer, serializer.size() - 4u);
  const uint32_t scope_count = little_u32(serializer, data_end);
  size_t root_directory = data_end + 4u;
  for (uint32_t scope = 1; scope < scope_count; ++scope) {
    root_directory +=
        8u + static_cast<size_t>(little_u32(serializer,
                                            root_directory + 4u)) *
                 8u;
  }
  REQUIRE(little_u32(serializer, root_directory) == 0u);
  REQUIRE(little_u32(serializer, root_directory + 8u) == 1u);
  bool has_native_font_properties = false;
  bool has_native_default_font = false;
  bool has_native_backlog = false;
  bool has_native_automode_event = false;
  bool has_native_default_window_event = false;
  bool has_empty_commandskip_event_slot = false;
  std::optional<size_t> extension_field_offset;
  bool has_native_backlog_layer = false;
  bool has_native_backlog_bind = false;
  bool has_native_backlog_write = false;
  bool has_native_glyphs = false;
  bool has_native_key_config = false;
  const uint32_t root_field_count =
      little_u32(serializer, root_directory + 4u);
  for (uint32_t field = 0; field < root_field_count; ++field) {
    if (little_u32(serializer,
                   root_directory + 8u + static_cast<size_t>(field) * 8u) ==
        25u) {
      has_native_font_properties = true;
    }
    const uint32_t native_field =
        little_u32(serializer,
                   root_directory + 8u + static_cast<size_t>(field) * 8u);
    if (native_field == 63u) {
      has_native_default_font = true;
    }
    if (native_field == 31u) {
      has_native_backlog = true;
    }
    if (native_field == 40u) has_native_automode_event = true;
    if (native_field == 77u) has_native_default_window_event = true;
    if (native_field == 43u) has_empty_commandskip_event_slot = true;
    if (native_field == 0x48544541u) {
      extension_field_offset =
          root_directory + 8u + static_cast<size_t>(field) * 8u;
    }
    if (native_field == 62u) has_native_backlog_layer = true;
    if (native_field == 52u) has_native_backlog_bind = true;
    if (native_field == 61u) has_native_backlog_write = true;
    if (native_field == 18u) has_native_glyphs = true;
    if (native_field == 65u) has_native_key_config = true;
  }
  REQUIRE(has_native_font_properties);
  REQUIRE(has_native_default_font);
  REQUIRE(has_native_backlog);
  REQUIRE(has_native_automode_event);
  REQUIRE(has_native_default_window_event);
  REQUIRE(has_native_backlog_layer);
  REQUIRE(has_native_backlog_bind);
  REQUIRE(has_native_backlog_write);
  REQUIRE(has_native_glyphs);
  REQUIRE(has_native_key_config);
  REQUIRE(has_empty_commandskip_event_slot);
  REQUIRE(extension_field_offset.has_value());
  serializer[*extension_field_offset] = 0xef;
  serializer[*extension_field_offset + 1u] = 0xbe;
  serializer[*extension_field_offset + 2u] = 0xad;
  serializer[*extension_field_offset + 3u] = 0xde;

  std::vector<uint8_t> native_only = {'B', 'O', 'W', 'S'};
  AppendLe32(&native_only, 1001u);
  native_only.insert(native_only.end(), serializer.begin(), serializer.end());
  ArtemisStateSnapshot decoded;
  REQUIRE(ArtemisStateCodec::Decode(native_only.data(), native_only.size(),
                                    &decoded, &error));
  REQUIRE(decoded.script_frames.size() == 2u);
  REQUIRE(decoded.script_frames[0].file == "system/parent.iet");
  REQUIRE(decoded.script_frames[0].node == 2u);
  REQUIRE(decoded.script_frames[1].file == "system/first.iet");
  REQUIRE(decoded.script_frames[1].node == 4u);
  REQUIRE(decoded.local_variables.size() == 2u);
  REQUIRE(decoded.local_variables[0].at("parent_local").ToString() ==
          "suspended");
  REQUIRE(decoded.local_variables[1].at("current_local").ToString() ==
          "active");
  REQUIRE(decoded.command_queue.size() == 2u);
  REQUIRE(decoded.command_queue[0].attributes.at("data").ToString() ==
          "parent");
  REQUIRE(decoded.command_queue[1].attributes.at("data").ToString() ==
          "current");
  REQUIRE(decoded.command_queue_depths ==
          std::vector<uint32_t>{1u, 2u});
  REQUIRE(decoded.runtime_journal.size() == 22u);
  REQUIRE(decoded.runtime_journal[0].name == "fontdefault");
  REQUIRE(decoded.runtime_journal[0].attributes.at("size").ToNumber() == 24);
  REQUIRE(decoded.runtime_journal[1].name == "setonautomodein");
  REQUIRE(decoded.runtime_journal[1]
              .attributes.at("__aether_source_file")
              .ToString() == "system/first.iet");
  REQUIRE(decoded.runtime_journal[2].name == "setonwindowbutton");
  REQUIRE(decoded.runtime_journal[3].name == "setonpush");
  REQUIRE(decoded.runtime_journal[3].attributes.at("key").ToNumber() == 143);
  REQUIRE(decoded.runtime_journal[3].attributes.at("keyrepeat").ToString() ==
          "1");
  REQUIRE(decoded.runtime_journal[4].name == "chgmsg");
  REQUIRE(decoded.runtime_journal[4].attributes.at("id").ToString() ==
          "message");
  REQUIRE(decoded.runtime_journal[5].name == "scetween");
  REQUIRE(decoded.runtime_journal[5].attributes.at("mode").ToString() ==
          "init");
  REQUIRE(decoded.runtime_journal[6].name == "scetween");
  REQUIRE(decoded.runtime_journal[6].attributes.at("param").ToString() ==
          "entirealpha");
  REQUIRE(decoded.runtime_journal[6].attributes.at("diff").ToNumber() ==
          Catch::Approx(-255));
  REQUIRE(decoded.runtime_journal[6].attributes.at("time").ToNumber() == 120);
  REQUIRE(decoded.runtime_journal[6].attributes.at("delay").ToNumber() == 7);
  REQUIRE(decoded.runtime_journal[6].attributes.at("randomdelay").ToNumber() ==
          1);
  REQUIRE(decoded.runtime_journal[6].attributes.at("ease").ToString() ==
          "easeout_cubic");
  REQUIRE(decoded.runtime_journal[7].name == "chgmsg");
  REQUIRE(decoded.runtime_journal[8].name == "font");
  REQUIRE(decoded.runtime_journal[8].attributes.at("size").ToNumber() == 24);
  REQUIRE(decoded.runtime_journal[8].attributes.at("stack").ToString() ==
          "0");
  REQUIRE(decoded.runtime_journal[8]
              .attributes.at("__aether_restore_font_state")
              .ToNumber() == 1);
  REQUIRE(decoded.runtime_journal[9].name == "font");
  REQUIRE(decoded.runtime_journal[9].attributes.at("size").ToString() ==
          "28");
  REQUIRE(decoded.runtime_journal[9].attributes.at("stack").ToString() ==
          "1");
  REQUIRE(decoded.runtime_journal[9]
              .attributes.at("__aether_restore_font_state")
              .ToNumber() == 1);
  REQUIRE(decoded.runtime_journal[9].attributes.at("align").ToString() ==
          "left");
  REQUIRE(decoded.runtime_journal[9].attributes.at("outline").ToNumber() ==
          0);
  REQUIRE(decoded.runtime_journal[9].attributes.at("style").ToString() ==
          "outline");
  REQUIRE(decoded.runtime_journal[9]
              .attributes.at("outlinecolor")
              .ToString() == "00623733");
  REQUIRE(decoded.runtime_journal[10].name == "chgmsg");
  REQUIRE(decoded.runtime_journal[11].name == "glyph");
  REQUIRE(decoded.runtime_journal[11].attributes.at("homing").ToNumber() ==
          1);
  REQUIRE(decoded.runtime_journal[11].attributes.at("layer").ToString() ==
          "98.wait");
  REQUIRE(decoded.runtime_journal[11].attributes.at("left").ToNumber() ==
          -12);
  REQUIRE(decoded.runtime_journal[11].attributes.at("top").ToNumber() == 34);
  REQUIRE(decoded.runtime_journal[11].attributes.at("rplayer").ToString() ==
          "98.page");
  REQUIRE(decoded.runtime_journal[11].attributes.at("rpleft").ToNumber() ==
          56);
  REQUIRE(decoded.runtime_journal[11].attributes.at("rptop").ToNumber() ==
          -78);
  REQUIRE(decoded.runtime_journal[12].name == "chgmsg");
  REQUIRE(decoded.runtime_journal[13].name == "font");
  REQUIRE(decoded.runtime_journal[13].attributes.at("size").ToString() ==
          "28");
  REQUIRE(decoded.runtime_journal[14].name == "scetween");
  REQUIRE(decoded.runtime_journal[15].name == "scetween");
  REQUIRE(decoded.runtime_journal[16].name == "print");
  REQUIRE(decoded.runtime_journal[16].attributes.at("data").ToString() ==
          "native text");
  REQUIRE(decoded.runtime_journal[17].name == "scein");
  REQUIRE(decoded.runtime_journal[17]
              .attributes.at("__aether_restore_finish")
              .ToNumber() == 1);
  REQUIRE(decoded.runtime_journal[18].name == "keyconfig");
  REQUIRE(decoded.runtime_journal[18].attributes.at("role").ToNumber() == 2);
  REQUIRE(decoded.runtime_journal[18].attributes.at("keys").ToString() ==
          "42,43");
  REQUIRE(decoded.runtime_journal[19].name == "backloglayer");
  REQUIRE(decoded.runtime_journal[19].attributes.at("id").ToString() ==
          "90.history");
  REQUIRE(decoded.runtime_journal[19].attributes.at("bind").ToNumber() == 1);
  REQUIRE(decoded.runtime_journal[19].attributes.at("write").ToNumber() == 0);
  REQUIRE(decoded.runtime_journal[20].name ==
          "__aether_restore_message_state");
  REQUIRE(decoded.runtime_journal[20].attributes.at("current").ToString() ==
          "message");
  REQUIRE(decoded.runtime_journal[21].name ==
          "__aether_restore_runtime_state");
  REQUIRE(decoded.runtime_journal[21]
              .attributes.at("rclick_active")
              .ToNumber() == 1);
  REQUIRE(decoded.runtime_journal[21]
              .attributes.at("rclick_depth")
              .ToNumber() == 2);
  REQUIRE(decoded.native_backlog_present);
  REQUIRE(decoded.native_backlog_pages.size() == 1u);
  REQUIRE(decoded.native_backlog_pages[0].left ==
          Catch::Approx(12.5f));
  REQUIRE(decoded.native_backlog_pages[0].top ==
          Catch::Approx(24.25f));
  REQUIRE(decoded.native_backlog_pages[0].right ==
          Catch::Approx(612.5f));
  REQUIRE(decoded.native_backlog_pages[0].bottom ==
          Catch::Approx(144.25f));
  REQUIRE(decoded.native_backlog_pages[0].annotation == "chapter-4");
  REQUIRE(decoded.native_backlog_pages[0].font_properties.size() == 1u);
  REQUIRE(decoded.native_backlog_pages[0]
              .font_properties[0]
              .attributes.at("size")
              .ToNumber() == 28);
  REQUIRE(decoded.native_backlog_pages[0].script_blocks.size() == 1u);
  REQUIRE(decoded.native_backlog_pages[0].script_blocks[0].name == "print");
  REQUIRE(decoded.native_backlog_tweens[0].size() == 1u);
  REQUIRE(decoded.native_backlog_tweens[0][0]
              .attributes.at("type")
              .ToString() == "backlog_down_in");
  REQUIRE(decoded.native_backlog_tweens[0][0]
              .attributes.at("param")
              .ToString() == "top");
  REQUIRE(decoded.native_backlog_tweens[0][0]
              .attributes.at("diff")
              .ToNumber() == 36);
}

TEST_CASE("Artemis reset implicitly persists globals and drops transient variables") {
  const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
  TemporaryGame game{std::filesystem::temp_directory_path() /
                     ("aether-artemis-reset-save-" + std::to_string(unique))};
  const auto writable = game.path / "writable";
  WriteTextFile(game.path / "system.ini", R"INI(
    [WINDOWS]
    BOOT=system/first.iet
    SAVEPATH=save
  )INI");
  WriteTextFile(game.path / "system/first.iet", R"IET(
    [if estimate="$g.reset_done == 0"]
      [var name="g.reset_done" data="1"]
      [var name="g.keep" data="42"]
      [var name="t.drop" data="7"]
      [var name="plain_drop" data="9"]
      [reset]
    [/if]
    [stop]
  )IET");

  {
    ArtemisRuntime runtime;
    runtime.SetWritablePath(writable);
    REQUIRE(runtime.Open(game.path));
    INFO(runtime.last_error());
    REQUIRE(runtime.script_state() == ScriptRunState::kStopped);
    REQUIRE(runtime.debug_variable("g.reset_done") == "1");
    REQUIRE(runtime.debug_variable("g.keep") == "42");
    REQUIRE(runtime.debug_variable("t.drop") == "0");
    REQUIRE(runtime.debug_variable("plain_drop") == "0");
    bool found_native_globals = false;
    bool found_native_system = false;
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(writable)) {
      if (!entry.is_regular_file()) continue;
      if (entry.path().filename() == "saveg.dat") {
        found_native_globals = true;
      } else if (entry.path().filename() == "system.dat") {
        found_native_system = true;
      }
    }
    REQUIRE(found_native_globals);
    REQUIRE(found_native_system);
  }

  ArtemisRuntime reopened;
  reopened.SetWritablePath(writable);
  REQUIRE(reopened.Open(game.path));
  INFO(reopened.last_error());
  REQUIRE(reopened.script_state() == ScriptRunState::kStopped);
  REQUIRE(reopened.debug_variable("g.reset_done") == "1");
  REQUIRE(reopened.debug_variable("g.keep") == "42");
  REQUIRE(reopened.debug_variable("t.drop") == "0");
  REQUIRE(reopened.debug_variable("plain_drop") == "0");
}



TEST_CASE("Artemis text outlines use native max-filter coverage") {
  using aetherinternal::artemis::runtime::text_raster::
      ComposeNativeOutlinedPixel;
  using aetherinternal::artemis::runtime::text_raster::
      GrowNativeOutlineCoverage;

  // A fractional diagonal pixel must extend continuously through every
  // neighbor in the native square outline, including the corners.
  const std::vector<uint8_t> glyph = {
      0,  0,   0,
      0,  96,  0,
      0,  0, 255,
  };
  const auto outline = GrowNativeOutlineCoverage(glyph, 3, 3, 1);
  REQUIRE(outline.width == 5u);
  REQUIRE(outline.height == 5u);
  REQUIRE(outline.At(0, 0) == 0u);
  REQUIRE(outline.At(1, 1) == 96u);
  REQUIRE(outline.At(2, 2) == 255u);
  REQUIRE(outline.At(4, 4) == 255u);
  REQUIRE(outline.At(0, 4) == 0u);

  const auto outer = ComposeNativeOutlinedPixel(
      0, 96, 0xffa22f23u, 0xffffffffu);
  REQUIRE(outer.color == 0xffffffffu);
  REQUIRE(outer.coverage == 96u);

  // Native Artemis places the outline under antialiased foreground pixels,
  // making their final alpha opaque instead of leaving dark pinholes.
  const auto inner = ComposeNativeOutlinedPixel(
      128, 255, 0xffa22f23u, 0xffffffffu);
  REQUIRE(inner.coverage == 255u);
  REQUIRE(inner.color == 0xffd09791u);
}
