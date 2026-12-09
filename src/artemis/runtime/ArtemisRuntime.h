#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_RUNTIME_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_RUNTIME_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ArtemisAudioEngine.h"
#include "ArtemisEmoteBridge.h"
#include "ArtemisHttpClient.h"
#include "ArtemisRenderer.h"
#include "ArtemisScriptEngine.h"
#include "ArtemisVfs.h"
#include "ArtemisVideoEngine.h"

namespace aetherinternal::artemis::runtime {

enum class RuntimeInputType {
  kPointerDown,
  kPointerMove,
  kPointerUp,
  kPointerScroll,
  kKeyDown,
  kKeyUp,
  kText,
  kBack,
};

struct RuntimeInput {
  RuntimeInputType type = RuntimeInputType::kPointerMove;
  double x = 0;
  double y = 0;
  double delta_x = 0;
  double delta_y = 0;
  int64_t pointer_id = 0;
  int64_t button = 0;
  int64_t key = 0;
  int64_t modifiers = 0;
  uint32_t codepoint = 0;
};

struct RuntimeUiTarget {
  std::string id;
  double left = 0;
  double top = 0;
  double width = 0;
  double height = 0;
  double hit_x = 0;
  double hit_y = 0;
  bool has_hit_point = false;
  bool center_hit = false;
};

class RuntimeLogger {
 public:
  virtual ~RuntimeLogger() = default;
  virtual void Log(int level, const std::string& subsystem,
                   const std::string& message) = 0;
  virtual bool PlatformRequest(const std::string& operation,
                               const std::string& argument) {
    (void)operation;
    (void)argument;
    return false;
  }
};

class ArtemisRuntimeTestAccessor;

class ArtemisRuntime final : public ArtemisCommandSink {
 public:
  explicit ArtemisRuntime(RuntimeLogger* logger = nullptr);
  void SetFragmentShaderExecutor(ArtemisFragmentShaderExecutor* executor) {
    renderer_.SetFragmentShaderExecutor(executor);
  }

  void SetNativeVariant(script::ArtemisNativeVariant variant) {
    native_variant_ = variant;
    script_.SetNativeVariant(variant);
  }
  void SetWritablePath(const std::filesystem::path& path) {
    writable_root_ = path;
    vfs_.SetWritableRoot(path);
  }
  void SetSaveInGameDirectory(bool enabled) {
    save_in_game_directory_ = enabled;
  }
  void SetCachePath(const std::filesystem::path& path) { cache_root_ = path; }
  void SetMaxVisualDeltaMs(uint32_t milliseconds) {
    max_visual_delta_ms_ = milliseconds;
  }
  bool Open(const std::filesystem::path& game_root,
            const std::string& startup_script = {},
            const std::string& platform = "WINDOWS");
  bool Tick(uint32_t delta_ms);
  void Pause();
  void Resume();
  void Resize(uint32_t width, uint32_t height);
  void SetSurfaceSize(uint32_t width, uint32_t height);
  void DiscardSurfaceFrameCache();
  void SendInput(const RuntimeInput& input);
  void SendSurfaceInput(const RuntimeInput& input);
  bool CompletePurchase(int result, const std::string& title,
                        const std::string& description,
                        const std::string& price, const std::string& token,
                        int error_response,
                        const std::string& error_message);
  bool CompleteCallNative(const std::string& result);
  bool CompleteDialog(int result, const std::string& text);

