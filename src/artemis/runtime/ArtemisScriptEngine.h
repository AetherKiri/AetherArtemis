#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_SCRIPT_ENGINE_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_SCRIPT_ENGINE_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ArtemisConfig.h"
#include "ArtemisStateCodec.h"
#include "ArtemisVfs.h"
#include "Expression.h"
#include "IetParser.h"
#include "LuaRuntime.h"

namespace aetherinternal::artemis::runtime {

using script::RuntimeTag;
using script::Value;
using script::VariableStore;

class ArtemisCommandSink {
 public:
  virtual ~ArtemisCommandSink() = default;
  virtual bool BeforeScriptNode(const std::string& file, size_t index,
                                const script::IetNode& node,
                                VariableStore* variables, std::string* error) {
    (void)file;
    (void)index;
    (void)node;
    (void)variables;
    (void)error;
    return true;
  }
  virtual bool Execute(const RuntimeTag& tag, VariableStore* variables,
                       std::string* error) = 0;
  virtual bool EngineOperation(const std::string& operation,
                               const std::vector<Value>& arguments,
                               Value* result, std::string* error) {
    (void)operation;
    (void)arguments;
    if (result != nullptr) *result = Value();
    if (error != nullptr) error->clear();
    return false;
  }
  virtual std::optional<uint64_t> CreateEmoteLayer(
      const script::EmoteLayerOptions& options, std::string* error) {
    (void)options;
    if (error != nullptr) *error = "Artemis E-mote is unavailable";
    return std::nullopt;
  }
  virtual std::optional<uint64_t> GetEmoteLayer(
      const std::string& id, bool next, std::string* error) {
    (void)id;
    (void)next;
    if (error != nullptr) *error = "Artemis E-mote is unavailable";
    return std::nullopt;
  }
  virtual std::optional<uint64_t> CloneEmotePlayer(
      uint64_t handle, std::string* error) {
    (void)handle;
    if (error != nullptr) *error = "Artemis E-mote is unavailable";
    return std::nullopt;
  }
  virtual bool AssignEmoteState(uint64_t destination, uint64_t source,
                                std::string* error) {
    (void)destination;
    (void)source;
    if (error != nullptr) *error = "Artemis E-mote is unavailable";
    return false;
  }
  virtual bool InvokeEmotePlayer(const std::string& method, uint64_t handle,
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
  virtual std::string GetEmoteVersion() const { return {}; }
};

enum class ScriptRunState {
  kIdle,
  kRunning,
  kWaitingForTime,
  kWaitingForInput,
  kStopped,
  kExited,
  kError,
  kWaitingForExternal,
};

struct ScriptEngineError {
  std::string file;
  uint32_t line = 0;
  std::string message;
  explicit operator bool() const { return !message.empty(); }
};

class ArtemisScriptEngine final : public script::LuaHost {
 public:
  ArtemisScriptEngine(storage::ArtemisVfs* vfs, ArtemisCommandSink* sink);
  std::map<std::string, std::set<uint32_t>>& read_script_nodes() {
    return read_script_nodes_;
  }

  // Complete built-in command registry reconstructed from the three shipped
  // native Artemis variants. Keep corpus scanners and compatibility tests on
  // the same source of truth as runtime dispatch.
  static bool IsNativeBuiltinCommand(
      const std::string& command, script::ArtemisNativeVariant variant);
  static std::vector<std::string> NativeBuiltinCommands(
      script::ArtemisNativeVariant variant);

