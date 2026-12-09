#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_RENDERER_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_RENDERER_H_

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ArtemisScriptEngine.h"
#include "ArtemisEmoteBridge.h"
#include "ArtemisTextRenderer.h"
#include "ImageDecoder.h"

namespace aetherinternal::artemis::runtime {

struct ArtemisTweenCompletion {
  std::string id;
  bool sync = false;
  bool has_callback = false;
  RuntimeTag callback;
};

struct ArtemisFragmentShaderRequest {
  std::string id;
  std::string source;
  const RgbaImage* foreground = nullptr;
  const RgbaImage* mask = nullptr;
  bool mask_uses_alpha = true;
  double alpha = 1.0;
  uint32_t color_multiply = 0xffffffffu;
  const std::unordered_map<std::string, std::vector<float>>* constants =
      nullptr;
  const std::unordered_map<std::string, std::shared_ptr<RgbaImage>>* textures =
      nullptr;
};

struct ArtemisGpuCompositionPoint {
  double x = 0.0;
  double y = 0.0;
};

struct ArtemisGpuCompositionEntry {
  // CPU segments contain ordinary Artemis layers between native E-mote
  // surfaces. GPU entries contain one imported SDK texture. Exactly one is
  // valid for every entry.
  std::shared_ptr<RgbaImage> cpu_image;
  // Stable render-state fingerprint for a CPU segment. The provider uses it
  // to retain the uploaded Godot texture while only E-mote surfaces animate.
  uint64_t cpu_cache_key = 0;
  // Upload identity is deliberately separate from the render-state cache
  // key. Mutable text surfaces keep one Godot texture and update its pixels;
  // recreating a texture for every newly revealed glyph costs an entire
  // mobile frame even though its dimensions and layer identity are stable.
  uint64_t cpu_texture_key = 0;
  uint64_t cpu_texture_revision = 0;
  // Dynamic entries retain their layer identity so a cached plan can bind
  // the latest SDK/text texture without re-walking the entire layer tree.
  std::string source_layer_id;
  ArtemisEmoteGpuFrame gpu_frame;
  std::array<ArtemisGpuCompositionPoint, 6> destination{};
  std::array<ArtemisGpuCompositionPoint, 6> source{};
  int clip_left = 0;
  int clip_top = 0;
  int clip_right = 0;
  int clip_bottom = 0;
  float opacity = 1.0f;
  float base_opacity = 1.0f;
  // A replacement E-mote player cross-fades only its imported character
  // textures. Ordinary animation frames keep one entry and never fade.
  bool gpu_crossfade_previous = false;
};

struct ArtemisGpuCompositionPlan {
  uint32_t width = 0;
  uint32_t height = 0;
  uint64_t frame_serial = 0;
  std::vector<ArtemisGpuCompositionEntry> entries;
};

class ArtemisFragmentShaderExecutor {
 public:
  virtual ~ArtemisFragmentShaderExecutor() = default;
  virtual bool Execute(const ArtemisFragmentShaderRequest& request,
                       RgbaImage* output, std::string* error) = 0;
};

class ArtemisRenderer final : public ArtemisCommandSink {
 public:
  explicit ArtemisRenderer(storage::ArtemisVfs* vfs);
  ~ArtemisRenderer();
  static void SetDefaultFragmentShaderExecutor(
      ArtemisFragmentShaderExecutor* executor);
  void SetFragmentShaderExecutor(ArtemisFragmentShaderExecutor* executor) {
    fragment_shader_executor_ = executor;
  }

  void Resize(uint32_t width, uint32_t height);
  void Update(uint32_t delta_ms);
  // Runtime calls this at the beginning of a host tick, before pointer/Lua
  // commands can mutate the writable Artemis stage.
  void CaptureHostPresentedFrame();
  // Host-side asynchronous decoding emulates native CommandLyc's synchronous
  // CSurfaceManager::Load(file, false). Keep the last completed host frame
  // visible until every resumed command in that native script frame has run.
  void BeginSurfaceBarrierStage();
  // Install completed asynchronous surface loads without evolving or
  // compositing the stage. Native synchronous CommandLyc never presents its
  // intermediate "old layer deleted, replacement not loaded" state.
  void PollSurfaceLoads();
  // Finish a native-synchronous surface barrier. Terminal batches publish the
  // writable layer tree; running scenarios can keep it hidden until stage
  // evolution. If an older transition is still active, update its live
  // destination without replacing the frame currently visible to the host.
  void CommitSurfaceBarrierStage(bool publish_writable_stage = true);
  bool Execute(const RuntimeTag& tag, VariableStore* variables,
               std::string* error) override;

