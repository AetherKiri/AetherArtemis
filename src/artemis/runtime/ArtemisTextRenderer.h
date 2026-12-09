#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_TEXT_RENDERER_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_TEXT_RENDERER_H_

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ArtemisScriptEngine.h"
#include "ImageDecoder.h"

namespace aetherinternal::artemis::runtime {

struct ArtemisMessageSurface {
  std::string id;
  std::shared_ptr<RgbaImage> image;
  double left = 0;
  double top = 0;
  bool visible = true;
  std::string layer_mode = "normal";
};

struct ArtemisTextLinkHit {
  uint64_t id = 0;
  RuntimeTag event;
};

struct ArtemisWaitIconPlacement {
  // Transform from the inline wait-icon container to the message surface.
  std::array<double, 6> transform{1, 0, 0, 1, 0, 0};
  double alpha = 1;
  bool visible = true;
};

// CPU implementation of Artemis message layers.  It owns the font/message
// state behind chgmsg, fontdefault, fontinit, font, print, rt and rp and emits
// ordinary RGBA surfaces for the compositor.
class ArtemisTextRenderer {
 public:
  explicit ArtemisTextRenderer(storage::ArtemisVfs* vfs);
  ~ArtemisTextRenderer();

  ArtemisTextRenderer(const ArtemisTextRenderer&) = delete;
  ArtemisTextRenderer& operator=(const ArtemisTextRenderer&) = delete;

  bool Handles(const std::string& command) const;
  bool Execute(const RuntimeTag& tag, VariableStore* variables,
               std::string* changed_id, std::string* error);
  bool QuerySystemVariable(const RuntimeTag& tag, VariableStore* variables);
  std::vector<std::string> Update(uint32_t delta_ms);
  const ArtemisMessageSurface* FindSurface(const std::string& id) const;
  std::optional<ArtemisWaitIconPlacement> WaitIconPlacement(
      const std::string& id, double icon_width) const;
  bool GetContentSize(const std::string& id, double* width,
                      double* height) const;
  // Rasterizes host-facing Artemis UI text (for the native dialog bridge)
  // with the same configured font backend used by scenario text.
  std::shared_ptr<RgbaImage> RenderUiText(const std::string& text,
                                         uint32_t width, uint32_t height,
                                         double size, uint32_t color,
                                         std::string* error = nullptr);
  // Restores the CFontCacheDumper `<prefix>N.png` + `<prefix>index.dat`
  // bundle used by the native Android runtime.
  bool RestoreFontCache(const std::string& prefix,
                        std::string* error = nullptr);
  bool HasActiveTweens(const std::string& id) const;
  bool FinishActiveTweens(const std::string& id);
  std::optional<ArtemisTextLinkHit> FindLink(
      const std::string& id, double x, double y) const;
  // COneLink aggregates per-character rollover state. Multiple host pointers
  // can therefore keep the same link emphasized until the last one leaves.
  bool SetLinkHovered(uint64_t id, bool hovered);
  // Mirrors CBackLog::Serialize/Deserialize. Native imports use this direct
  // path so completed backlog pages are not executed against the live message
  // layer while restoring a save.
  void CaptureNativeBacklog(ArtemisStateSnapshot* snapshot) const;
  bool RestoreNativeBacklog(const ArtemisStateSnapshot& snapshot,
                            std::string* error = nullptr);
  // CBackLog::Execute consumes native roles 7/8 and swaps the current page.
  // Returns true when the bound backlog remains in a valid state, including
  // attempts to move beyond either end.
  bool NavigateBacklog(bool toward_older, std::string* changed_id,
                       std::string* error);
  std::vector<std::string> SurfaceIdsUnder(const std::string& id) const;
  bool IsSurfaceLayered(const std::string& id) const;
  std::vector<RuntimeTag> MessageScriptBlocks(const std::string& id) const;
  bool links_enabled() const { return links_enabled_; }
  const std::string& current_message() const { return current_message_; }
  void DeleteSurfaceTree(const std::string& id);
  void RenameSurfaceTree(const std::string& id, const std::string& to);
  void Clear();

 private:
  struct TextStyle {
    std::string face;
    std::string ruby_face;
    double left = 50;
    double top = 50;
    double width = 700;
    double height = 500;
    double entire_alpha = 255;
    double entire_anchor_x = 0;
    double entire_anchor_y = 0;
    double entire_rotate = 0;
    double alpha = 255;
    double rotate = 0;
    double size = 24;
    uint32_t shadow = 0;
    uint32_t outline = 0;
    uint32_t ruby_size = 12;
    uint32_t ruby_shadow = 0;
    uint32_t ruby_outline = 0;
    double entire_x_scale = 100;
    double entire_y_scale = 100;
    double x_scale = 100;
    double y_scale = 100;
    double space_top = 0;
    double space_middle = 0;
    double space_bottom = 0;
    double kerning = 0;
    double ruby_kerning = 0;
    int32_t overflow = 0;
    uint32_t color = 0xff000000u;
    uint32_t shadow_color = 0xff000000u;
    uint32_t outline_color = 0xff000000u;
    bool anchor_center = true;
    bool visible = true;
    bool vertical = false;
    bool hung = true;
    std::string layer_mode = "normal";
    std::string align = "left";
    bool bold = false;
    bool italic = false;
    bool underline = false;
    bool strikeout = false;
  };