  bool Boot(const std::string& platform = "WINDOWS",
            ScriptEngineError* error = nullptr);
  bool Start(const std::string& file, const std::string& label = {},
             ScriptEngineError* error = nullptr);
  bool ReloadScripts(ScriptEngineError* error = nullptr);
  ScriptRunState Step(size_t command_budget = 10000,
                      ScriptEngineError* error = nullptr);
  void ResumeInput();
  void ResumeStopped();
  void BeginExternalWait(std::string reason);
  void BeginScenarioTextWait(std::string reason, bool input);
  bool ResumeExternalWait(const std::string& reason);
  bool WaitingForReason(const std::string& reason) const {
    return external_wait_reason_ == reason;
  }
  void BeginTimeWaitUntil(uint64_t deadline_ms, bool input = false);
  // A zero-duration wait is still a native frame boundary.  Title scripts
  // commonly place a small layer setup immediately before a tween; expose
  // that narrow shape so the runtime can keep the writable setup off-screen
  // until the tween command has been applied on the following frame.
  bool ZeroDurationWaitPrecedesTween() const;
  void AdvanceFrame();
  void AdvanceTime(uint32_t delta_ms) { clock_ms_ += delta_ms; }
  void SetPointer(double x, double y, int64_t pointer_id, bool down);
  void SetPointer(double x, double y, int64_t pointer_id, bool down,
                  bool resume_input);
  void SetKey(int64_t key, bool down, bool resume_input = true);
  bool FireEvent(const std::string& name,
                 const std::unordered_map<std::string, Value>& parameters,
                 bool* handled, std::string* error);
  bool BeginRclick(const std::string& file,
                   ScriptEngineError* error = nullptr);
  bool LeaveRclick(const std::string& file, size_t base_depth,
                   ScriptEngineError* error = nullptr);
  const std::string& current_file() const;
  bool debug_skip_active() const { return debug_skip_target_ != 0; }
  bool DrainDebugSkipCompletion();
  bool CaptureState(ArtemisStateSnapshot* output,
                    std::string* error = nullptr) const;
  bool RestoreState(const ArtemisStateSnapshot& snapshot,
                    std::string* error = nullptr);
  bool SavePersistentVariables(std::string* error = nullptr) const;
  std::string SaveLogicalPath(const std::string& file) const;
  void SetNativeVariant(script::ArtemisNativeVariant variant) {
    lua_.ConfigureNativeVariant(variant);
  }

  ScriptRunState state() const { return state_; }
  bool CanShowWaitGlyph() const;
  uint64_t input_wait_generation() const { return input_wait_generation_; }
  uint64_t input_wait_exit_generation() const {
    return input_wait_exit_generation_;
  }
  const std::unordered_map<std::string, Value>&
  last_input_wait_exit_reasons() const {
    return last_input_wait_exit_reasons_;
  }
  const ArtemisConfig& config() const { return config_; }
  const VariableStore& variables() const { return variables_; }
  VariableStore& variables() { return variables_; }
  script::LuaRuntime& lua() { return lua_; }
  const script::LuaRuntime& lua() const { return lua_; }
  size_t stack_depth() const { return stack_.size(); }
  size_t queued_command_count() const { return command_queue_.size(); }
  bool direct_tag_dispatch_active() const {
    return direct_tag_dispatch_depth_ != 0;
  }
  const std::string& last_debug_message() const { return last_debug_message_; }
  std::vector<std::string> command_trace() const {
    return {command_trace_.begin(), command_trace_.end()};
  }
  Value GetVariable(const std::string& name) const override;
  bool DispatchTag(const RuntimeTag& tag, bool enqueue,
                   std::string* error) override;
  // Native CArtemis::DispatchEvent performs its file/label transition first,
  // then queues the handler on the resulting caret.  Keep this separate from
  // DispatchTag so event calls can restore the interrupted stop/wait state.
  bool DispatchEvent(const RuntimeTag& event, std::string* error = nullptr);
  Value DebugLuaVariable(const std::string& name) const {
    return lua_.DebugGlobal(name);
  }
  void DebugLog(int level, const std::string& message) override;
  bool ReadFile(const std::string& path, std::string* contents) const override;
  bool FileExists(const std::string& path) const override;
  void SetMagicPath(const std::string& alias,
                    const std::string& path) override;
  int ScriptStatus() const override;
  void SetScriptStatus(int status) override;
  // CArtemis::RewindStatus restores the public status saved by SetStatus
  // before a native modal/overlay page took ownership of the input loop.
  void RewindStatus();
  std::string ScriptWaitReason() const override;
  std::unordered_map<std::string, Value> ScriptWaitReasons() const override;
  void SetScriptWaitReasonsOverride(
      std::optional<std::unordered_map<std::string, Value>> reasons) {
    script_wait_reasons_override_ = std::move(reasons);
  }
  std::vector<script::ScriptFrameInfo> GetScriptStack() const override;
  bool SetScriptStack(const script::ScriptFrameInfo& frame) override;
  std::optional<RuntimeTag> GetScriptBlock(
      const script::ScriptFrameInfo& query) const override;
  int64_t FrameNumber() const override { return static_cast<int64_t>(frame_number_); }
  uint64_t NowMilliseconds() const override { return clock_ms_; }
  uint64_t RealtimeMilliseconds() const override {
    return script::LuaHost::NowMilliseconds();
  }
  uint64_t RandomValue() override { return random_() % 65536u; }
  bool QueryInput(const std::string& operation, int64_t key) const override;
  bool OverrideKey(std::optional<int64_t> key,
                   std::optional<int64_t> status) override;
  std::vector<int64_t> ConsumeOverrideDecideKeys();
  bool EngineOperation(const std::string& operation,
                       const std::vector<Value>& arguments, Value* result,
                       std::string* error) override;
  std::optional<uint64_t> CreateEmoteLayer(
      const script::EmoteLayerOptions& options, std::string* error) override;
  std::optional<uint64_t> GetEmoteLayer(
      const std::string& id, bool next, std::string* error) override;
  std::optional<uint64_t> CloneEmotePlayer(
      uint64_t handle, std::string* error) override;
  bool AssignEmoteState(uint64_t destination, uint64_t source,
                        std::string* error) override;
  bool InvokeEmotePlayer(const std::string& method, uint64_t handle,
                         const std::vector<Value>& arguments,
                         std::vector<Value>* results,
                         std::string* error) override;
  std::string GetEmoteVersion() const override;
  script::PointerPoint MousePoint() const override { return mouse_point_; }
  std::vector<script::PointerPoint> TouchPoints() const override;

