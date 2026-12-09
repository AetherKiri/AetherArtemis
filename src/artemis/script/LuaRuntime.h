#ifndef AETHERARTEMIS_SCRIPT_LUA_RUNTIME_H_
#define AETHERARTEMIS_SCRIPT_LUA_RUNTIME_H_

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Expression.h"

struct lua_State;

namespace aetherinternal::artemis::script {

enum class ArtemisNativeVariant {
  kMain,
  kCompatible,
  kCompatibleV2,
};

struct RuntimeTag {
  std::string name;
  std::unordered_map<std::string, Value> attributes;
  std::vector<Value> positional;
  int64_t line = 0;
};

struct ScriptFrameInfo {
  std::unordered_map<std::string, Value> fields;
  std::vector<RuntimeTag> reserved_commands;
  bool reserved_commands_zero_based = false;
};

struct PointerPoint {
  double x = 0;
  double y = 0;
  int64_t id = 0;
};

struct EmoteLayerOptions {
  std::string id;
  std::vector<std::string> files;
  // Live2D layers use the same proxy lifetime as E-mote surfaces, but carry
  // the native Artemis model3 entry separately from the E-mote resource list.
  bool live2d = false;
  std::string live2d_file;
  std::string live2d_texture_suffix;
  uint32_t width = 0;
  uint32_t height = 0;
  bool automatic_progress = true;
};

class LuaHost {
 public:
  virtual ~LuaHost() = default;

  virtual Value GetVariable(const std::string& name) const = 0;
  virtual bool DispatchTag(const RuntimeTag& tag, bool enqueue,
                           std::string* error) = 0;
  virtual void DebugLog(int level, const std::string& message) = 0;
  virtual bool ReadFile(const std::string& path, std::string* contents) const = 0;
  virtual bool FileExists(const std::string& path) const = 0;
  virtual void SetMagicPath(const std::string& alias,
                            const std::string& path) {
    (void)alias;
    (void)path;
  }

  virtual uint64_t NowMilliseconds() const;
  // Lua's e:now() is backed by the native wall clock.  Runtime hosts may
  // expose a deterministic script clock through NowMilliseconds() for frame
  // scheduling, while this value must continue advancing during a single Lua
  // callback (some shipped scripts spin until a real-time deadline).
  virtual uint64_t RealtimeMilliseconds() const { return NowMilliseconds(); }
  virtual uint64_t RandomValue();
  virtual int64_t FrameNumber() const { return 0; }
  virtual bool QueryInput(const std::string& operation, int64_t key) const;
  // CLua::OverrideKey installs a synthetic low-six-bit input status for one
  // of Artemis' 320 logical keys, or for every key when key is omitted.
  // Omitting status removes the override.
  virtual bool OverrideKey(std::optional<int64_t> key,
                           std::optional<int64_t> status) {
    (void)key;
    (void)status;
    return false;
  }
  virtual PointerPoint MousePoint() const { return {}; }
  virtual std::vector<PointerPoint> TouchPoints() const { return {}; }

  virtual int ScriptStatus() const { return 0; }
  virtual void SetScriptStatus(int status) { (void)status; }
  virtual std::string ScriptWaitReason() const { return {}; }
  virtual std::unordered_map<std::string, Value> ScriptWaitReasons() const {
    return {};
  }
  virtual std::vector<ScriptFrameInfo> GetScriptStack() const { return {}; }
  virtual bool SetScriptStack(const ScriptFrameInfo& frame) {
    (void)frame;
    return false;
  }
  virtual std::optional<RuntimeTag> GetScriptBlock(
      const ScriptFrameInfo& query) const {
    (void)query;
    return std::nullopt;
  }

  // CEmotePlayerProxy is a real Lua userdata in the main and compatible-v2
  // runtimes. Keep its multi-return methods and object identity out of the
  // scalar EngineOperation boundary.
  virtual std::optional<uint64_t> CreateEmoteLayer(
      const EmoteLayerOptions& options, std::string* error);
  virtual std::optional<uint64_t> GetEmoteLayer(
      const std::string& id, bool next, std::string* error);
  virtual std::optional<uint64_t> CloneEmotePlayer(
      uint64_t handle, std::string* error);
  virtual bool AssignEmoteState(uint64_t destination, uint64_t source,
                                std::string* error);
  virtual bool InvokeEmotePlayer(const std::string& method, uint64_t handle,
                                 const std::vector<Value>& arguments,
                                 std::vector<Value>* results,
                                 std::string* error);
  virtual std::string GetEmoteVersion() const { return {}; }