  enum class TweenProperty {
    kLeft,
    kTop,
    kAlpha,
    kScaleX,
    kScaleY,
    kRotate,
  };

  enum class TweenPresetKind : size_t {
    kIn,
    kOut,
    kShow,
    kHide,
    kBacklogDownIn,
    kBacklogDownOut,
    kBacklogUpIn,
    kBacklogUpOut,
    kCount,
  };

  struct TweenInfo {
    TweenProperty property = TweenProperty::kLeft;
    bool entire = false;
    std::string easing;
    double difference = 0;
    uint64_t duration_ms = 0;
    uint64_t delay_ms = 0;
    bool random_delay = false;
    bool outgoing = false;
  };

  struct VisualState {
    double left = 0;
    double top = 0;
    double alpha = 1;
    double scale_x = 1;
    double scale_y = 1;
    double rotation = 0;
  };

  struct GlyphRaster {
    std::shared_ptr<RgbaImage> image;
    double left = 0;
    double top = 0;
  };

  // Native CTextLayer lays text out as COneBlock objects rather than as a
  // stream of unrelated glyphs.  Word-parts, kinsoku flags, and the
  // `entire*` scenario tweens all operate at this boundary.
  struct RasterBlock {
    std::vector<GlyphRaster> glyphs;
    double width = 0;
    double layout_left = 0;
    double layout_baseline = 0;
    double layout_top = 0;
    double layout_height = 0;
    double alignment_shift = 0;
    uint32_t character_count = 0;
    uint8_t flags = 0;
    bool active_line = true;
    double line_origin_x = 0;
    double line_origin_y = 0;
    double line_rotation = 0;
  };

  struct GlyphState {
    uint64_t id = 0;
    uint64_t block_id = 0;
    GlyphRaster raster;
    // BeginColorLink creates a second glyph surface with the requested text,
    // shadow, and outline colors. It is composited over the ordinary glyph
    // by CLinkableOneChar::BeginEmphasis.
    GlyphRaster emphasis_raster;
    VisualState visual;
    uint64_t link_id = 0;
    bool retiring = false;
  };

  struct BlockState {
    uint64_t id = 0;
    // Native COneBlock retains the CFontProperty that created it.  In
    // particular, changing font left/top only affects subsequently-created
    // blocks; text already on screen must not jump to the new origin.
    double stage_left = 0;
    double stage_top = 0;
    double origin_x = 0;
    double origin_y = 0;
    double line_origin_x = 0;
    double line_origin_y = 0;
    double line_rotation = 0;
    double layout_left = 0;
    double layout_baseline = 0;
    double layout_top = 0;
    double layout_height = 0;
    double layout_width = 0;
    double alignment_shift = 0;
    uint32_t character_count = 0;
    uint8_t flags = 0;
    VisualState visual;
    bool retiring = false;
  };

  struct ActiveTween {
    bool entire = false;
    uint64_t target_id = 0;
    TweenProperty property = TweenProperty::kLeft;
    double from = 0;
    double to = 0;
    uint64_t start_ms = 0;
    uint64_t duration_ms = 0;
    std::string easing;
  };

  struct LinkState {
    uint64_t id = 0;
    RuntimeTag event;
    bool color_link = false;
    uint32_t color = 0;
    uint32_t shadow_color = 0;
    uint32_t outline_color = 0;
    uint32_t hover_count = 0;
    double emphasis_alpha = 0;
    int emphasis_direction = 1;
  };

  struct MessageState {
    ArtemisMessageSurface surface;
    // CStage stores every CLinkableTextLayer independently from whether its
    // CArtemisLayer wrapper is currently installed in the display tree.
    // chgmsg layered=1/-0 toggles that wrapper without deleting text state.
    bool layered = false;
    TextStyle style;
    std::vector<TextStyle> font_stack;
    double cursor_x = 0;
    double cursor_y = 0;
    double current_width = 0;
    double current_height = 0;
    std::unordered_set<uint32_t> word_parts;
    bool word_parts_configured = false;
    std::unordered_set<uint32_t> prohibit_head;
    std::unordered_set<uint32_t> prohibit_foot;
    std::unordered_map<uint32_t, uint32_t> indent_pairs;
    int indent_range = 0;
    bool indent_logical_range = false;
    bool indent_nest = false;
    std::vector<uint32_t> active_indent_closers;
    std::vector<double> active_indent_offsets;
    uint32_t line_character_count = 0;
    uint32_t logical_character_count = 0;
    uint32_t line_block_count = 0;
    std::vector<uint64_t> current_line_block_ids;
    uint64_t next_visual_id = 1;
    std::vector<GlyphState> glyphs;
    std::vector<BlockState> blocks;
    std::vector<ActiveTween> tweens;
    std::vector<LinkState> links;
    uint64_t active_link_id = 0;
    bool ruby_active = false;
    std::string ruby_base;
    std::string ruby_text;
    // CTextLayer keeps a last-assigned visual ID. AssignTween(..., true),
    // used by @/wait/stop, only visits glyphs appended after that marker.
    std::vector<uint64_t> pending_glyph_ids;
    std::vector<uint64_t> pending_block_ids;
    std::array<std::vector<TweenInfo>,
               static_cast<size_t>(TweenPresetKind::kCount)> presets;
    std::vector<RuntimeTag> script_blocks;
  };