 private:
  struct DocumentRecord {
    std::string path;
    script::IetDocument document;
  };
  struct Frame {
    std::shared_ptr<DocumentRecord> document;
    size_t node = 0;
    size_t branch_entry = script::kNoNode;
    bool macro = false;
    std::string macro_name;
  };
  struct MacroTarget {
    std::shared_ptr<DocumentRecord> document;
    size_t label_node = script::kNoNode;
  };

  struct QueuedCommand {
    RuntimeTag tag;
    size_t stack_depth = 0;
  };

  // CArtemis stores the public status and wait bookkeeping inside CCaret.
  // StackIn therefore snapshots these fields together with the script
  // position, and StackOut restores the snapshot even when the temporary
  // caret changed status while handling an event.
  struct EventResumeState {
    ScriptRunState state = ScriptRunState::kRunning;
    uint64_t wait_until = 0;
    bool wait_deadline_active = false;
    int native_status = 0;
    int previous_native_status = 0;
    std::string external_wait_reason;
  };

  void PrefetchUpcomingText(const Frame& frame) const;
  void RememberScenarioText(const std::string& path,
                            const std::string& source) const;
  void PrefetchScenarioText(const RuntimeTag& tag) const;
  std::shared_ptr<DocumentRecord> LoadDocument(const std::string& path,
                                               ScriptEngineError* error);
  bool LoadLineTagParameters();
  std::string PreprocessDocument(const std::string& path,
                                 const std::string& source);
  bool PushFrame(const std::string& path, const std::string& label,
                 const RuntimeTag* parameters, bool macro,
                 ScriptEngineError* error, bool fresh_caret = true);
  bool ReturnFrame(ScriptEngineError* error);
  bool ExecuteNode(const script::IetNode& node, size_t node_index,
                   ScriptEngineError* error);
  bool ExecuteTag(RuntimeTag tag, bool apply_filter,
                  ScriptEngineError* error);
  bool ExecuteVariable(const RuntimeTag& tag, ScriptEngineError* error);
  bool RegisterMacros(const std::string& file, ScriptEngineError* error);
  bool LoadMacroLuaFunction(const std::string& function,
                            ScriptEngineError* error);
  RuntimeTag ResolveTag(const script::IetNode& node,
                        ScriptEngineError* error) const;
  Value ResolveValue(const std::string& source,
                     ScriptEngineError* error) const;
  bool EvaluateCondition(const script::IetNode& node, bool* result,
                         ScriptEngineError* error) const;
  void SetError(ScriptEngineError* error, std::string message,
                const script::IetNode* node = nullptr);
  std::string CurrentFile() const;
  static std::string NormalizeCommand(std::string command);
  static const Value* Attribute(const RuntimeTag& tag, const std::string& name);
  static bool AttributeFlag(const RuntimeTag& tag, const std::string& name,
                            bool fallback = false);
  EventResumeState CaptureEventResumeState() const;
  void RestoreEventResumeState(const EventResumeState& state);
  void SetRunState(ScriptRunState state);
  void UpdateDebugSkipState();
  int NativeStatusForState(ScriptRunState state) const;
  ScriptRunState StateForNativeStatus(int status) const;
  bool LoadPersistentVariables();
  void RestoreSystemVariables();
  std::filesystem::path PhysicalSavePath() const;
  std::string LogicalVfsPath(const std::string& path) const;
  uint32_t NativeSaveVersion() const;

