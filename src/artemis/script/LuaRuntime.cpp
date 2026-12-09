#include "LuaRuntime.h"

#if defined(__ANDROID__)
#include <android/log.h>
#define AETHER_LUA_DIAG(message) \
  __android_log_print(ANDROID_LOG_INFO, "AetherArtemisDiag", "%s", message)
#else
#define AETHER_LUA_DIAG(message) ((void)0)
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include "pluto.h"
#include "zlib.h"
}

namespace aetherinternal::artemis::script {
namespace {

constexpr int kNoReference = LUA_NOREF;

constexpr const char* kEngineMethods[] = {
    "tag", "enqueueTag", "var", "debug", "file", "include",
    "isFileExists", "now", "random", "getFrameNumber", "isDecide",
    "isDown", "isDownEdge", "isPush", "isUpEdge", "getMousePoint",
    "getTouchCount", "getTouchPoint", "getScriptStack", "setScriptStack",
    "getScriptBlock", "getScriptSize", "getScriptStatus", "setScriptStatus",
    "getScriptWaitReason", "setTagFilter", "setEventFilter",
    "setEventHandler", "setLogFilter", "setMagicPath", "setHttpResponse",
    "bindSurface", "bindSurfaceAsync", "unbindSurface",
    "clearSurfaceLoadQueue", "isLoadingSurface", "saveToMemory",
    "loadFromMemory", "restoreFontCache", "loadPngComments",
    "setUseMultiTouch", "setUseTouchHold", "setFlickSensitivity",
    "setUseGlobalCapture", "callShellExecute", "writeClipboard",
    "createEmoteLayer", "getEmoteLayer", "createLive2dLayer",
    "getLive2dLayer", "enableLive2dLog", "getEmoteVersion",
    "dumpMemoryStatus", "callOeAPI", "initNis", "overrideKey",
    "debugSkip", "convertEncoding"};

constexpr const char* kEmotePlayerMetatable = "Artemis.IEmotePlayer";

constexpr const char* kEmotePlayerMethods[] = {
    "addRef", "release", "refCount", "clone", "assignState", "show",
    "hide", "isHidden", "setSmoothing", "getSmoothing",
    "setMeshDivisionRatio", "getMeshDivisionRatio", "setQueuing",
    "getQueuing", "setHairScale", "getHairScale", "setPartsScale",
    "getPartsScale", "setBustScale", "getBustScale", "setCoord",
    "getCoord", "setScale", "getScale", "setRot", "getRot", "setColor",
    "getColor", "setGrayscale", "getGrayscale", "setAsOriginalScale",
    "isAsOriginalScale", "getState", "countVariables",
    "getVariableLabelAt", "countVariableFrameAt",
    "getVariableFrameLabelAt", "getVariableFrameValueAt",
    "addUserDefinedVariable", "setVariable", "getVariable",
    "setVariableDiff", "getVariableDiff", "setOuterForce", "getOuterForce",
    "startWind", "stopWind", "countMainTimelines", "getMainTimelineLabelAt",
    "countDiffTimelines", "getDiffTimelineLabelAt", "countPlayingTimelines",
    "getPlayingTimelineLabelAt", "getPlayingTimelineFlagsAt",
    "isLoopTimeline", "getTimelineTotalFrameCount", "playTimeline",
    "isTimelinePlaying", "stopTimeline", "setTimelineBlendRatio",
    "getTimelineBlendRatio", "fadeInTimeline", "fadeOutTimeline",
    "isAnimating", "skip", "pass", "step", "progress", "isModified",
    "render", "setStereovisionEnabled", "getStereovisionEnabled",
    "setStereovisionVolume", "getStereovisionVolume",
    "setStereovisionParallaxRatio", "getStereovisionParallaxRatio",
    "setStereovisionRenderScreen", "getStereovisionRenderScreen",
    "isCharaProfileAvailable", "getCharaHeight", "countCharaProfiles",
    "getCharaProfileLabelAt", "getCharaProfile", "setOuterRot",
    "getOuterRot", "setModelMatrix", "createMotionManager", "setEyeBlink",
    "setLipSync", "setIdleMotion", "startMotionPriority", "stopAllMotions",
    "modelLoadParameters", "modelSaveParameters", "modelSetModelMatrix"};

int AbsoluteIndex(lua_State* state, int index) {
  if (index > 0 || index <= LUA_REGISTRYINDEX) return index;
  return lua_gettop(state) + index + 1;
}

std::string LuaString(lua_State* state, int index) {
  size_t size = 0;
  const char* value = lua_tolstring(state, index, &size);
  return value != nullptr ? std::string(value, size) : std::string();
}

std::string NormalizeMethod(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

// A number of shipped Artemis macro packs use lyc2 for solid-color layers.
// Those calls intentionally omit `file`, but older macro code still applies
// the language suffix with `param.file:gsub(...)`.  The native runtime treats
// a missing optional path as an empty string; keep the same contract before
// compiling Lua so the color-only layer can reach the renderer instead of
// aborting the scenario with "attempt to index field 'file'".
std::string NormalizeOptionalArtemisFile(std::string source) {
  constexpr std::string_view kField = "param.file";
  constexpr std::string_view kCall = "param.file:gsub";
  size_t search = 0;
  while ((search = source.find(kField, search)) != std::string::npos) {
    size_t equals = search + kField.size();
    while (equals < source.size() &&
           std::isspace(static_cast<unsigned char>(source[equals]))) {
      ++equals;
    }
    if (equals >= source.size() || source[equals] != '=') {
      search += kField.size();
      continue;
    }
    ++equals;
    while (equals < source.size() &&
           std::isspace(static_cast<unsigned char>(source[equals]))) {
      ++equals;
    }
    if (source.compare(equals, kCall.size(), kCall) != 0) {
      search = equals;
      continue;
    }
    source.replace(equals, kField.size(), "(param.file or \"\")");
    search = equals + std::strlen("(param.file or \"\")");
  }
  return source;
}

uint32_t ReadBigEndian32(const unsigned char* data) {
  return (static_cast<uint32_t>(data[0]) << 24u) |
         (static_cast<uint32_t>(data[1]) << 16u) |
         (static_cast<uint32_t>(data[2]) << 8u) |
         static_cast<uint32_t>(data[3]);
}

bool InflatePngText(const unsigned char* data, size_t size,
                    std::string* output) {
  if (data == nullptr || output == nullptr) return false;
  z_stream stream{};
  stream.next_in = const_cast<Bytef*>(data);
  stream.avail_in = static_cast<uInt>(
      std::min<size_t>(size, std::numeric_limits<uInt>::max()));
  if (inflateInit(&stream) != Z_OK) return false;
  std::array<unsigned char, 4096> buffer{};
  output->clear();
  int status = Z_OK;
  while (status == Z_OK) {
    stream.next_out = buffer.data();
    stream.avail_out = static_cast<uInt>(buffer.size());
    status = inflate(&stream, Z_NO_FLUSH);
    const size_t produced = buffer.size() - stream.avail_out;
    if (output->size() + produced > 32u * 1024u * 1024u) {
      inflateEnd(&stream);
      output->clear();
      return false;
    }
    output->append(reinterpret_cast<const char*>(buffer.data()), produced);
  }
  inflateEnd(&stream);
  return status == Z_STREAM_END;
}

bool ReadPngComments(
    const std::string& bytes,
    std::vector<std::pair<std::string, std::string>>* comments) {
  static constexpr unsigned char kSignature[] = {
      0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
  if (comments == nullptr || bytes.size() < sizeof(kSignature) ||
      std::memcmp(bytes.data(), kSignature, sizeof(kSignature)) != 0) {
    return false;
  }
  comments->clear();
  size_t cursor = sizeof(kSignature);
  while (cursor + 12u <= bytes.size()) {
    const auto* chunk = reinterpret_cast<const unsigned char*>(
        bytes.data() + cursor);
    const uint32_t length = ReadBigEndian32(chunk);
    if (length > bytes.size() - cursor - 12u) return false;
    const std::string type(bytes.data() + cursor + 4u, 4u);
    const unsigned char* data = chunk + 8u;
    const size_t data_size = length;
    const auto nul = [&](size_t begin) {
      size_t at = begin;
      while (at < data_size && data[at] != 0) ++at;
      return at;
    };
    if (type == "tEXt") {
      const size_t separator = nul(0);
      if (separator > 0 && separator < data_size) {
        comments->emplace_back(
            std::string(reinterpret_cast<const char*>(data), separator),
            std::string());
        comments->back().second.assign(
            reinterpret_cast<const char*>(data + separator + 1u),
            data_size - separator - 1u);
      }
    } else if (type == "zTXt") {
      const size_t separator = nul(0);
      if (separator > 0 && separator + 2u <= data_size &&
          data[separator + 1u] == 0) {
        std::string text;
        if (InflatePngText(data + separator + 2u,
                           data_size - separator - 2u, &text)) {
          comments->emplace_back(
              std::string(reinterpret_cast<const char*>(data), separator),
              std::move(text));
        }
      }
    } else if (type == "iTXt") {
      const size_t keyword_end = nul(0);
      if (keyword_end > 0 && keyword_end + 3u <= data_size) {
        const bool compressed = data[keyword_end + 1u] != 0;
        const unsigned char compression_method = data[keyword_end + 2u];
        const size_t language_end = nul(keyword_end + 3u);
        if (language_end < data_size) {
          const size_t translated_end = nul(language_end + 1u);
          if (translated_end < data_size) {
            const unsigned char* text_data = data + translated_end + 1u;
            const size_t text_size = data_size - translated_end - 1u;
            std::string text;
            const bool decoded =
                !compressed
                    ? (text.assign(reinterpret_cast<const char*>(text_data),
                                   text_size),
                       true)
                    : compression_method == 0 &&
                          InflatePngText(text_data, text_size, &text);
            if (decoded) {
              comments->emplace_back(
                  std::string(reinterpret_cast<const char*>(data),
                              keyword_end),
                  std::move(text));
            }
          }
        }
      }
    }
    cursor += 12u + length;
    if (type == "IEND") return true;
  }
  return false;
}

}  // namespace

uint64_t LuaHost::NowMilliseconds() const {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

uint64_t LuaHost::RandomValue() {
  static thread_local std::mt19937_64 random_engine(std::random_device{}());
  return random_engine();
}

bool LuaHost::QueryInput(const std::string& operation, int64_t key) const {
  (void)operation;
  (void)key;
  return false;
}

std::optional<uint64_t> LuaHost::CreateEmoteLayer(
    const EmoteLayerOptions& options, std::string* error) {
  (void)options;
  if (error != nullptr) *error = "Artemis E-mote is unavailable";
  return std::nullopt;
}

std::optional<uint64_t> LuaHost::GetEmoteLayer(
    const std::string& id, bool next, std::string* error) {
  (void)id;
  (void)next;
  if (error != nullptr) *error = "Artemis E-mote is unavailable";
  return std::nullopt;
}

std::optional<uint64_t> LuaHost::CloneEmotePlayer(
    uint64_t handle, std::string* error) {
  (void)handle;
  if (error != nullptr) *error = "Artemis E-mote is unavailable";
  return std::nullopt;
}

bool LuaHost::AssignEmoteState(uint64_t destination, uint64_t source,
                               std::string* error) {
  (void)destination;
  (void)source;
  if (error != nullptr) *error = "Artemis E-mote is unavailable";
  return false;
}

bool LuaHost::InvokeEmotePlayer(const std::string& method, uint64_t handle,
                                const std::vector<Value>& arguments,
                                std::vector<Value>* results,
                                std::string* error) {
  (void)method;
  (void)handle;
  (void)arguments;
  if (results != nullptr) results->clear();
  if (error != nullptr) *error = "Artemis E-mote is unavailable";
  return false;
}

bool LuaHost::EngineOperation(const std::string& operation,
                              const std::vector<Value>& arguments,
                              Value* result, std::string* error) {
  (void)arguments;
  if (result != nullptr) *result = Value();
  if (error != nullptr) *error = "unsupported Artemis engine operation: " + operation;
  return false;
}

LuaRuntime::LuaRuntime(LuaHost* host) : host_(host) {
  Reset();
  AETHER_LUA_DIAG("LuaRuntime initialized");
}

bool LuaRuntime::Reset() {
  const ArtemisNativeVariant variant = native_variant_;
  if (state_ != nullptr) lua_close(state_);
  state_ = luaL_newstate();
  tag_filter_reference_ = kNoReference;
  event_filter_reference_ = kNoReference;
  log_filter_reference_ = kNoReference;
  http_response_.clear();
  event_handlers_.clear();
  if (state_ == nullptr) return false;
  luaL_openlibs(state_);
  // All three native Artemis variants register the same Pluto 2.2 module
  // after constructing CLua. Its binary-safe graph serializer is used by
  // shipped system scripts for system/config/save tables.
  luaopen_pluto(state_);
  lua_pop(state_, 1);

  lua_newtable(state_);
  for (const char* method : kEngineMethods) {
    lua_pushlightuserdata(state_, this);
    lua_pushstring(state_, method);
    lua_pushcclosure(state_, &LuaRuntime::EngineMethod, 2);
    lua_setfield(state_, -2, method);
  }
  lua_setglobal(state_, "e");
  InstallEmotePlayerMetatable();
  ConfigureNativeVariant(variant);

  // Artemis scripts expect these containers to exist before first.iet installs
  // the actual filter functions.
  lua_newtable(state_);
  lua_setglobal(state_, "tagFilters");
  lua_newtable(state_);
  lua_setglobal(state_, "eventFilter");
  return true;
}

LuaRuntime::~LuaRuntime() {
  if (state_ != nullptr && log_filter_reference_ != kNoReference) {
    luaL_unref(state_, LUA_REGISTRYINDEX, log_filter_reference_);
  }
  if (state_ != nullptr) lua_close(state_);
}

void LuaRuntime::InstallEngineMethod(const char* method, bool enabled) {
  if (state_ == nullptr || method == nullptr) return;
  lua_getglobal(state_, "e");
  if (!lua_istable(state_, -1)) {
    lua_pop(state_, 1);
    return;
  }
  if (enabled) {
    lua_pushlightuserdata(state_, this);
    lua_pushstring(state_, method);
    lua_pushcclosure(state_, &LuaRuntime::EngineMethod, 2);
  } else {
    lua_pushnil(state_);
  }
  lua_setfield(state_, -2, method);
  lua_pop(state_, 1);
}

void LuaRuntime::ConfigureNativeVariant(ArtemisNativeVariant variant) {
  native_variant_ = variant;
  // These are the observable CLua binding deltas in the three ARM64
  // libraries. Keep the table shape variant-accurate because shipped scripts
  // use method presence as a runtime feature probe.
  static constexpr std::array<const char*, 5> kMainAndV2 = {
      "callOeAPI", "createEmoteLayer", "getEmoteLayer", "getEmoteVersion",
      "initNis"};
  static constexpr std::array<const char*, 5> kV2Only = {
      "getFrameNumber", "getScriptSize", "loadFromMemory", "saveToMemory",
      "setUseGlobalCapture"};
  for (const char* method : kMainAndV2) {
    InstallEngineMethod(method, variant != ArtemisNativeVariant::kCompatible);
  }
  for (const char* method : kV2Only) {
    InstallEngineMethod(method,
                        variant == ArtemisNativeVariant::kCompatibleV2);
  }
}

bool LuaRuntime::ProtectedCall(int argument_count, int result_count,
                               const std::string& source, LuaError* error) {
  if (error != nullptr) *error = {};
  if (lua_pcall(state_, argument_count, result_count, 0) == 0) return true;
  if (error != nullptr) {
    error->source = source;
    error->message = LuaString(state_, -1);
  }
  lua_pop(state_, 1);
  return false;
}

bool LuaRuntime::Execute(const std::string& source_name,
                         const std::string& source, LuaError* error) {
  if (error != nullptr) *error = {};
  if (state_ == nullptr) {
    if (error != nullptr) {
      error->source = source_name;
      error->message = "Lua 5.1 state could not be created";
    }
    return false;
  }
  const std::string normalized_source = NormalizeOptionalArtemisFile(source);
  if (luaL_loadbuffer(state_, normalized_source.data(), normalized_source.size(),
                      source_name.c_str()) != 0) {
    if (error != nullptr) {
      error->source = source_name;
      error->message = LuaString(state_, -1);
    }
    lua_pop(state_, 1);
    return false;
  }
  return ProtectedCall(0, 0, source_name, error);
}

bool LuaRuntime::PushGlobalFunction(const std::string& function_name) const {
  size_t begin = 0;
  size_t end = function_name.find('.');
  const std::string root = function_name.substr(0, end);
  if (root.empty()) return false;
  lua_getglobal(state_, root.c_str());
  while (end != std::string::npos) {
    if (!lua_istable(state_, -1)) {
      lua_pop(state_, 1);
      return false;
    }
    begin = end + 1u;
    end = function_name.find('.', begin);
    const std::string field = function_name.substr(begin, end - begin);
    if (field.empty()) {
      lua_pop(state_, 1);
      return false;
    }
    lua_getfield(state_, -1, field.c_str());
    lua_remove(state_, -2);
  }
  if (lua_isfunction(state_, -1)) return true;
  lua_pop(state_, 1);
  return false;
}

bool LuaRuntime::HasFunction(const std::string& function_name) const {
  if (state_ == nullptr || !PushGlobalFunction(function_name)) return false;
  lua_pop(state_, 1);
  return true;
}

Value LuaRuntime::DebugGlobal(const std::string& path) const {
  if (state_ == nullptr || path.empty()) return {};
  size_t begin = 0;
  size_t end = path.find('.');
  const std::string root = path.substr(0, end);
  if (root.empty()) return {};
  lua_getglobal(state_, root.c_str());
  while (end != std::string::npos) {
    if (!lua_istable(state_, -1)) {
      lua_pop(state_, 1);
      return {};
    }
    begin = end + 1u;
    end = path.find('.', begin);
    const std::string field = path.substr(begin, end - begin);
    if (field.empty()) {
      lua_pop(state_, 1);
      return {};
    }
    lua_getfield(state_, -1, field.c_str());
    lua_remove(state_, -2);
  }
  const Value result = ReadValue(-1);
  lua_pop(state_, 1);
  return result;
}

void LuaRuntime::PushEngineObject() const { lua_getglobal(state_, "e"); }

void LuaRuntime::InstallEmotePlayerMetatable() {
  if (state_ == nullptr) return;
  luaL_newmetatable(state_, kEmotePlayerMetatable);
  lua_pushlightuserdata(state_, this);
  lua_pushcclosure(state_, &LuaRuntime::EmotePlayerToString, 1);
  lua_setfield(state_, -2, "__tostring");
  lua_newtable(state_);
  for (const char* method : kEmotePlayerMethods) {
    lua_pushlightuserdata(state_, this);
    lua_pushstring(state_, method);
    lua_pushcclosure(state_, &LuaRuntime::EmotePlayerMethod, 2);
    lua_setfield(state_, -2, method);
  }
  lua_setfield(state_, -2, "__index");
  lua_pop(state_, 1);
}

void LuaRuntime::PushEmotePlayer(uint64_t handle) {
  auto* userdata = static_cast<EmoteUserdata*>(
      lua_newuserdata(state_, sizeof(EmoteUserdata)));
  userdata->runtime = this;
  userdata->handle = handle;
  luaL_getmetatable(state_, kEmotePlayerMetatable);
  lua_setmetatable(state_, -2);
}

LuaRuntime::EmoteUserdata* LuaRuntime::CheckEmotePlayer(
    int stack_index) const {
  auto* userdata = static_cast<EmoteUserdata*>(
      luaL_checkudata(state_, stack_index, kEmotePlayerMetatable));
  if (userdata == nullptr || userdata->runtime != this ||
      userdata->handle == 0) {
    luaL_error(state_, "invalid Artemis IEmotePlayer");
    return nullptr;
  }
  return userdata;
}

void LuaRuntime::PushValue(const Value& value) const {
  if (value.is_null()) lua_pushnil(state_);
  else if (value.is_bool()) lua_pushboolean(state_, value.ToBoolean());
  else if (value.is_number()) lua_pushnumber(state_, value.ToNumber());
  else {
    const std::string string = value.ToString();
    lua_pushlstring(state_, string.data(), string.size());
  }
}

void LuaRuntime::PushParameters(
    const std::unordered_map<std::string, Value>& parameters) const {
  lua_createtable(state_, 0, static_cast<int>(parameters.size()));
  for (const auto& parameter : parameters) {
    PushValue(parameter.second);
    lua_setfield(state_, -2, parameter.first.c_str());
  }
}

void LuaRuntime::PushTagParameters(const RuntimeTag& tag) const {
  // Native CLua::FilterTag passes only CScriptBlock::parameter to the filter.
  // Positional IET arguments are map entries named "0", "1", ...; Lua array
  // slot 1 remains free for a filter to install the command before e:tag.
  lua_createtable(state_, 0,
                  static_cast<int>(tag.attributes.size() +
                                   tag.positional.size()));
  for (size_t index = 0; index < tag.positional.size(); ++index) {
    PushValue(tag.positional[index]);
    const std::string key = std::to_string(index);
    lua_setfield(state_, -2, key.c_str());
  }
  for (const auto& attribute : tag.attributes) {
    PushValue(attribute.second);
    lua_setfield(state_, -2, attribute.first.c_str());
  }
}

Value LuaRuntime::ReadValue(int stack_index) const {
  switch (lua_type(state_, stack_index)) {
    case LUA_TNIL: return Value();
    case LUA_TBOOLEAN: return Value(lua_toboolean(state_, stack_index) != 0);
    case LUA_TNUMBER: return Value(lua_tonumber(state_, stack_index));
    case LUA_TSTRING: return Value(LuaString(state_, stack_index));
    default: return Value(LuaString(state_, stack_index));
  }
}

std::string LuaRuntime::StringArgument(int stack_index) const {
  return LuaString(state_, stack_index);
}

RuntimeTag LuaRuntime::ReadTag(int stack_index, std::string* error) const {
  RuntimeTag tag;
  const int table = AbsoluteIndex(state_, stack_index);
  if (!lua_istable(state_, table)) {
    if (error != nullptr) *error = "e:tag expects a parameter table";
    return tag;
  }
  lua_rawgeti(state_, table, 1);
  tag.name = LuaString(state_, -1);
  lua_pop(state_, 1);

  const size_t length = lua_objlen(state_, table);
  for (size_t index = 2; index <= length; ++index) {
    lua_rawgeti(state_, table, static_cast<int>(index));
    tag.positional.push_back(ReadValue(-1));
    lua_pop(state_, 1);
  }
  lua_pushnil(state_);
  while (lua_next(state_, table) != 0) {
    if (lua_type(state_, -2) == LUA_TSTRING) {
      // Artemis' Lua tag bridge treats boolean false like an omitted optional
      // parameter. Commercial templates rely on Lua's `and` expression
      // returning false here; for example their ordinary image path emits
      // alpha=(p.style == "screen" and ...), which must not become alpha=0.
      if (lua_type(state_, -1) != LUA_TBOOLEAN ||
          lua_toboolean(state_, -1) != 0) {
        tag.attributes[LuaString(state_, -2)] = ReadValue(-1);
      }
    }
    lua_pop(state_, 1);
  }
  if (tag.name.empty() && error != nullptr) {
    *error = "e:tag parameter table has no command at index 1";
  }
  return tag;
}

ScriptFrameInfo LuaRuntime::ReadFrame(int stack_index) const {
  ScriptFrameInfo frame;
  const int table = AbsoluteIndex(state_, stack_index);
  if (!lua_istable(state_, table)) return frame;
  lua_pushnil(state_);
  while (lua_next(state_, table) != 0) {
    if (lua_type(state_, -2) == LUA_TSTRING) {
      frame.fields[LuaString(state_, -2)] = ReadValue(-1);
    }
    lua_pop(state_, 1);
  }
  return frame;
}

void LuaRuntime::PushFrame(const ScriptFrameInfo& frame) const {
  lua_createtable(state_, 0, static_cast<int>(frame.fields.size() + 1u));
  for (const auto& field : frame.fields) {
    PushValue(field.second);
    lua_setfield(state_, -2, field.first.c_str());
  }
  lua_createtable(state_, static_cast<int>(frame.reserved_commands.size()), 0);
  for (size_t index = 0; index < frame.reserved_commands.size(); ++index) {
    PushTagTable(frame.reserved_commands[index]);
    const int lua_index = static_cast<int>(
        frame.reserved_commands_zero_based ? index : index + 1u);
    lua_rawseti(state_, -2, lua_index);
  }
  lua_setfield(state_, -2, "reservedCommands");
}

void LuaRuntime::PushTagTable(const RuntimeTag& tag) const {
  lua_createtable(state_, 0, 3);
  lua_pushlstring(state_, tag.name.data(), tag.name.size());
  lua_setfield(state_, -2, "command");
  lua_pushinteger(state_, static_cast<lua_Integer>(tag.line));
  lua_setfield(state_, -2, "line");
  PushTagParameters(tag);
  lua_setfield(state_, -2, "parameter");
}

bool LuaRuntime::Call(const std::string& function_name,
                      const std::unordered_map<std::string, Value>& parameters,
                      Value* result, LuaError* error) {
  if (error != nullptr) *error = {};
  if (state_ == nullptr || !PushGlobalFunction(function_name)) {
    if (error != nullptr) {
      error->source = function_name;
      error->message = "Lua function was not found: " + function_name;
    }
    return false;
  }
  PushEngineObject();
  PushParameters(parameters);
  if (!ProtectedCall(2, 1, function_name, error)) return false;
  if (result != nullptr) *result = ReadValue(-1);
  lua_pop(state_, 1);
  return true;
}

LuaRuntime* LuaRuntime::FromUpvalue(lua_State* state) {
  return static_cast<LuaRuntime*>(lua_touserdata(state, lua_upvalueindex(1)));
}

int LuaRuntime::EngineMethod(lua_State* state) {
  LuaRuntime* runtime = FromUpvalue(state);
  if (runtime == nullptr) return luaL_error(state, "Artemis Lua host is unavailable");
  const std::string method = LuaString(state, lua_upvalueindex(2));
  return runtime->DoEngineMethod(method);
}

int LuaRuntime::EmotePlayerMethod(lua_State* state) {
  LuaRuntime* runtime = FromUpvalue(state);
  if (runtime == nullptr) {
    return luaL_error(state, "Artemis Lua host is unavailable");
  }
  const std::string method = LuaString(state, lua_upvalueindex(2));
  return runtime->DoEmotePlayerMethod(method);
}

int LuaRuntime::EmotePlayerToString(lua_State* state) {
  LuaRuntime* runtime = FromUpvalue(state);
  if (runtime == nullptr) {
    lua_pushliteral(state, "IEmotePlayer");
    return 1;
  }
  const EmoteUserdata* userdata = runtime->CheckEmotePlayer(1);
  const std::string text =
      "IEmotePlayer(" + std::to_string(userdata->handle) + ")";
  lua_pushlstring(state, text.data(), text.size());
  return 1;
}

int LuaRuntime::DoEmotePlayerMethod(const std::string& method) {
  if (host_ == nullptr) {
    return luaL_error(state_, "Artemis host is unavailable");
  }
  EmoteUserdata* self = CheckEmotePlayer(1);
  if (self == nullptr) return 0;
  const std::string normalized = NormalizeMethod(method);
  std::string error;
  if (normalized == "clone") {
    const auto clone = host_->CloneEmotePlayer(self->handle, &error);
    if (!clone.has_value()) {
      if (!error.empty()) host_->DebugLog(1, error);
      lua_pushnil(state_);
    } else {
      PushEmotePlayer(*clone);
    }
    return 1;
  }
  if (normalized == "assignstate") {
    EmoteUserdata* source = CheckEmotePlayer(2);
    if (source != nullptr &&
        !host_->AssignEmoteState(self->handle, source->handle, &error) &&
        !error.empty()) {
      host_->DebugLog(1, error);
    }
    return 0;
  }

  std::vector<Value> arguments;
  const int count = lua_gettop(state_);
  arguments.reserve(count > 1 ? static_cast<size_t>(count - 1) : 0);
  const auto append_named_field = [&](int table, const char* field) {
    lua_getfield(state_, table, field);
    arguments.push_back(ReadValue(-1));
    lua_pop(state_, 1);
  };
  for (int index = 2; index <= count; ++index) {
    // Artemis' Live2D proxy receives option tables for these two methods.
    // Keep the scalar host boundary while preserving the field order expected
    // by the native CLive2dModel implementation.
    if (lua_istable(state_, index) &&
        (normalized == "setmodelmatrix" ||
         normalized == "modelsetmodelmatrix")) {
      const int table = AbsoluteIndex(state_, index);
      append_named_field(table, "x");
      append_named_field(table, "y");
      append_named_field(table, "scale");
      continue;
    }
    if (lua_istable(state_, index) && normalized == "startmotionpriority") {
      const int table = AbsoluteIndex(state_, index);
      append_named_field(table, "type");
      append_named_field(table, "name");
      append_named_field(table, "priority");
      append_named_field(table, "loop");
      append_named_field(table, "eyeblink");
      append_named_field(table, "skip");
      append_named_field(table, "manager");
      continue;
    }
    arguments.push_back(ReadValue(index));
  }
  std::vector<Value> results;
  if (!host_->InvokeEmotePlayer(method, self->handle, arguments, &results,
                                &error)) {
    if (!error.empty()) host_->DebugLog(1, error);
    return 0;
  }
  for (const Value& result : results) PushValue(result);
  return static_cast<int>(results.size());
}

int LuaRuntime::SetRegistryValue(int* reference, bool allow_function) {
  if (!lua_istable(state_, 2) && !(allow_function && lua_isfunction(state_, 2))) {
    return luaL_error(state_, allow_function
                                  ? "expected a Lua table or function"
                                  : "expected a Lua table");
  }
  if (*reference != kNoReference) luaL_unref(state_, LUA_REGISTRYINDEX, *reference);
  lua_pushvalue(state_, 2);
  *reference = luaL_ref(state_, LUA_REGISTRYINDEX);
  return 0;
}

int LuaRuntime::DoEngineMethod(const std::string& method) {
  if (host_ == nullptr) return luaL_error(state_, "Artemis host is unavailable");
  const std::string normalized = NormalizeMethod(method);
  if (normalized == "var") {
    // Artemis exposes all engine variables to Lua as strings, including
    // numeric values and the missing-variable sentinel "0".
    const std::string value = host_->GetVariable(StringArgument(2)).ToString();
    lua_pushlstring(state_, value.data(), value.size());
    return 1;
  }
  if (normalized == "tag" || normalized == "enqueuetag") {
    std::string error;
    RuntimeTag tag = ReadTag(2, &error);
    if (!error.empty()) return luaL_error(state_, "%s", error.c_str());
    if (!host_->DispatchTag(tag, normalized == "enqueuetag", &error)) {
      return luaL_error(state_, "%s", error.c_str());
    }
    return 0;
  }
  if (normalized == "debug") {
    int level = 1;
    std::string message;
    if (lua_istable(state_, 2)) {
      lua_getfield(state_, 2, "level");
      if (lua_isnumber(state_, -1)) level = static_cast<int>(lua_tointeger(state_, -1));
      lua_pop(state_, 1);
      lua_getfield(state_, 2, "data");
      message = LuaString(state_, -1);
      lua_pop(state_, 1);
    } else {
      message = StringArgument(2);
    }
    host_->DebugLog(level, message);
    return 0;
  }
  if (normalized == "file") {
    std::string contents;
    if (!host_->ReadFile(StringArgument(2), &contents)) {
      lua_pushnil(state_);
    } else {
      lua_pushlstring(state_, contents.data(), contents.size());
    }
    return 1;
  }
  if (normalized == "include") {
    const std::string path = StringArgument(2);
    std::string contents;
    // All three native CLua::Include implementations treat an unavailable
    // include as optional: after the loose-file and pack-file probes fail,
    // they log the operation name and return normally to the caller.
    if (!host_->ReadFile(path, &contents)) {
      host_->DebugLog(1, "include");
      return 0;
    }
    LuaError error;
    // A load/execute error is likewise reported through the Artemis log
    // channel instead of becoming a Lua error in the including script.
    if (!Execute(path, contents, &error)) {
      host_->DebugLog(1, error.message.empty() ? "include" : error.message);
    }
    return 0;
  }
  if (normalized == "isfileexists") {
    lua_pushboolean(state_, host_->FileExists(StringArgument(2)));
    return 1;
  }
  if (normalized == "setmagicpath") {
    if (!lua_istable(state_, 2)) {
      host_->DebugLog(1, "setMagicPath parameter is not a table");
      return 0;
    }
    lua_rawgeti(state_, 2, 1);
    const bool alias_is_string = lua_type(state_, -1) == LUA_TSTRING;
    const std::string alias = alias_is_string ? LuaString(state_, -1) : std::string();
    lua_pop(state_, 1);
    lua_rawgeti(state_, 2, 2);
    const bool path_is_string = lua_type(state_, -1) == LUA_TSTRING;
    const std::string path = path_is_string ? LuaString(state_, -1) : std::string();
    lua_pop(state_, 1);
    // CLua::SetMagicPath accepts only string values at numeric indices 1 and
    // 2. Invalid/missing entries stay empty and are passed to the native map.
    host_->SetMagicPath(alias, path);
    return 0;
  }
  if (normalized == "createemotelayer" || normalized == "createlive2dlayer") {
    if (!lua_istable(state_, 2)) {
      host_->DebugLog(1, normalized == "createlive2dlayer"
                              ? "createLive2dLayer"
                              : "createEmoteLayer");
      lua_pushnil(state_);
      return 1;
    }
    EmoteLayerOptions options;
    options.live2d = normalized == "createlive2dlayer";
    const int table = AbsoluteIndex(state_, 2);
    lua_pushnil(state_);
    while (lua_next(state_, table) != 0) {
      if (lua_type(state_, -2) == LUA_TSTRING) {
        const std::string field = LuaString(state_, -2);
        if (field == "id" && lua_type(state_, -1) == LUA_TSTRING) {
          options.id = LuaString(state_, -1);
        } else if (field == "file" && lua_type(state_, -1) == LUA_TSTRING) {
          options.live2d_file = LuaString(state_, -1);
        } else if (field == "texturesuffix" &&
                   lua_type(state_, -1) == LUA_TSTRING) {
          options.live2d_texture_suffix = LuaString(state_, -1);
        } else if (field == "width" &&
                   lua_type(state_, -1) == LUA_TNUMBER) {
          const lua_Number value = lua_tonumber(state_, -1);
          if (value >= 0 &&
              value <= static_cast<lua_Number>(
                           std::numeric_limits<uint32_t>::max())) {
            options.width = static_cast<uint32_t>(value);
          }
        } else if (field == "height" &&
                   lua_type(state_, -1) == LUA_TNUMBER) {
          const lua_Number value = lua_tonumber(state_, -1);
          if (value >= 0 &&
              value <= static_cast<lua_Number>(
                           std::numeric_limits<uint32_t>::max())) {
            options.height = static_cast<uint32_t>(value);
          }
        } else if (field == "progress" &&
                   lua_type(state_, -1) == LUA_TBOOLEAN) {
          options.automatic_progress = lua_toboolean(state_, -1) != 0;
        } else if (field == "files" && lua_istable(state_, -1)) {
          const int files = AbsoluteIndex(state_, -1);
          lua_pushnil(state_);
          while (lua_next(state_, files) != 0) {
            if (lua_type(state_, -1) == LUA_TSTRING) {
              options.files.push_back(LuaString(state_, -1));
            }
            lua_pop(state_, 1);
          }
        }
      }
      lua_pop(state_, 1);
    }
    std::string emote_error;
    const auto handle = host_->CreateEmoteLayer(options, &emote_error);
    if (!handle.has_value()) {
      host_->DebugLog(1, emote_error.empty()
                              ? (options.live2d ? "createLive2dLayer"
                                                : "createEmoteLayer")
                              : emote_error);
      lua_pushnil(state_);
    } else {
      PushEmotePlayer(*handle);
    }
    return 1;
  }
  if (normalized == "getemotelayer" || normalized == "getlive2dlayer") {
    if (!lua_istable(state_, 2)) {
      host_->DebugLog(1, normalized == "getlive2dlayer" ? "getLive2dLayer"
                                                         : "getEmoteLayer");
      lua_pushnil(state_);
      return 1;
    }
    std::string id;
    bool next = false;
    const int table = AbsoluteIndex(state_, 2);
    lua_pushnil(state_);
    while (lua_next(state_, table) != 0) {
      if (lua_type(state_, -2) == LUA_TSTRING) {
        const std::string field = LuaString(state_, -2);
        if (field == "id" && lua_type(state_, -1) == LUA_TSTRING) {
          id = LuaString(state_, -1);
        } else if (field == "next" &&
                   lua_type(state_, -1) == LUA_TBOOLEAN) {
          next = lua_toboolean(state_, -1) != 0;
        }
      }
      lua_pop(state_, 1);
    }
    std::string emote_error;
    const auto handle = host_->GetEmoteLayer(id, next, &emote_error);
    if (!handle.has_value()) {
      host_->DebugLog(1, emote_error.empty()
                              ? (normalized == "getlive2dlayer"
                                     ? "getLive2dLayer"
                                     : "getEmoteLayer")
                              : emote_error);
      lua_pushnil(state_);
    } else {
      PushEmotePlayer(*handle);
    }
    return 1;
  }
  if (normalized == "getemoteversion") {
    const std::string version = host_->GetEmoteVersion();
    if (version.empty()) {
      lua_pushnil(state_);
    } else {
      lua_pushlstring(state_, version.data(), version.size());
    }
    return 1;
  }
  if (normalized == "enablelive2dlog") {
    // The native helper only toggles a process-wide diagnostic sink. Cubism
    // logging is already routed through spdlog in the private renderer, so
    // keep the call ABI-compatible without enabling unbounded per-frame logs.
    return 0;
  }
  if (normalized == "now") {
    lua_pushnumber(
        state_,
        static_cast<lua_Number>(host_->RealtimeMilliseconds() & 0x7fffffffu));
    return 1;
  }
  if (normalized == "random") {
    lua_pushnumber(state_, static_cast<lua_Number>(host_->RandomValue()));
    return 1;
  }
  if (normalized == "getframenumber") {
    lua_pushnumber(state_, static_cast<lua_Number>(host_->FrameNumber()));
    return 1;
  }
  if (normalized == "isdecide" || normalized == "isdown" ||
      normalized == "isdownedge" || normalized == "ispush" ||
      normalized == "isupedge") {
    // All five native input queries use luabind's numeric object_cast. A
    // value of another Lua type is logged and produces nil rather than being
    // coerced to key zero.
    if (lua_type(state_, 2) != LUA_TNUMBER) {
      host_->DebugLog(1, method);
      lua_pushnil(state_);
      return 1;
    }
    const int64_t key = lua_tointeger(state_, 2);
    lua_pushboolean(state_, host_->QueryInput(method, key));
    return 1;
  }
  if (normalized == "overridekey") {
    // CLua::OverrideKey in all three native libraries accepts only a table,
    // recognizes numeric `key` and `status` fields, and silently ignores all
    // other entries.  A missing key means all 320 logical inputs; a missing
    // status clears the override.
    if (!lua_istable(state_, 2)) {
      host_->DebugLog(1, "overrideKey");
      return 0;
    }
    std::optional<int64_t> key;
    std::optional<int64_t> status;
    lua_pushnil(state_);
    while (lua_next(state_, 2) != 0) {
      if (lua_type(state_, -2) == LUA_TSTRING &&
          lua_type(state_, -1) == LUA_TNUMBER) {
        const std::string field = LuaString(state_, -2);
        if (field == "key") key = lua_tointeger(state_, -1);
        else if (field == "status") status = lua_tointeger(state_, -1);
      }
      lua_pop(state_, 1);
    }
    if (!host_->OverrideKey(key, status)) host_->DebugLog(1, "overrideKey");
    return 0;
  }
  if (normalized == "bindsurface" || normalized == "bindsurfaceasync" ||
      normalized == "unbindsurface") {
    // The three CLua bindings require an actual Lua string. Numbers are not
    // coerced, even though Lua's generic string conversion could represent
    // them.
    if (lua_type(state_, 2) != LUA_TSTRING) {
      host_->DebugLog(1, method);
      return 0;
    }
  }
  if (normalized == "calloeapi") {
    // The Android main/v2 SOs expose this Switch-only compatibility stub.
    // A valid table is still reported at level 2; malformed input is level 1.
    host_->DebugLog(lua_istable(state_, 2) ? 2 : 1,
                    lua_istable(state_, 2)
                        ? "callOeAPI is supported only on Switch"
                        : "callOeAPI");
    return 0;
  }
  if (normalized == "initnis") {
    // Likewise, these builds cannot initialize Windows NVIDIA Image Scaling.
    // CLua returns a nil luabind object after logging either branch.
    host_->DebugLog(lua_type(state_, 2) == LUA_TNUMBER ? 2 : 1,
                    lua_type(state_, 2) == LUA_TNUMBER
                        ? "initNis is supported only on Windows"
                        : "initNis");
    lua_pushnil(state_);
    return 1;
  }
  if (normalized == "convertencoding") {
    // All three variants accept only string-valued `from`, `to`, and
    // `source` members.  Unknown fields and members of other Lua types are
    // ignored; an invalid destination produces nil and a level-1 log.
    if (!lua_istable(state_, 2)) {
      host_->DebugLog(1, "convertEncoding");
      lua_pushnil(state_);
      return 1;
    }
    Value from;
    Value to;
    Value source;
    lua_pushnil(state_);
    while (lua_next(state_, 2) != 0) {
      if (lua_type(state_, -2) == LUA_TSTRING &&
          lua_type(state_, -1) == LUA_TSTRING) {
        const std::string field = LuaString(state_, -2);
        if (field == "from") from = Value(LuaString(state_, -1));
        else if (field == "to") to = Value(LuaString(state_, -1));
        else if (field == "source") source = Value(LuaString(state_, -1));
      }
      lua_pop(state_, 1);
    }
    Value converted;
    std::string conversion_error;
    if (!host_->EngineOperation(method, {from, to, source}, &converted,
                                &conversion_error)) {
      host_->DebugLog(1, "convertEncoding");
      lua_pushnil(state_);
    } else {
      PushValue(converted);
    }
    return 1;
  }
  if (normalized == "getmousepoint") {
    const PointerPoint point = host_->MousePoint();
    lua_createtable(state_, 0, 2);
    lua_pushnumber(state_, point.x); lua_setfield(state_, -2, "x");
    lua_pushnumber(state_, point.y); lua_setfield(state_, -2, "y");
    return 1;
  }
  if (normalized == "gettouchcount") {
    lua_pushinteger(state_, static_cast<lua_Integer>(host_->TouchPoints().size()));
    return 1;
  }
  if (normalized == "gettouchpoint") {
    const auto points = host_->TouchPoints();
    lua_createtable(state_, 0, static_cast<int>(points.size()));
    for (const PointerPoint& point : points) {
      lua_createtable(state_, 0, 2);
      lua_pushinteger(
          state_,
          static_cast<lua_Integer>(std::floor(point.x + 0.5)));
      lua_setfield(state_, -2, "x");
      lua_pushinteger(
          state_,
          static_cast<lua_Integer>(std::floor(point.y + 0.5)));
      lua_setfield(state_, -2, "y");
      lua_rawseti(state_, -2, static_cast<int>(point.id));
    }
    return 1;
  }
  if (normalized == "getscriptstatus") {
    lua_pushinteger(state_, host_->ScriptStatus());
    return 1;
  }
  if (normalized == "setscriptstatus") {
    if (lua_type(state_, 2) != LUA_TNUMBER) {
      host_->DebugLog(1, "setScriptStatus");
      return 0;
    }
    host_->SetScriptStatus(static_cast<int>(lua_tointeger(state_, 2)));
    return 0;
  }
  if (normalized == "getscriptwaitreason") {
    PushParameters(host_->ScriptWaitReasons());
    return 1;
  }
  if (normalized == "getscriptstack") {
    const auto frames = host_->GetScriptStack();
    lua_createtable(state_, static_cast<int>(frames.size()), 0);
    for (size_t index = 0; index < frames.size(); ++index) {
      PushFrame(frames[index]);
      lua_rawseti(state_, -2, static_cast<int>(index + 1u));
    }
    return 1;
  }
  if (normalized == "setscriptstack") {
    if (!lua_istable(state_, 2)) {
      host_->DebugLog(1, "setScriptStack");
      return 0;
    }
    host_->SetScriptStack(ReadFrame(2));
    return 0;
  }
  if (normalized == "getscriptblock") {
    const auto block = host_->GetScriptBlock(ReadFrame(2));
    if (!block.has_value()) {
      host_->DebugLog(1, "getScriptBlock");
      lua_createtable(state_, 0, 0);
    } else {
      PushTagTable(*block);
    }
    return 1;
  }
  if (normalized == "getscriptsize") {
    if (lua_type(state_, 2) != LUA_TSTRING) {
      host_->DebugLog(1, "getScriptSize");
      lua_pushnil(state_);
      return 1;
    }
    Value size;
    std::string operation_error;
    if (!host_->EngineOperation(
            method, {Value(LuaString(state_, 2))}, &size,
            &operation_error)) {
      host_->DebugLog(1, "getScriptSize");
      lua_pushnil(state_);
    } else {
      lua_pushnumber(state_, size.ToNumber());
    }
    return 1;
  }
  if (normalized == "settagfilter") {
    return SetRegistryValue(&tag_filter_reference_, false);
  }
  if (normalized == "seteventfilter") {
    return SetRegistryValue(&event_filter_reference_, true);
  }
  if (normalized == "seteventhandler") {
    if (!lua_istable(state_, 2)) return luaL_error(state_, "setEventHandler expects a table");
    lua_pushnil(state_);
    while (lua_next(state_, 2) != 0) {
      if (lua_type(state_, -2) == LUA_TSTRING && lua_type(state_, -1) == LUA_TSTRING) {
        SetEventHandler(LuaString(state_, -2), LuaString(state_, -1));
      }
      lua_pop(state_, 1);
    }
    return 0;
  }
  if (normalized == "setlogfilter") {
    // CLua::SetLogFilter accepts a function only (unlike setEventFilter,
    // which also accepts a handler table).
    if (lua_type(state_, 2) != LUA_TFUNCTION) {
      host_->DebugLog(1, "setLogFilter");
      return 0;
    }
    if (log_filter_reference_ != kNoReference) {
      luaL_unref(state_, LUA_REGISTRYINDEX, log_filter_reference_);
    }
    lua_pushvalue(state_, 2);
    log_filter_reference_ = luaL_ref(state_, LUA_REGISTRYINDEX);
    return 0;
  }
  if (normalized == "sethttpresponse") {
    if (lua_type(state_, 2) != LUA_TSTRING) {
      host_->DebugLog(1, "setHttpResponse");
      return 0;
    }
    http_response_ = LuaString(state_, 2);
    return 0;
  }
  if (normalized == "savetomemory") {
    Value bytes;
    std::string operation_error;
    if (!host_->EngineOperation(method, {}, &bytes, &operation_error) ||
        !bytes.is_string()) {
      host_->DebugLog(1, "saveToMemory");
      lua_pushnil(state_);
    } else {
      const std::string data = bytes.ToString();
      lua_pushlstring(state_, data.data(), data.size());
    }
    return 1;
  }
  if (normalized == "loadfrommemory") {
    if (lua_type(state_, 2) != LUA_TSTRING) {
      host_->DebugLog(1, "loadFromMemory");
      return 0;
    }
    Value ignored;
    std::string operation_error;
    if (!host_->EngineOperation(
            method, {Value(LuaString(state_, 2))}, &ignored,
            &operation_error)) {
      host_->DebugLog(1, "loadFromMemory");
    }
    return 0;
  }
  if (normalized == "loadpngcomments") {
    if (lua_type(state_, 2) != LUA_TSTRING) {
      host_->DebugLog(1, "loadPngComments");
      lua_pushnil(state_);
      return 1;
    }
    std::string bytes;
    std::vector<std::pair<std::string, std::string>> comments;
    if (!host_->ReadFile(LuaString(state_, 2), &bytes) ||
        !ReadPngComments(bytes, &comments)) {
      host_->DebugLog(1, "loadPngComments");
      lua_pushnil(state_);
      return 1;
    }
    lua_createtable(state_, 0, static_cast<int>(comments.size()));
    for (const auto& comment : comments) {
      lua_pushlstring(state_, comment.second.data(), comment.second.size());
      lua_setfield(state_, -2, comment.first.c_str());
    }
    return 1;
  }
  if (normalized == "restorefontcache") {
    if (lua_type(state_, 2) != LUA_TSTRING) {
      host_->DebugLog(1, "restoreFontCache");
      return 0;
    }
    Value ignored;
    std::string operation_error;
    if (!host_->EngineOperation(
            method, {Value(LuaString(state_, 2))}, &ignored,
            &operation_error)) {
      host_->DebugLog(1, "restoreFontCache");
    }
    return 0;
  }
  if (normalized == "setusemultitouch" ||
      normalized == "setflicksensitivity") {
    if (lua_type(state_, 2) != LUA_TNUMBER) {
      host_->DebugLog(1, method);
      return 0;
    }
    Value ignored;
    std::string operation_error;
    host_->EngineOperation(method, {ReadValue(2)}, &ignored, &operation_error);
    return 0;
  }
  if (normalized == "setusetouchhold") {
    if (lua_type(state_, 2) != LUA_TBOOLEAN) {
      host_->DebugLog(1, "setUseTouchHold");
      return 0;
    }
    Value ignored;
    std::string operation_error;
    host_->EngineOperation(method, {ReadValue(2)}, &ignored, &operation_error);
    return 0;
  }
  if (normalized == "debugskip") {
    if (!lua_istable(state_, 2)) {
      host_->DebugLog(1, "debugSkip");
      return 0;
    }
    std::vector<Value> arguments;
    for (const char* key : {"index", "line", "label"}) {
      lua_getfield(state_, 2, key);
      const int type = lua_type(state_, -1);
      if ((std::strcmp(key, "label") == 0 && type == LUA_TSTRING) ||
          (std::strcmp(key, "label") != 0 && type == LUA_TNUMBER)) {
        arguments.emplace_back(key);
        arguments.push_back(ReadValue(-1));
      }
      lua_pop(state_, 1);
    }
    Value ignored;
    std::string operation_error;
    if (arguments.empty() ||
        !host_->EngineOperation(method, arguments, &ignored,
                                &operation_error)) {
      host_->DebugLog(1, "debugSkip");
    }
    return 0;
  }
  if (normalized == "setuseglobalcapture") {
    host_->DebugLog(
        lua_type(state_, 2) == LUA_TBOOLEAN ? 2 : 1,
        lua_type(state_, 2) == LUA_TBOOLEAN
            ? "setUseGlobalCapture is supported only on Windows"
            : "setUseGlobalCapture");
    return 0;
  }
  if (normalized == "callshellexecute") {
    host_->DebugLog(lua_istable(state_, 2) ? 2 : 1,
                    lua_istable(state_, 2)
                        ? "callShellExecute is supported only on Windows"
                        : "callShellExecute");
    lua_pushnil(state_);
    return 1;
  }
  if (normalized == "writeclipboard") {
    host_->DebugLog(lua_type(state_, 2) == LUA_TSTRING ? 2 : 1,
                    lua_type(state_, 2) == LUA_TSTRING
                        ? "writeClipboard is supported only on Windows"
                        : "writeClipboard");
    return 0;
  }
  if (normalized == "dumpmemorystatus") {
    host_->DebugLog(2, "dumpMemoryStatus");
    lua_pushnil(state_);
    return 1;
  }

  std::vector<Value> arguments;
  const int count = lua_gettop(state_);
  for (int index = 2; index <= count; ++index) arguments.push_back(ReadValue(index));
  Value result;
  std::string error;
  const bool supported = host_->EngineOperation(method, arguments, &result, &error);
  if (!supported && !error.empty()) host_->DebugLog(2, error);
  if (normalized == "isloadingsurface") {
    lua_pushboolean(state_, supported && result.ToBoolean());
    return 1;
  }
  return 0;
}

bool LuaRuntime::CallRegistryFunction(
    int table_reference, const std::string& name, const RuntimeTag* tag,
    const std::unordered_map<std::string, Value>* params, bool* handled,
    LuaError* error) {
  if (handled != nullptr) *handled = false;
  if (table_reference == kNoReference) return true;
  const auto read_handled = [this]() {
    const int type = lua_type(state_, -1);
    if (type == LUA_TNIL) return false;
    if (type == LUA_TNUMBER) return lua_tonumber(state_, -1) != 0;
    if (type == LUA_TBOOLEAN) return lua_toboolean(state_, -1) != 0;
    if (type == LUA_TSTRING) {
      const std::string value = LuaString(state_, -1);
      return !value.empty() && value != "0" && value != "false";
    }
    return lua_toboolean(state_, -1) != 0;
  };
  lua_rawgeti(state_, LUA_REGISTRYINDEX, table_reference);
  if (lua_isfunction(state_, -1)) {
    PushEngineObject();
    lua_pushlstring(state_, name.data(), name.size());
    if (tag != nullptr) PushTagParameters(*tag);
    else PushParameters(params != nullptr
                            ? *params
                            : std::unordered_map<std::string, Value>{});
    if (!ProtectedCall(3, 1, name, error)) return false;
    if (handled != nullptr) *handled = read_handled();
    lua_pop(state_, 1);
    return true;
  }
  lua_getfield(state_, -1, name.c_str());
  lua_remove(state_, -2);
  if (!lua_isfunction(state_, -1)) {
    lua_pop(state_, 1);
    return true;
  }
  PushEngineObject();
  if (tag != nullptr) PushTagParameters(*tag);
  else PushParameters(params != nullptr ? *params : std::unordered_map<std::string, Value>{});
  if (!ProtectedCall(2, 1, name, error)) return false;
  if (handled != nullptr) *handled = read_handled();
  lua_pop(state_, 1);
  return true;
}

bool LuaRuntime::FilterTag(const RuntimeTag& tag, bool* handled,
                           LuaError* error) {
  return CallRegistryFunction(tag_filter_reference_, tag.name, &tag, nullptr,
                              handled, error);
}

bool LuaRuntime::FireEvent(
    const std::string& event_name,
    const std::unordered_map<std::string, Value>& parameters, bool* handled,
    LuaError* error) {
  bool filtered = false;
  if (!CallRegistryFunction(event_filter_reference_, event_name, nullptr,
                            &parameters, &filtered, error)) {
    return false;
  }
  if (filtered) {
    if (handled != nullptr) *handled = true;
    return true;
  }
  return CallEventHandler(event_name, parameters, handled, error);
}

bool LuaRuntime::CallEventHandler(
    const std::string& event_name,
    const std::unordered_map<std::string, Value>& parameters, bool* handled,
    LuaError* error) {
  const std::string canonical =
      event_name == "onClickWaitIn" ? "onClickWait" : event_name;
  const auto handler = event_handlers_.find(canonical);
  if (handler == event_handlers_.end()) {
    if (handled != nullptr) *handled = false;
    return true;
  }
  Value ignored;
  if (!Call(handler->second, parameters, &ignored, error)) return false;
  if (handled != nullptr) *handled = true;
  return true;
}

std::string LuaRuntime::EventHandler(const std::string& event_name) const {
  const std::string canonical =
      event_name == "onClickWaitIn" ? "onClickWait" : event_name;
  const auto found = event_handlers_.find(canonical);
  return found == event_handlers_.end() ? std::string{} : found->second;
}

bool LuaRuntime::SetEventHandler(const std::string& event_name,
                                 const std::string& function_name) {
  std::string canonical =
      event_name == "onClickWaitIn" ? "onClickWait" : event_name;
  static const std::unordered_set<std::string> kNativeHandlers = {
      "onEnterFrame", "onClickWait", "onClickWaitOut", "onSave",
      "onLoad", "onInputEvent", "onDebugSkipOut"};
  if (kNativeHandlers.find(canonical) == kNativeHandlers.end()) return false;
  event_handlers_.insert_or_assign(std::move(canonical), function_name);
  return true;
}

}  // namespace aetherinternal::artemis::script