  // CSurfaceManager bindings exposed through CLua. A binding keeps a logical
  // reference independently of layer ownership; its decoded payload may be
  // released by the bounded cache and loaded again on the next use.
  bool BindSurface(const std::string& file, bool asynchronous,
                   std::string* error = nullptr,
                   bool high_priority = false);
  void UnbindSurface(const std::string& file);
  void ClearSurfaceLoadQueue();
  bool IsLoadingSurface(
      const std::optional<std::string>& file = std::nullopt) const;
  bool IsSurfaceCached(const std::string& file) const;
  // The runtime uses this narrow diagnostic to distinguish an optional
  // opening illustration that is absent from a normal black stage.
  const std::string& last_missing_surface() const {
    return last_missing_surface_;
  }
  void ClearMissingSurfaceNotice() { last_missing_surface_.clear(); }

  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  uint32_t stride() const { return width_ * 4u; }
  uint64_t frame_serial() const {
    return surface_barrier_stage_active_
               ? surface_barrier_visible_serial_
               : frame_serial_;
  }
  const std::vector<uint8_t>& frame() const {
    return surface_barrier_stage_active_
               ? surface_barrier_visible_frame_
               : frame_;
  }
  size_t layer_count() const { return layers_.size(); }
  size_t gpu_emote_frame_count() const;
  std::string gpu_emote_reject_summary() const;
  const std::string& gpu_plan_reject_reason() const {
    return gpu_plan_reject_reason_;
  }
  size_t shader_count() const { return shaders_.size(); }
  const std::string* FindShaderSource(const std::string& id) const;
  uint64_t cached_surface_bytes() const { return cached_surface_bytes_; }
  // Diagnostic counters used by the host probe while investigating native
  // surface-cache pressure. They intentionally expose only aggregate data.
  size_t surface_cache_entry_count() const { return surfaces_.size(); }
  size_t surface_cache_binding_count() const { return surface_bindings_.size(); }
  size_t surface_cache_history_count() const { return surface_history_.size(); }
  uint64_t surface_cache_pinned_bytes() const {
    uint64_t total = 0;
    for (const auto& item : surfaces_) {
      if (item.second && item.second.use_count() > 1) {
        total += item.second->pixels.size();
      }
    }
    return total;
  }
  uint64_t intermediate_cache_hits() const {
    return intermediate_cache_hits_;
  }
  uint64_t intermediate_cache_misses() const {
    return intermediate_cache_misses_;
  }
  double composite_cost_ms() const { return composite_cost_ms_; }
  bool links_enabled() const { return text_renderer_->links_enabled(); }
  const std::string& current_message() const {
    return text_renderer_->current_message();
  }
  std::vector<RuntimeTag> message_script_blocks(
      const std::string& id) const {
    return text_renderer_->MessageScriptBlocks(id);
  }
  bool RestoreFontCache(const std::string& prefix,
                        std::string* error = nullptr) {
    return text_renderer_->RestoreFontCache(prefix, error);
  }
  void CaptureNativeBacklog(ArtemisStateSnapshot* snapshot) const {
    text_renderer_->CaptureNativeBacklog(snapshot);
  }
  bool RestoreNativeBacklog(const ArtemisStateSnapshot& snapshot,
                            std::string* error = nullptr) {
    return text_renderer_->RestoreNativeBacklog(snapshot, error);
  }
  std::vector<std::string> HitTest(double x, double y) const;
  // Returns whether a layer and all of its ancestors participate in the
  // display tree. Script-rendered modal controls use this to keep their
  // pointer surface from leaking into the stage underneath.
  bool IsLayerVisible(const std::string& id) const;
  bool GetLayerBounds(const std::string& id, double* left, double* top,
                      double* width, double* height) const;
  bool GetLayerHitPoint(const std::string& id, double* x, double* y) const;
  std::optional<ArtemisTextLinkHit> TextLinkAt(double x, double y) const;
  void SetTextLinkHovered(uint64_t id, bool hovered);
  bool NavigateBacklog(bool toward_older, std::string* error = nullptr);
  bool GetLayerDragOrigin(const std::string& id, double* left,
                          double* top) const;
  bool SetLayerPosition(const std::string& id, double left, double top);
  bool SetLayerDragPosition(const std::string& id, double left, double top);
  bool IsLayerDraggable(const std::string& id) const;
  bool RenameLayerTree(const std::string& id, const std::string& to);
  std::vector<std::string> layer_ids() const;
  std::vector<std::string> root_layer_order() const;
  void RestoreRootLayerOrder(const std::vector<std::string>& roots);
  bool EncodeFramePng(uint32_t output_width, uint32_t output_height,
                      std::vector<uint8_t>* output,
                      std::string* error = nullptr);
  // CommandTakess renders the current stage into CStage's persistent
  // screenshot surface. CommandSavess reads this cached surface later, after
  // menus and save UI may already have changed the live stage.
  void TakeScreenshot();
  bool EncodeScreenshotPng(uint32_t output_width, uint32_t output_height,
                           std::vector<uint8_t>* output,
                           std::string* error = nullptr);
  bool EncodeLayerPng(const std::string& id, uint32_t output_width,
                      uint32_t output_height, std::vector<uint8_t>* output,
                      std::string* error = nullptr);
  void SetVideoFrame(const std::string& id,
                     const std::shared_ptr<RgbaImage>& image,
                     bool fullscreen);
  void DeleteVideoFrame(const std::string& id);
  // CEmoteSurface renders into an Artemis layer-owned RGBA surface. A new
  // player keeps the prior same-id E-mote frame visible until its configured
  // first frame is ready; all frame swaps preserve wrapper transforms.
  void SetEmoteFrame(const std::string& id,
                     const std::shared_ptr<RgbaImage>& image);
  void SetEmoteGpuFrame(const std::string& id,
                        ArtemisEmoteGpuFrame frame,
                        uint64_t player_generation = 0);
  bool CanPresentGpuEmote(const std::string& id) const;
  bool ComputeEmoteGpuTargetSize(const std::string& id,
                                 uint32_t logical_width,
                                 uint32_t logical_height,
                                 uint32_t* target_width,
                                 uint32_t* target_height) const;
  bool BuildGpuCompositionPlan(ArtemisGpuCompositionPlan* plan);
  void EnsureEmoteLayer(const std::string& id);
  bool HasEmoteLayer(const std::string& id) const;
  void DeleteEmoteFrame(const std::string& id);
  std::vector<ArtemisTweenCompletion> DrainTweenCompletions();
  std::vector<std::string> DrainTweenLayerDeletions();
  bool transition_active() const { return transition_.active; }
  uint64_t transition_elapsed_ms() const { return transition_.elapsed_ms; }
  uint64_t transition_duration_ms() const { return transition_.duration_ms; }
  bool transition_completion_pending() const {
    return transition_completion_pending_;
  }
  bool transition_skippable() const {
    return transition_.active && transition_.skippable;
  }
  void FinishTransition();
  bool DrainTransitionCompletion();
  bool text_tween_wait_active() const {
    return text_tween_wait_id_.has_value();
  }
  bool FinishTextTweenWait();
  bool input_text_tween_active() const;
  bool FinishInputTextTween();
  bool DrainTextTweenCompletion();
  // CArtemis::Execute turns the configured message glyph on only after the
  // current text tween has settled. SetStatus/GlyphOff hides it as soon as
  // the input state is rewound.
  void SetInputWaiting(bool waiting, bool page_break = false);
  // SetAvoid replaces the stage output with one loaded surface while the
  // underlying stage continues to evolve. Passing an empty file restores the
  // normal composited stage.
  bool SetAvoidSurface(const std::string& file, std::string* error = nullptr);
  // Native hide/backlog UI fades configured window layer sets over one
  // second, preserving the layer's pre-hide alpha for the matching fade-in.
  void FadeLayer(const std::string& id, bool visible);
  // Glyph/automode/backlog indicator layers use CDisplayObject::SetVisible,
  // not the one-second window fade path.
  void SetLayerVisible(const std::string& id, bool visible);
  // The native libraries hand CommandDialog to their platform view and keep
  // the stage visible underneath. the renderer also composites an equivalent
  // modal surface so every AetherKiri host can provide the same interaction.
  void ShowNativeDialog(const std::string& title, const std::string& message,
                        bool yes_no, bool text_field,
                        const std::string& text = {});
  void UpdateNativeDialogText(const std::string& text);
  void HideNativeDialog();
  bool native_dialog_active() const { return native_dialog_.active; }
  // Returns 1 for OK/Yes, 0 for No, and -1 when no button was hit.
  int NativeDialogChoiceAt(double x, double y) const;