  // Engine-specific host operations such as surface preloading and native API
  // calls are kept behind one typed boundary. Returning false means the
  // operation is unsupported, not that Lua itself failed.
  virtual bool EngineOperation(const std::string& operation,
                               const std::vector<Value>& arguments,
                               Value* result, std::string* error);
};

struct LuaError {
  std::string source;
  std::string message;
  explicit operator bool() const { return !message.empty(); }
};

class LuaRuntime {
 public:
  explicit LuaRuntime(LuaHost* host);
  ~LuaRuntime();

  LuaRuntime(const LuaRuntime&) = delete;
  LuaRuntime& operator=(const LuaRuntime&) = delete;

  bool valid() const { return state_ != nullptr; }
  bool Execute(const std::string& source_name, const std::string& source,
               LuaError* error = nullptr);
  bool HasFunction(const std::string& function_name) const;
  bool Call(const std::string& function_name,
            const std::unordered_map<std::string, Value>& parameters,
            Value* result = nullptr, LuaError* error = nullptr);
  Value DebugGlobal(const std::string& path) const;
  // CommandDebugreload recreates the native script callback registry before
  // recompiling loaded script files.
  bool Reset();
  void ConfigureNativeVariant(ArtemisNativeVariant variant);
  ArtemisNativeVariant native_variant() const { return native_variant_; }

  // Runs a registered Artemis tag filter. If no filter exists, handled is
  // false. A truthy Lua return value consumes the tag; false/nil falls through
  // to the native command implementation.
  bool FilterTag(const RuntimeTag& tag, bool* handled,
                 LuaError* error = nullptr);
  bool FireEvent(const std::string& event_name,
                 const std::unordered_map<std::string, Value>& parameters,
                 bool* handled = nullptr, LuaError* error = nullptr);
  bool CallEventHandler(
      const std::string& event_name,
      const std::unordered_map<std::string, Value>& parameters,
      bool* handled = nullptr, LuaError* error = nullptr);
  // CLua::SetEventHandler exposes exactly these lifecycle slots. The
  // onClickWaitIn spelling is an alias of onClickWait in the native engine.
  std::string EventHandler(const std::string& event_name) const;
  bool SetEventHandler(const std::string& event_name,
                       const std::string& function_name);

  lua_State* state() const { return state_; }

 private:
  struct EmoteUserdata {
    LuaRuntime* runtime = nullptr;
    uint64_t handle = 0;
  };

  static int EngineMethod(lua_State* state);
  static int EmotePlayerMethod(lua_State* state);
  static int EmotePlayerToString(lua_State* state);
  static LuaRuntime* FromUpvalue(lua_State* state);

  bool ProtectedCall(int argument_count, int result_count,
                     const std::string& source, LuaError* error);
  bool PushGlobalFunction(const std::string& function_name) const;
  void PushEngineObject() const;
  void InstallEngineMethod(const char* method, bool enabled);
  void PushValue(const Value& value) const;
  void PushParameters(
      const std::unordered_map<std::string, Value>& parameters) const;
  void InstallEmotePlayerMetatable();
  void PushEmotePlayer(uint64_t handle);
  EmoteUserdata* CheckEmotePlayer(int stack_index) const;
  void PushTagParameters(const RuntimeTag& tag) const;
  RuntimeTag ReadTag(int stack_index, std::string* error) const;
  ScriptFrameInfo ReadFrame(int stack_index) const;
  void PushFrame(const ScriptFrameInfo& frame) const;
  void PushTagTable(const RuntimeTag& tag) const;
  Value ReadValue(int stack_index) const;
  std::string StringArgument(int stack_index) const;

  int DoEngineMethod(const std::string& method);
  int DoEmotePlayerMethod(const std::string& method);
  int SetRegistryValue(int* reference, bool allow_function);
  bool CallRegistryFunction(int table_reference, const std::string& name,
                            const RuntimeTag* tag,
                            const std::unordered_map<std::string, Value>* params,
                            bool* handled, LuaError* error);

  LuaHost* host_ = nullptr;
  lua_State* state_ = nullptr;
  int tag_filter_reference_ = -2;
  int event_filter_reference_ = -2;
  int log_filter_reference_ = -2;
  ArtemisNativeVariant native_variant_ =
      ArtemisNativeVariant::kCompatibleV2;
  std::string http_response_;
  std::unordered_map<std::string, std::string> event_handlers_;
};

}  // namespace aetherinternal::artemis::script

#endif  // AETHERARTEMIS_SCRIPT_LUA_RUNTIME_H_