  const std::vector<uint8_t>& frame() const { return renderer_.frame(); }
  uint32_t width() const { return renderer_.width(); }
  uint32_t height() const { return renderer_.height(); }
  uint32_t stride() const { return renderer_.stride(); }
  uint64_t frame_serial() const { return renderer_.frame_serial(); }
  bool BuildGpuCompositionPlan(ArtemisGpuCompositionPlan* plan) {
    return renderer_.BuildGpuCompositionPlan(plan);
  }
  const std::string& gpu_plan_reject_reason() const {
    return renderer_.gpu_plan_reject_reason();
  }
  const std::vector<uint8_t>& surface_frame();
  uint32_t surface_width() const {
    return surface_width_ != 0 ? surface_width_ : renderer_.width();
  }
  uint32_t surface_height() const {
    return surface_height_ != 0 ? surface_height_ : renderer_.height();
  }
  uint32_t surface_stride() const { return surface_width() * 4u; }
  uint64_t surface_frame_serial();
  ScriptRunState script_state() const { return script_.state(); }
  std::string script_wait_reason() const { return script_.ScriptWaitReason(); }
  std::unordered_map<std::string, Value> script_wait_reasons() const {
    return script_.ScriptWaitReasons();
  }
  bool transition_active() const { return renderer_.transition_active(); }
  uint64_t transition_elapsed_ms() const {
    return renderer_.transition_elapsed_ms();
  }
  uint64_t transition_duration_ms() const {
    return renderer_.transition_duration_ms();
  }
  bool transition_completion_pending() const {
    return renderer_.transition_completion_pending();
  }
  std::vector<script::ScriptFrameInfo> script_stack() const {
    return script_.GetScriptStack();
  }
  const std::string& last_error() const { return last_error_; }
  uint64_t cached_surface_bytes() const {
    return renderer_.cached_surface_bytes();
  }
  size_t surface_cache_entry_count() const {
    return renderer_.surface_cache_entry_count();
  }
  size_t surface_cache_binding_count() const {
    return renderer_.surface_cache_binding_count();
  }
  size_t surface_cache_history_count() const {
    return renderer_.surface_cache_history_count();
  }
  uint64_t surface_cache_pinned_bytes() const {
    return renderer_.surface_cache_pinned_bytes();
  }
  uint64_t intermediate_cache_hits() const {
    return renderer_.intermediate_cache_hits();
  }
  uint64_t intermediate_cache_misses() const {
    return renderer_.intermediate_cache_misses();
  }
  size_t layer_count() const { return renderer_.layer_count(); }
  size_t emote_player_count() const { return emote_players_.size(); }
  size_t emote_layer_count() const { return emote_layers_.size(); }
  size_t emote_player_template_count() const {
    return emote_player_templates_.size();
  }
  uint64_t emote_render_submitted_count() const {
    return emote_render_submitted_count_;
  }
  uint64_t emote_render_completed_count() const {
    return emote_render_completed_count_;
  }
  uint64_t emote_render_active_completed_count() const {
    return emote_render_active_completed_count_;
  }
  size_t emote_pending_readback_count() const {
    return std::count_if(
        emote_players_.begin(), emote_players_.end(),
        [](const auto& item) { return item.second.readback_pending; });
  }
  size_t emote_gpu_output_capable_count() const;
  size_t emote_gpu_frame_count() const {
    return renderer_.gpu_emote_frame_count();
  }
  std::string emote_gpu_reject_summary() const {
    return renderer_.gpu_emote_reject_summary();
  }
  uint32_t emote_scene_render_interval_ms() const {
    return emote_scene_render_interval_ms_;
  }
  double emote_render_cost_ms() const { return emote_render_cost_ms_; }
  double emote_create_cost_ms() const { return emote_create_cost_ms_; }
  double emote_create_max_cost_ms() const { return emote_create_max_cost_ms_; }
  double emote_cache_clone_cost_ms() const {
    return emote_cache_clone_cost_ms_;
  }
  double emote_materialize_cost_ms() const {
    return emote_materialize_cost_ms_;
  }
  double emote_sdk_create_cost_ms() const {
    return emote_sdk_create_cost_ms_;
  }
  double emote_template_seed_cost_ms() const {
    return emote_template_seed_cost_ms_;
  }
  uint64_t emote_template_hit_count() const {
    return emote_template_hit_count_;
  }
  uint64_t emote_template_miss_count() const {
    return emote_template_miss_count_;
  }
  double emote_progress_cost_ms() const { return emote_progress_cost_ms_; }
  double emote_setup_cost_ms() const { return emote_setup_cost_ms_; }
  double emote_sdk_draw_cost_ms() const { return emote_sdk_draw_cost_ms_; }
  double emote_read_pixels_cost_ms() const { return emote_read_pixels_cost_ms_; }
  double emote_gpu_batch_cost_ms() const { return emote_gpu_batch_cost_ms_; }
  double emote_fence_cost_ms() const { return emote_fence_cost_ms_; }
  double emote_flush_cost_ms() const { return emote_flush_cost_ms_; }
  double emote_read_submit_cost_ms() const {
    return emote_read_submit_cost_ms_;
  }
  double emote_read_wait_cost_ms() const { return emote_read_wait_cost_ms_; }
  double emote_read_copy_cost_ms() const { return emote_read_copy_cost_ms_; }
  double tick_pre_emote_cost_ms() const { return tick_pre_emote_cost_ms_; }
  double tick_emote_cost_ms() const { return tick_emote_cost_ms_; }
  double tick_renderer_cost_ms() const { return tick_renderer_cost_ms_; }
  double tick_post_renderer_cost_ms() const {
    return tick_post_renderer_cost_ms_;
  }
  uint32_t emote_render_width() const { return emote_render_width_; }
  uint32_t emote_render_height() const { return emote_render_height_; }
  double composite_cost_ms() const { return renderer_.composite_cost_ms(); }
  double presentation_cost_ms() const { return presentation_cost_ms_; }
  size_t emote_active_player_count() const {
    return 0;
  }
  size_t runtime_journal_size() const { return runtime_journal_.size(); }
  std::vector<std::string> layer_ids() const { return renderer_.layer_ids(); }
  size_t ui_event_count() const {
    return layer_events_.size() + key_events_.size() +
           key_repeat_events_.size();
  }
  std::vector<RuntimeUiTarget> click_targets() const;
  std::string debug_variable(const std::string& name) const {
    return script_.variables().Get(name).ToString();
  }
  std::string debug_lua_variable(const std::string& name) const {
    return script_.DebugLuaVariable(name).ToString();
  }
  const std::string& last_script_debug_message() const {
    return script_.last_debug_message();
  }
  std::vector<std::string> command_trace() const {
    return script_.command_trace();
  }
  std::vector<std::string> native_command_coverage() const;
  std::vector<ArtemisSoundInfo> debug_sound_info(
      const std::string& id = {}) const {
    return audio_.GetSoundInfo(id);
  }
  size_t debug_deferred_surface_input_count() const {
    return deferred_surface_inputs_.size();
  }
  const std::string& last_input_debug() const { return last_input_debug_; }
  bool dialog_active() const { return native_dialog_.active; }
  const std::string& dialog_title() const { return native_dialog_.title; }
  const std::string& dialog_message() const { return native_dialog_.message; }
  const std::string& dialog_text() const { return native_dialog_.text; }
  bool dialog_yes_no() const { return native_dialog_.yes_no; }
  bool dialog_text_field() const { return native_dialog_.text_field; }
  int debug_mode() const { return debug_mode_; }
  int debug_level() const { return debug_level_; }