 private:
  enum class BlendMode {
    kNormal = 0,
    kAdd = 1,
    kMultiply = 2,
    // Native CLayer reserves value 3 and exposes screen as layer mode 4.
    kScreen = 4,
  };
  struct Matrix {
    double a = 1;
    double b = 0;
    double c = 0;
    double d = 1;
    double tx = 0;
    double ty = 0;
  };
  struct RenderTarget {
    std::vector<uint8_t>* pixels = nullptr;
    int left = 0;
    int top = 0;
    uint32_t width = 0;
    uint32_t height = 0;
  };
  struct DirtyRegion {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    bool valid() const { return right > left && bottom > top; }
  };
  struct AnimationFrame {
    std::shared_ptr<RgbaImage> image;
    std::shared_ptr<RgbaImage> mask;
    bool mask_uses_alpha = true;
    std::string source;
  };
  struct Layer {
    std::string id;
    std::shared_ptr<RgbaImage> image;
    ArtemisEmoteGpuFrame gpu_frame;
    ArtemisEmoteGpuFrame gpu_previous_frame;
    uint64_t gpu_player_generation = 0;
    uint32_t gpu_crossfade_elapsed_ms = 0;
    uint32_t gpu_crossfade_duration_ms = 0;
    std::shared_ptr<RgbaImage> mask;
    bool mask_uses_alpha = true;
    std::string source;
    double left = 0;
    double top = 0;
    double anchor_x = 0;
    double anchor_y = 0;
    double scale_x = 100;
    double scale_y = 100;
    double rotation = 0;
    uint8_t alpha = 255;
    bool visible = true;
    bool reverse_x = false;
    bool reverse_y = false;
    bool has_clip = false;
    double clip_left = 0;
    double clip_top = 0;
    double clip_width = 0;
    double clip_height = 0;
    bool draggable = false;
    bool has_drag_area = false;
    double drag_left = 0;
    double drag_top = 0;
    double drag_width = 0;
    double drag_height = 0;
    double clickable_threshold = 0;
    int intermediate_render = 0;
    std::shared_ptr<RgbaImage> intermediate_render_mask;
    bool intermediate_render_mask_uses_alpha = true;
    bool negative = false;
    bool grayscale = false;
    uint32_t color_multiply = 0xffffffffu;
    BlendMode blend = BlendMode::kNormal;
    std::string shader;
    std::unordered_map<std::string, std::vector<float>> shader_constants;
    std::unordered_map<std::string, std::shared_ptr<RgbaImage>>
        shader_textures;
    mutable uint64_t shader_cache_fingerprint = 0;
    mutable bool shader_cache_valid = false;
    mutable RgbaImage shader_cache_image;
    bool animation = false;
    bool animation_started = false;
    uint64_t animation_start_ms = 0;
    uint64_t animation_frame_time_ms = 0;
    int animation_repeat = -1;
    std::map<uint64_t, AnimationFrame> animation_frames;
  };
  struct Tween {
    std::string id;
    std::string property;
    double from = 0;
    double to = 0;
    uint64_t duration_ms = 0;
    uint64_t delay_ms = 0;
    uint64_t loop_delay_ms = 0;
    uint64_t start_ms = 0;
    uint64_t end_ms = 0;
    bool started = false;
    std::string easing;
    int loop = 0;
    int yoyo = 0;
    bool reversed = false;
    bool delete_layer = false;
    bool sync = false;
    bool has_callback = false;
    RuntimeTag callback;
  };
  struct TweenSequence {
    std::deque<Tween> queue;
  };
  struct StageTransition {
    bool active = false;
    bool skippable = false;
    int type = 0;
    int vague = 0;
    uint64_t elapsed_ms = 0;
    uint64_t duration_ms = 0;
    std::vector<uint8_t> from;
    std::vector<uint8_t> to;
    std::shared_ptr<RgbaImage> rule;
  };
  struct GlyphInfo {
    bool homing = false;
    bool normal_enabled = false;
    bool page_break_enabled = false;
    std::string normal_layer;
    std::string page_break_layer;
    double normal_left = 0;
    double normal_top = 0;
    double page_break_left = 0;
    double page_break_top = 0;
  };
  struct NativeDialogView {
    bool active = false;
    bool yes_no = false;
    bool text_field = false;
    std::string title;
    std::string message;
    std::string text;
    std::shared_ptr<RgbaImage> overlay;
  };
  struct IntermediateCache {
    uint64_t fingerprint = 0;
    uint64_t last_used = 0;
    int left = 0;
    int top = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool alpha_opaque = false;
    std::vector<uint8_t> pixels;
  };
  struct GpuCpuSegmentCache {
    std::shared_ptr<RgbaImage> image;
    std::array<ArtemisGpuCompositionPoint, 6> destination{};
    std::array<ArtemisGpuCompositionPoint, 6> source{};
    int clip_left = 0;
    int clip_top = 0;
    int clip_right = 0;
    int clip_bottom = 0;
    uint64_t last_used = 0;
  };