  storage::ArtemisVfs* vfs_ = nullptr;
  ArtemisCommandSink* sink_ = nullptr;
  std::map<std::string, std::set<uint32_t>> read_script_nodes_;
  ArtemisConfig config_;
  std::string platform_ = "WINDOWS";
  VariableStore variables_;
  script::ExpressionEvaluator expressions_;
  script::LuaRuntime lua_;
  script::IetParser parser_;
  bool line_tag_parameters_loaded_ = false;
  std::unordered_map<std::string, std::vector<std::string>>
      line_tag_parameters_;
  std::unordered_map<std::string, std::shared_ptr<DocumentRecord>> documents_;
  std::unordered_map<std::string, MacroTarget> macros_;
  std::vector<std::shared_ptr<DocumentRecord>> macro_libraries_;
  std::vector<Frame> stack_;
  std::deque<QueuedCommand> command_queue_;
  mutable std::vector<std::string> scenario_text_sequence_;
  mutable size_t scenario_text_cursor_ = 0;
  size_t direct_tag_dispatch_depth_ = 0;
  std::unordered_map<size_t, EventResumeState> event_resume_states_;
  ScriptRunState state_ = ScriptRunState::kIdle;
  uint64_t input_wait_generation_ = 0;
  uint64_t input_wait_exit_generation_ = 0;
  std::unordered_map<std::string, Value> last_input_wait_exit_reasons_;
  uint64_t wait_until_ = 0;
  // CommandWait always installs a timer, including for STATUS_CLICK_WAIT.
  // Keep this separate from wait_until_ because a zero-duration native wait
  // still yields until the following engine frame.
  bool wait_deadline_active_ = false;
  // Native CArtemis stores the public STATUS independently from the caret
  // that is temporarily executing an event. CLua::{Get,Set}ScriptStatus
  // access this field directly; SetScriptStatus also records the old value.
  int native_status_ = 0;
  int previous_native_status_ = 0;
  std::string last_debug_message_;
  uint64_t frame_number_ = 0;
  uint64_t clock_ms_ = 0;
  script::PointerPoint mouse_point_;
  std::unordered_map<int64_t, script::PointerPoint> touch_points_;
  std::unordered_set<int64_t> keys_down_;
  std::unordered_set<int64_t> keys_pressed_;
  std::unordered_set<int64_t> keys_released_;
  std::array<int, 320> key_overrides_{};
  uint32_t debug_skip_target_ = 0;
  bool debug_skip_completion_pending_ = false;
  std::deque<std::string> command_trace_;
  std::string external_wait_reason_;
  // Status to restore when the current asynchronous operation completes.
  // Keep this separate from previous_native_status_: nested event carets can
  // update the latter while an outer transition is still pending, which used
  // to leave the engine in STATUS_EXTERNAL with an empty wait reason after a
  // menu transition returned.
  std::optional<ScriptRunState> external_wait_resume_state_;
  std::optional<std::unordered_map<std::string, Value>>
      script_wait_reasons_override_;
  std::mt19937 random_;
};

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_SCRIPT_ENGINE_H_