  struct BacklogPage {
    std::vector<TextStyle> font_properties;
    std::vector<RuntimeTag> script_blocks;
    std::array<std::vector<TweenInfo>,
               static_cast<size_t>(TweenPresetKind::kCount)> presets;
    std::string annotation;
    float left = 0;
    float top = 0;
    float right = 0;
    float bottom = 0;
    double offset = 0;
    double height = 0;
  };

  class FontBackend;

  static std::string Lower(std::string value);
  static const Value* Attribute(const RuntimeTag& tag, const char* name);
  static std::string StringAttribute(const RuntimeTag& tag, const char* name,
                                     const std::string& fallback = {});
  static double NumberAttribute(const RuntimeTag& tag, const char* name,
                                double fallback = 0);
  static uint32_t ParseColor(const std::string& value, uint32_t fallback);
  static double Ease(double progress, const std::string& easing);
  static bool IsDescendant(const std::string& candidate,
                           const std::string& parent);
  static std::optional<TweenPresetKind> ParsePresetKind(
      const std::string& type);
  static double GetProperty(const VisualState& state, TweenProperty property);
  static void SetProperty(VisualState* state, TweenProperty property,
                          double value);
  static std::string SerializeScriptBlock(const RuntimeTag& tag);
  static std::string SerializeFontProperty(const TextStyle& style);
  static RuntimeTag SaveFontProperty(const TextStyle& style);
  static RuntimeTag SaveTweenInfo(const TweenInfo& tween,
                                  const char* type);
  static bool LoadTweenInfo(const RuntimeTag& tag, TweenInfo* output);

  MessageState& CurrentMessage();
  MessageState& GetMessage(const std::string& id);
  void ApplyStyle(TextStyle* style, const RuntimeTag& tag);
  void EnsureSurface(MessageState* message, bool preserve);
  void ClearMessage(MessageState* message);
  void UpdateBlockOrigins(MessageState* message);
  void RebuildSurface(MessageState* message);
  void ApplyPreset(MessageState* message, TweenPresetKind kind,
                   const std::vector<uint64_t>& glyph_ids,
                   const std::vector<uint64_t>& block_ids);
  void FinishTweens(MessageState* message);
  void TriggerIncoming(MessageState* message);
  void ApplyWholeLayerPreset(MessageState* message, TweenPresetKind kind);
  void RemoveRetiredVisuals(MessageState* message);
  void RecordScriptBlock(MessageState* message, const RuntimeTag& tag);
  void AddBacklogPage(const MessageState& message,
                      const VariableStore* variables);
  bool BuildBacklogLayer(size_t page, std::string* changed_id,
                         std::string* error);
  bool BuildBacklogViewport(std::string* changed_id, std::string* error);
  bool PrintRuby(MessageState* message, const std::string& base,
                 const std::string& ruby, std::string* error);
  static std::vector<TextStyle> ActiveFontProperties(
      const MessageState& message);
  bool Print(MessageState* message, const std::string& text,
             std::string* error);

  storage::ArtemisVfs* vfs_ = nullptr;
  std::unique_ptr<FontBackend> fonts_;
  TextStyle default_style_;
  std::unordered_map<std::string, MessageState> messages_;
  // All three native Artemis builds construct the selected message-layer
  // string empty.  The first chgmsg therefore pushes an empty sentinel; the
  // matching final /chgmsg restores it and makes s.current_message_layer an
  // empty string again.
  std::string current_message_;
  std::vector<std::string> message_stack_;
  std::deque<BacklogPage> backlog_;
  bool backlog_include_font_ = true;
  bool backlog_allowed_ = false;
  bool write_backlog_ = true;
  std::string backlog_layer_id_;
  bool backlog_bound_ = false;
  int64_t backlog_displayed_page_min_ = -1;
  int64_t backlog_displayed_page_max_ = -1;
  int64_t backlog_current_page_ = -1;
  double backlog_scroll_max_ = 0;
  double backlog_scroll_top_ = 0;
  double backlog_view_height_ = 0;
  double backlog_margin_top_ = 0;
  double backlog_margin_middle_ = 0;
  double backlog_margin_bottom_ = 0;
  std::optional<TweenPresetKind> backlog_incoming_preset_;
  std::unordered_set<std::string> backlog_transition_messages_;
  uint64_t next_backlog_transition_id_ = 1;
  bool links_enabled_ = true;
  uint64_t next_link_id_ = 1;
  uint64_t tween_clock_ms_ = 0;
  std::mt19937 random_{0x41525445u};
};

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_TEXT_RENDERER_H_