  static const Value* Attribute(const RuntimeTag& tag, const char* name);
  static std::string StringAttribute(const RuntimeTag& tag, const char* name,
                                     const std::string& fallback = {});
  static double NumberAttribute(const RuntimeTag& tag, const char* name,
                                double fallback = 0);
  static bool NaturalLess(const std::string& left, const std::string& right);
  static bool NumberStringLess(const std::string& left,
                               const std::string& right);
  bool LayerStackLess(const Layer* left, const Layer* right) const;
  static uint32_t ParseColor(const std::string& value, uint32_t fallback);
  static BlendMode ParseBlendMode(const std::string& value);
  bool CanFlattenGpuIntermediate(const Layer& layer) const;
  std::string GpuEmoteRejectReason(const std::string& id) const;
  static double Ease(double progress, const std::string& easing);
  static Matrix Multiply(const Matrix& left, const Matrix& right);
  static Matrix LocalTransform(const Layer& layer);
  static bool Invert(const Matrix& matrix, Matrix* inverse);
  static std::pair<double, double> TransformPoint(const Matrix& matrix,
                                                  double x, double y);
  static bool MaskUsesAlpha(const RgbaImage& image);
  static double MaskAlpha(const RgbaImage& image, bool uses_alpha,
                          uint32_t x, uint32_t y);