  bool Execute(const RuntimeTag& tag, VariableStore* variables,
               std::string* error) override;
  bool BeforeScriptNode(const std::string& file, size_t index,
                        const script::IetNode& node, VariableStore* variables,
                        std::string* error) override;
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

 private:
  friend class ArtemisRuntimeTestAccessor;

  void Log(int level, const std::string& subsystem,
           const std::string& message) const;
  void ApplyVolumeSystemVariables();
  bool ExecuteSystemVariable(const RuntimeTag& tag, VariableStore* variables);
  bool ConfigureLayerEvent(const RuntimeTag& tag);
  bool ConfigureKeyEvent(const RuntimeTag& tag);
  bool ConfigureKeyRole(const RuntimeTag& tag);
  bool ConfigureNativeEvent(const RuntimeTag& tag);
  bool DispatchNativeEvent(const std::string& name);
  bool SetAutoMode(bool enabled, bool force);
  bool SetCommandSkip(bool enabled, bool force);
  bool SetControlSkip(bool enabled, bool force);
  bool NativeSkipStatusActive() const;
  bool AdvanceNativeSkipStatus();
  bool ResumeMissingOpeningWait();
  bool SetAvoid(bool enabled);
  bool DispatchRclick();
  bool DispatchEvent(const RuntimeTag& event, const std::string& type,
                     double x = 0, double y = 0);
  void FireLuaLifecycle(
      const std::string& name,
      const std::unordered_map<std::string, Value>& parameters = {});
  bool ResumeExternalWaitAndDispatchEvents(const std::string& reason);
  bool DrainPendingLayerEvents();
  bool ProcessPointerFrame();
  void ClearTextLinkHover();
  bool BeginLayerDrag(int64_t pointer_id, const std::string& id,
                      double x, double y);
  bool CreateNativeSlider(const RuntimeTag& tag);
  void DeleteNativeSlider(const std::string& id);
  void UpdateNativeSlider(const std::string& id, double x, double y);
  std::string HitEvent(const std::string& type, double x, double y) const;
  static std::string EventKey(const std::string& type, const std::string& id);
  static std::string AttributeString(const RuntimeTag& tag,
                                     const std::string& name);
  bool SaveStateFile(const std::string& file, std::string* error);
  bool LoadStateFile(const std::string& file, std::string* error);
  bool RestoreLegacyStaleSelectionMessage(std::string* error);
  bool RestoreLegacyBgmFromLua();
  bool ExecuteFileCommand(const RuntimeTag& tag, std::string* error);
  bool SaveScreenshot(const RuntimeTag& tag, bool layer,
                      std::string* error);
  bool RestoreRuntimeJournal(const ArtemisStateSnapshot& snapshot,
                             std::string* error);
  bool RestoreEmoteSurfacesAfterLoad(std::string* error);
  RuntimeTag CaptureRuntimeStateTag() const;
  bool RestoreRuntimeStateTag(const RuntimeTag& tag);
  static bool ShouldJournal(const std::string& command);
  static bool IsTransientAudioCommand(const std::string& command);
  void JournalCommand(const RuntimeTag& tag);
  void JournalTweenLayerDeletions();
  static bool IsPersistentBgmCommand(const std::string& command);
  void UpdatePersistentBgmJournal(const RuntimeTag& tag);
  void ResetKeyRoles();
  bool RoleContainsKey(int role, int64_t key) const;
  bool RoleIsDown(int role) const;
  bool HandleNativePreDecide(int64_t key);
  bool HandleNativeStatusDecide(int64_t key);
  bool StepScriptFrame();
  bool EnterHide();
  bool LeaveHide();
  bool EnterBacklog();
  bool LeaveBacklog();
  void SetNativeKey(int64_t key, bool down, bool defer_release = false,
                    int64_t pointer_id = -1);
  void DispatchNativeKeyRelease(int64_t key,
                                bool suppress_status_decide = false,
                                bool synthetic_source = false,
                                int64_t pointer_id = -1);
  static int64_t NormalizeNativeKey(int64_t key);
  static int64_t PointerButtonKey(int64_t button);
  void BeginNativeDialog(const RuntimeTag& tag);
  void CompleteNativeDialog(int result);
  bool HandleNativeDialogInput(const RuntimeInput& input);
  void QueueDeferredSurfaceInput(const RuntimeInput& input);
  void ReplayDeferredSurfaceInput();
  bool MaterializeEmoteFiles(const std::vector<std::string>& logical_files,
                             std::vector<std::string>* physical_files,
                             std::string* error);
  // Build a small hot set of SDK players before the first interactive save
  // click. Official E-mote player creation is synchronous, so doing this
  // during game open turns a later character replacement into a cheap clone.
  void PrewarmEmoteTemplates();
  bool CollectLive2dAssets(const script::EmoteLayerOptions& options,
                           std::vector<ArtemisLive2dAsset>* assets,
                           std::string* error);
  bool BeginEmotePlayerRender(uint64_t handle, std::string* error);
  bool RequestEmotePlayerReadback(uint64_t handle, std::string* error);
  bool FinishEmotePlayerRender(uint64_t handle, std::string* error);
  // Render a player to completion.  Host-created replacement surfaces may
  // opt into a non-blocking GPU handoff so the old frame remains visible while
  // the new shared texture fence is retired on a later tick.
  bool RenderEmotePlayer(uint64_t handle, std::string* error,
                         bool allow_async_gpu = false);
  void DiscardPendingEmoteFrames(uint64_t handle);
  void DetachEmotePlayer(uint64_t handle);
  void PublishPendingEmotePlayers();
  void UpdateEmotePlayers(uint32_t delta_ms);
  void InvalidateSurfaceFrame();
  void EnsureSurfaceFrame();