  std::shared_ptr<RgbaImage> LoadSurface(const std::string& requested,
                                        std::string* resolved,
                                        std::string* error);
  bool ResolveSurfacePath(const std::string& requested,
                          std::string* resolved) const;
  void ProcessSurfaceLoadQueue();
  void CorrectSurfaceCache();
  bool CreateLayer(const RuntimeTag& tag, std::string* error);
  bool ExecuteEventCg(const RuntimeTag& tag, std::string* error);
  bool ExecuteEventCgReserve(const RuntimeTag& tag, std::string* error);
  bool ExecuteAnimation(const RuntimeTag& tag, std::string* error);
  bool LoadAnimationFrame(const RuntimeTag& tag, AnimationFrame* frame,
                          std::string* error);
  void ApplyAnimationFrame(Layer* layer, const AnimationFrame& frame);
  void UpdateAnimation(Layer* layer);
  void StartSurfaceWorkers();
  void StopSurfaceWorkers();
  void SurfaceWorkerMain();
  void EnsureLayerAncestors(const std::string& id);
  void DeleteLayerTree(const std::string& id);
  void ApplyProperties(Layer* layer, const RuntimeTag& tag);
  void SetProperty(Layer* layer, const std::string& property, double value);
  bool WorldTransform(const Layer& layer, Matrix* transform, double* alpha,
                      bool* visible) const;
  bool ImageWorldTransform(const Layer& layer, Matrix* transform,
                           double* alpha, bool* visible) const;
  void CompleteTween(Tween* tween);
  void DeleteFinishedTweenLayers();
  bool UpdateTween(Tween* tween);
  void FinishSequence(TweenSequence* sequence);
  bool BeginTransition(const RuntimeTag& tag, std::string* error);
  void RenderTransition();
  void CompleteTransition();
  std::shared_ptr<RgbaImage> TileToStage(const RgbaImage& image) const;
  void MarkFrameDirty(bool invalidate_gpu_plan = true);
  bool ImageContentBounds(const Layer& layer, const RgbaImage& image,
                          DirtyRegion* bounds) const;
  void MarkEmoteFrameDirty(const Layer& layer);
  void RefreshEmoteBounds();
  void Composite();
  void RebuildNativeDialog();
  void CompositeNativeDialog();
  void CompositeLayer(const Layer& layer, const RenderTarget& destination,
                      double alpha_scale = 1.0);
  uint64_t ShaderFingerprint(const Layer& layer, double alpha) const;
  uint64_t LayerCompositionFingerprint(const Layer& layer) const;
  uint64_t GpuPlanStructureFingerprint() const;
  uint64_t IntermediateFingerprint(
      const Layer& root, const std::vector<const Layer*>& ordered,
      const RenderTarget& destination, double excluded_alpha) const;
  void InvalidateIntermediateCacheForLayer(const std::string& id);
  void StoreIntermediateCache(const std::string& id,
                              IntermediateCache cache);
  void CompositeIntermediate(const Layer& root,
                             const std::vector<const Layer*>& ordered,
                             const RenderTarget& destination,
                             double excluded_alpha);
  void BlendPixel(std::vector<uint8_t>* destination, size_t offset,
                  uint8_t red, uint8_t green, uint8_t blue,
                  double source_alpha, BlendMode blend) const;
  void QueryLayer(const RuntimeTag& tag, VariableStore* variables);
  void ExecuteGlyph(const RuntimeTag& tag);
  void GlyphOn(bool page_break);
  void GlyphOff();
  bool HitTestLayer(const Layer& layer, double x, double y) const;
  void SyncMessageSurface(const std::string& id);
  void SyncMessageTree(const std::string& id);
  bool EditLayer(const RuntimeTag& tag, std::string* error);
  static bool EncodePng(const RgbaImage& image, std::vector<uint8_t>* output,
                        std::string* error);
  static RgbaImage Resample(const RgbaImage& image, uint32_t width,
                            uint32_t height);

  storage::ArtemisVfs* vfs_ = nullptr;
  ArtemisFragmentShaderExecutor* fragment_shader_executor_ = nullptr;
  uint32_t width_ = 1280;
  uint32_t height_ = 720;
  std::vector<uint8_t> frame_;
  std::vector<uint8_t> presented_frame_;
  std::vector<uint8_t> host_presented_frame_;
  uint64_t host_presented_serial_ = 0;
  bool surface_barrier_stage_active_ = false;
  std::vector<uint8_t> surface_barrier_visible_frame_;
  uint64_t surface_barrier_visible_serial_ = 0;
  std::shared_ptr<RgbaImage> screenshot_surface_;
  uint64_t frame_serial_ = 0;
  bool dirty_ = true;
  DirtyRegion dirty_region_;
  bool dirty_region_valid_ = false;
  std::unordered_map<std::string, DirtyRegion> emote_bounds_;
  double composite_cost_ms_ = 0.0;
  StageTransition transition_;
  bool transition_completion_pending_ = false;
  std::optional<std::string> text_tween_wait_id_;
  bool text_tween_completion_pending_ = false;
  std::unordered_map<std::string, Layer> layers_;
  // Native Artemis keeps event-CG reservations outside the ordinary layer
  // tree.  The reservation is replayed by a later event-CG command and is
  // also used to remove a group of event layers by deleteid.
  std::unordered_map<std::string, RuntimeTag> event_cg_reservations_;
  std::unordered_map<std::string, IntermediateCache> intermediate_cache_;
  std::unordered_map<uint64_t, GpuCpuSegmentCache> gpu_cpu_segment_cache_;
  uint64_t gpu_cpu_segment_cache_clock_ = 0;
  ArtemisGpuCompositionPlan gpu_plan_cache_;
  uint64_t gpu_plan_structure_revision_ = 1;
  uint64_t gpu_plan_cache_revision_ = 0;
  uint64_t gpu_plan_structure_fingerprint_ = 0;
  bool gpu_plan_structure_dirty_ = true;
  std::string gpu_plan_reject_reason_;
  std::unordered_map<const RgbaImage*, uint64_t> image_revisions_;
  uint64_t intermediate_cache_clock_ = 0;
  uint64_t intermediate_cache_hits_ = 0;
  uint64_t intermediate_cache_misses_ = 0;
  size_t intermediate_cache_bytes_ = 0;
  static constexpr size_t kIntermediateCacheLimitBytes =
      256u * 1024u * 1024u;
  std::unordered_map<std::string, std::string> shaders_;
  std::unordered_map<std::string, uint8_t> hidden_layer_alphas_;
  std::unordered_map<std::string, GlyphInfo> glyphs_;
  std::string active_glyph_layer_;
  std::optional<std::string> active_glyph_message_;
  double active_glyph_width_ = 0;
  bool input_waiting_ = false;
  bool input_page_break_ = false;
  std::unordered_map<std::string, std::shared_ptr<RgbaImage>> surfaces_;
  std::string last_missing_surface_;
  std::deque<std::string> surface_history_;
  struct SurfaceBinding {
    std::shared_ptr<RgbaImage> image;
    size_t count = 0;
  };
  struct PendingSurfaceBinding {
    size_t count = 0;
    uint64_t generation = 0;
  };
  struct AsyncSurfaceTask {
    std::string resolved;
    std::string key;
    uint64_t generation = 0;
    bool high_priority = false;
  };
  struct AsyncSurfaceResult {
    std::string key;
    uint64_t generation = 0;
    std::shared_ptr<RgbaImage> image;
  };
  std::unordered_map<std::string, SurfaceBinding> surface_bindings_;
  std::unordered_map<std::string, PendingSurfaceBinding>
      pending_surface_bindings_;
  std::mutex async_surface_mutex_;
  std::condition_variable async_surface_ready_;
  std::deque<AsyncSurfaceTask> async_surface_tasks_;
  std::deque<AsyncSurfaceResult> async_surface_results_;
  std::vector<std::thread> async_surface_workers_;
  bool async_surface_stopping_ = false;
  uint64_t async_surface_generation_ = 0;
  std::shared_ptr<RgbaImage> avoid_surface_;
  NativeDialogView native_dialog_;
  std::unique_ptr<ArtemisTextRenderer> text_renderer_;
  uint64_t tween_clock_ms_ = 0;
  std::vector<TweenSequence> tween_sequences_;
  std::optional<TweenSequence> building_tween_sequence_;
  std::vector<ArtemisTweenCompletion> tween_completions_;
  std::vector<std::string> pending_tween_deletes_;
  std::vector<std::string> completed_tween_deletes_;
  uint64_t cached_surface_bytes_ = 0;
  static constexpr uint64_t kSurfaceCacheLimitBytes = 256u * 1024u * 1024u;
};

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_RENDERER_H_