  RuntimeLogger* logger_ = nullptr;
  std::filesystem::path writable_root_;
  std::filesystem::path cache_root_;
  bool save_in_game_directory_ = false;
  storage::ArtemisVfs vfs_;
  ArtemisRenderer renderer_;
  uint32_t surface_width_ = 0;
  uint32_t surface_height_ = 0;
  uint64_t surface_source_frame_serial_ =
      std::numeric_limits<uint64_t>::max();
  uint64_t surface_frame_serial_ = 0;
  bool surface_frame_dirty_ = true;
  std::vector<uint8_t> surface_frame_;
  ArtemisScriptEngine script_;
  struct EmotePlayerState {
    uint64_t handle = 0;
    std::string layer_id;
    uint32_t width = 0;
    uint32_t height = 0;
    bool automatic_progress = true;
    bool attached = false;
    bool surface_reference_owned = false;
    bool first_frame_pending = false;
    // A CPU seed is only needed when a scene has no already-published E-mote
    // frame. Later actors retain that scene frame until their async GPU target
    // is ready, so seeding them synchronously would turn a character add into
    // a visible click hitch.
    bool cpu_seed_required = true;
    bool render_pending = false;
    bool readback_pending = false;
    bool render_requested = false;
    bool pending_progress_modified = false;
    bool gpu_output_pending = false;
    bool last_render_used_gpu = true;
    uint32_t gpu_import_retry_ms = 0;
    // Lock the physical shared-texture size after the first GPU frame. Layer
    // transforms can contain sub-pixel tween noise; reallocating/importing a
    // CVPixelBuffer whenever ceil() crosses a pixel both stalls iOS and makes
    // the composition plan briefly sample mismatched dimensions.
    uint32_t gpu_target_width = 0;
    uint32_t gpu_target_height = 0;
    double pending_progress_frames = 0.0;
    // Each visible SDK surface owns its own cadence. Sharing a scene-global
    // slot divided animation FPS by the number of characters.
    uint32_t render_accumulator_ms = 0;
    // Readbacks can overlap across players. Track latency per surface so a
    // later submission cannot overwrite the sample for an earlier frame.
    uint64_t render_cost_started_us = 0;
    uint32_t reference_count = 1;
    std::unique_ptr<ArtemisEmotePlayerBridge> bridge;
    // CEmoteSurface keeps one GPU surface for its lifetime and renders each
    // new pose into that surface.  The portable bridge uses RGBA pixels, but
    // it must preserve the same lifetime: allocating a stage-sized image on
    // every tick causes severe allocator pressure after save/load restores
    // multiple animated characters.
    std::shared_ptr<RgbaImage> frame;
    bool render_region_known = false;
    uint32_t render_left = 0;
    uint32_t render_top = 0;
    uint32_t render_width = 0;
    uint32_t render_height = 0;
  };
  bool FlushPendingEmoteProgress(EmotePlayerState* state,
                                 std::string* error);
  std::unordered_map<uint64_t, EmotePlayerState> emote_players_;
  std::unordered_map<std::string, uint64_t> emote_layers_;
  // Lua can retain an IEmotePlayer proxy after its stage surface is deleted.
  // Keep a bounded tombstone set so calls from that stale proxy become
  // harmless no-ops instead of raising and unregistering lifecycle callbacks.
  std::unordered_set<uint64_t> retired_emote_handles_;
  std::deque<uint64_t> retired_emote_handle_order_;
  // One untouched SDK player per resource set makes scene/save transitions
  // clone a ready player instead of rereading and validating large PSBs.
  std::unordered_map<std::string,
                     std::unique_ptr<ArtemisEmotePlayerBridge>>
      emote_player_templates_;
  std::deque<std::string> emote_player_template_order_;
  // A materialized PSB is immutable for the lifetime of a mounted game. Keep
  // the logical-to-physical mapping so a repeated layer creation does not
  // decompress and hash the same PF entry again. The filesystem fallback in
  // MaterializeEmoteFiles reconstructs this map after an app restart when a
  // unique same-size cache entry exists; ambiguous or missing entries fall
  // back to the verified content-hash path.
  std::mutex emote_materialize_mutex_;
  std::unordered_map<std::string, std::string> emote_materialized_files_;
  bool emote_templates_prewarm_attempted_ = false;
  uint64_t next_emote_handle_ = 1;
  // Script-driven players participate even when automatic_progress is false;
  // obsolete in-flight frames are rejected at semantic mutations.
  uint32_t emote_scene_render_interval_ms_ = 16;
  uint32_t emote_scene_render_accumulator_ms_ = 0;
  double emote_render_cost_ms_ = 0.0;
  double emote_create_cost_ms_ = 0.0;
  double emote_create_max_cost_ms_ = 0.0;
  double emote_cache_clone_cost_ms_ = 0.0;
  double emote_materialize_cost_ms_ = 0.0;
  double emote_sdk_create_cost_ms_ = 0.0;
  double emote_template_seed_cost_ms_ = 0.0;
  uint64_t emote_template_hit_count_ = 0;
  uint64_t emote_template_miss_count_ = 0;
  double emote_progress_cost_ms_ = 0.0;
  double emote_setup_cost_ms_ = 0.0;
  double emote_sdk_draw_cost_ms_ = 0.0;
  double emote_read_pixels_cost_ms_ = 0.0;
  double emote_gpu_batch_cost_ms_ = 0.0;
  double emote_fence_cost_ms_ = 0.0;
  double emote_flush_cost_ms_ = 0.0;
  double emote_read_submit_cost_ms_ = 0.0;
  double emote_read_wait_cost_ms_ = 0.0;
  double emote_read_copy_cost_ms_ = 0.0;
  double tick_pre_emote_cost_ms_ = 0.0;
  double tick_emote_cost_ms_ = 0.0;
  double tick_renderer_cost_ms_ = 0.0;
  double tick_post_renderer_cost_ms_ = 0.0;
  uint32_t emote_render_width_ = 0;
  uint32_t emote_render_height_ = 0;
  double presentation_cost_ms_ = 0.0;
  uint64_t emote_render_submitted_count_ = 0;
  uint64_t emote_render_completed_count_ = 0;
  uint64_t emote_render_active_completed_count_ = 0;
  script::ArtemisNativeVariant native_variant_ =
      script::ArtemisNativeVariant::kCompatibleV2;
  bool opened_ = false;
  bool paused_ = false;
  std::string last_error_;
  std::unordered_map<std::string, RuntimeTag> layer_events_;
  std::unordered_set<std::string> disabled_layer_events_;
  std::unordered_map<std::string, RuntimeTag> sound_events_;
  std::unordered_map<std::string, RuntimeTag> video_events_;
  std::unordered_map<int64_t, RuntimeTag> key_events_;
  std::unordered_map<int64_t, RuntimeTag> key_repeat_events_;
  std::unordered_map<int, std::unordered_set<int64_t>> key_roles_;
  std::unordered_set<int64_t> native_keys_down_;
  struct DeferredPointerKeyRelease {
    int64_t key = 0;
    int64_t pointer_id = -1;
  };
  std::vector<DeferredPointerKeyRelease> deferred_pointer_key_releases_;
  std::unordered_set<int64_t> consumed_pointer_releases_;
  // A layer click may enable command skip before its matching physical
  // pointer release reaches CArtemis' status dispatcher. Remember those
  // pointers so the enabling gesture is not immediately interpreted as the
  // click that stops skip; later clicks still retain native stop semantics.
  std::unordered_set<int64_t> skip_activated_by_pointer_click_;
  std::unordered_map<std::string, RuntimeTag> native_events_;
  struct PointerState {
    double x = 0;
    double y = 0;
    bool reported_down = false;
    std::deque<bool> edges;
  };
  struct LayerDragState {
    std::string id;
    double pointer_left = 0;
    double pointer_top = 0;
    double layer_left = 0;
    double layer_top = 0;
  };
  std::unordered_map<int64_t, PointerState> pointer_states_;
  std::unordered_map<int64_t, std::string> pressed_layers_;
  std::unordered_map<int64_t, uint64_t> pressed_text_links_;
  std::unordered_map<int64_t, ArtemisTextLinkHit> hovered_text_links_;
  std::unordered_map<int64_t, LayerDragState> dragged_layers_;
  struct NativeSliderState {
    std::string id;
    std::string root_layer;
    std::string background_layer;
    std::string controller_layer;
    std::string variable;
    bool vertical = false;
    int minimum = 0;
    int maximum = 0;
  };
  std::map<std::string, NativeSliderState> native_sliders_;
  std::unordered_map<int64_t, std::string> dragged_sliders_;
  std::unordered_map<int64_t, std::string> hovered_layers_;
  struct PendingLayerEvent {
    RuntimeTag event;
    std::string type;
    double x = 0;
    double y = 0;
  };
  std::deque<PendingLayerEvent> pending_layer_events_;
  std::string last_input_debug_;
  bool pending_setonpush_release_ = false;
  uint64_t pending_setonpush_release_frame_ = 0;
  ScriptRunState pending_setonpush_release_state_ = ScriptRunState::kIdle;
  uint64_t notified_input_wait_exit_generation_ = 0;
  int debug_mode_ = 0;
  int debug_level_ = 0;
  uint16_t debug_server_port_ = 0;
  std::string debug_server_root_;
  ArtemisAudioEngine audio_;
  ArtemisHttpClient http_;
  ArtemisVideoEngine video_;
  std::vector<RuntimeTag> runtime_journal_;
  std::unordered_set<std::string> native_command_coverage_;
  bool restoring_state_ = false;
  bool legacy_stale_selection_migration_pending_ = false;
  // CommandAutosave accepts only the literal modes "0", "1" and "2".
  int autosave_mode_ = 1;
  bool automode_allowed_ = false;
  bool automode_enabled_ = false;
  bool automode_stop_by_click_ = false;
  bool automode_stop_by_stop_ = false;
  std::vector<std::string> automode_sync_sounds_;
  struct NativeIconInfo {
    bool enabled = false;
    std::string layer;
  };
  std::unordered_map<std::string, NativeIconInfo> automode_icons_;
  std::unordered_map<std::string, NativeIconInfo> backlog_icons_;
  bool command_skip_allowed_ = false;
  bool command_skip_enabled_ = false;
  bool control_skip_enabled_ = false;
  bool skip_unread_ = false;
  bool already_read_mode_ = false;
  bool hide_allowed_ = false;
  bool backlog_allowed_ = false;
  std::unordered_set<std::string> hide_windows_;
  std::unordered_set<std::string> backlog_hide_layers_;
  enum class NativeUiMode { kNormal, kHide, kBacklog };
  NativeUiMode native_ui_mode_ = NativeUiMode::kNormal;
  bool rclick_allowed_ = false;
  std::string rclick_file_ = "rclick.iet";
  bool rclick_active_ = false;
  size_t rclick_base_depth_ = 0;
  std::string avoid_file_;
  int avoid_window_button_ = 0;
  bool avoid_active_ = false;
  int64_t mouse_autohide_ms_ = 0;
  uint64_t automode_deadline_ms_ = 0;
  // Hosts may smooth unusually long presentation frames without changing
  // script, audio, or video clocks. Zero preserves the runtime API's raw
  // caller-provided delta semantics for tests and non-interactive hosts.
  uint32_t max_visual_delta_ms_ = 0;
  struct NativeDialogState {
    bool active = false;
    bool platform_owned = false;
    bool yes_no = false;
    bool text_field = false;
    std::string title;
    std::string message;
    std::string result_variable;
    std::string text_variable;
    std::string text;
    size_t maximum_characters = 0;
  };
  NativeDialogState native_dialog_;
  bool purchase_pending_ = false;
  std::string purchase_result_variable_;
  bool call_native_pending_ = false;
  std::string call_native_result_variable_;
  struct PendingRuntimeCommand {
    RuntimeTag tag;
    std::vector<std::string> surfaces;
  };
  std::deque<PendingRuntimeCommand> pending_runtime_commands_;
  bool completing_renderer_command_ = false;
  bool surface_barrier_chain_active_ = false;
  // Keep a zero-wait layer setup off the host surface when the following
  // native batch starts a tween. The writable stage is committed only after
  // that tween/trans command has established its initial values.
  bool defer_zero_wait_tween_frame_ = false;
  // CArtemis consumes the input edge that skips a transition during the
  // current Execute call. Ignore the rest of that host-frame input burst so
  // rapid taps cannot fall through to the stale layer tree behind the
  // transition.
  bool transition_input_blocked_until_tick_ = false;
  // Native CommandLyc blocks inside CSurfaceManager::Load, leaving platform
  // input in the host queue until the command returns. Our portable decoder
  // is asynchronous, so retain the same events while its private replacement
  // barrier is active and deliver them in order on later engine frames.
  std::deque<RuntimeInput> deferred_surface_inputs_;
  bool replaying_deferred_surface_input_ = false;
  int use_multi_touch_ = 0;
  bool use_touch_hold_ = false;
  double flick_sensitivity_ = 0;
};

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_RUNTIME_H_
