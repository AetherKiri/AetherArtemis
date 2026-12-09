#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_EMOTE_BRIDGE_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_EMOTE_BRIDGE_H_

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace aetherinternal::artemis::runtime {

struct ArtemisEmoteValue {
  enum class Type { kNull, kNumber, kBoolean, kString };

  Type type = Type::kNull;
  double number = 0;
  bool boolean = false;
  std::string string;

  static ArtemisEmoteValue Number(double value) {
    ArtemisEmoteValue result;
    result.type = Type::kNumber;
    result.number = value;
    return result;
  }
  static ArtemisEmoteValue Boolean(bool value) {
    ArtemisEmoteValue result;
    result.type = Type::kBoolean;
    result.boolean = value;
    return result;
  }
  static ArtemisEmoteValue String(std::string value) {
    ArtemisEmoteValue result;
    result.type = Type::kString;
    result.string = std::move(value);
    return result;
  }
};

struct ArtemisEmoteCreateOptions {
  std::vector<std::string> files;
  std::vector<std::vector<uint8_t>> object_images;
  uint32_t width = 0;
  uint32_t height = 0;
  bool automatic_progress = true;
  bool kiri_color_layout = false;
  // The Kiri MotionPlayer, CatSystem2, and Siglus adapters place models with
  // the MotionPlayer/D3D camera, whose origin is the top-left corner of the
  // authored canvas and whose unit is one canvas pixel. Artemis' native engine
  // instead renders E-mote surfaces through the official SDK stage camera;
  // installing the pixel-exact matrices there shifts every model by half its
  // authored canvas and clips the character. Artemis' runtime opts into the
  // SDK camera so every other adapter keeps its existing placement.
  bool sdk_stage_camera = false;
};

// Live2D model3 resources are read from Artemis' VFS and handed to the
// existing Cubism/Godot renderer as an in-memory directory. Keeping the
// logical names alongside bytes preserves relative FileReferences paths while
// avoiding a second temporary extraction tree for every character swap.
struct ArtemisLive2dAsset {
  std::string path;
  std::vector<uint8_t> bytes;
};

struct ArtemisLive2dCreateOptions {
  std::string model_file;
  std::string texture_suffix;
  std::vector<ArtemisLive2dAsset> assets;
  uint32_t width = 0;
  uint32_t height = 0;
  bool automatic_progress = true;
};

struct ArtemisEmoteFrameMetadata {
  bool alpha_bounds_known = false;
  bool alpha_opaque = false;
  bool alpha_premultiplied = false;
  // Logical SDK surface represented by a cropped frame. This can be larger
  // than the host Artemis stage (for example a 2x character canvas presented
  // through a 0.5 layer transform), so it must not be inferred from the
  // application output size.
  uint32_t canvas_width = 0;
  uint32_t canvas_height = 0;
  uint32_t frame_left = 0;
  uint32_t frame_top = 0;
  uint32_t frame_width = 0;
  uint32_t frame_height = 0;
  // Physical pixels in the shared GPU texture. They may be smaller than the
  // logical crop when Artemis scales a large authored E-mote canvas down on
  // the final stage. Keeping the two coordinate systems separate lets the
  // SDK rasterize at the displayed resolution without changing placement.
  uint32_t texture_width = 0;
  uint32_t texture_height = 0;
  uint32_t alpha_left = 0;
  uint32_t alpha_top = 0;
  uint32_t alpha_right = 0;
  uint32_t alpha_bottom = 0;
};

// A native SDK frame that remains resident in the host GPU. `lifetime` owns
// both the platform image and the imported host texture until the renderer
// replaces the frame.
struct ArtemisEmoteGpuFrame {
  uint64_t texture = 0;
  std::shared_ptr<void> lifetime;
  ArtemisEmoteFrameMetadata metadata;
  bool flipped_y = false;

  bool valid() const {
    return texture != 0 && lifetime != nullptr &&
           metadata.frame_width != 0 && metadata.frame_height != 0;
  }
};

// Last-call CPU timings for the official SDK compatibility path.  The
// asynchronous GPU duration is measured separately by ArtemisRuntime from
// submission through completed readback.
struct ArtemisEmotePerformanceStats {
  double progress_ms = 0.0;
  double setup_ms = 0.0;
  double sdk_draw_ms = 0.0;
  double read_pixels_ms = 0.0;
  double fence_ms = 0.0;
  double flush_ms = 0.0;
  double read_pixels_submit_ms = 0.0;
  double readback_wait_ms = 0.0;
  double readback_copy_ms = 0.0;
  uint32_t render_width = 0;
  uint32_t render_height = 0;
};

class ArtemisEmotePlayerBridge {
 public:
  virtual ~ArtemisEmotePlayerBridge() = default;

  virtual std::unique_ptr<ArtemisEmotePlayerBridge> Clone(
      std::string* error) const = 0;
  virtual bool AssignState(const ArtemisEmotePlayerBridge& source,
                           std::string* error) = 0;
  virtual bool Progress(double milliseconds, std::string* error) = 0;
  virtual bool BeginRender(uint32_t stage_width, uint32_t stage_height,
                           uint32_t frame_left, uint32_t frame_top,
                           uint32_t frame_width, uint32_t frame_height,
                           uint32_t target_width, uint32_t target_height,
                           std::string* error) = 0;
  virtual bool FinishRender(std::vector<uint8_t>* rgba,
                            ArtemisEmoteFrameMetadata* metadata,
                            std::string* error) = 0;
  virtual bool RequestReadback(std::string* error) = 0;
  virtual bool PollReadback(std::vector<uint8_t>* rgba,
                            ArtemisEmoteFrameMetadata* metadata,
                            bool* ready, std::string* error) = 0;
  virtual bool HasPendingReadback() const = 0;
  virtual bool SupportsGpuOutput() const { return false; }
  virtual void SetGpuOutputEnabled(bool enabled) { (void)enabled; }
  virtual bool FinishGpuSubmissionBatch(std::string* error) {
    if (error != nullptr) error->clear();
    return true;
  }
  virtual bool FinishGpuRender(ArtemisEmoteGpuFrame* frame, bool* ready,
                               bool wait, std::string* error) {
    (void)frame;
    (void)wait;
    if (ready != nullptr) *ready = false;
    if (error != nullptr) *error = "native GPU E-mote output is unavailable";
    return false;
  }
  virtual ArtemisEmotePerformanceStats PerformanceStats() const = 0;
  virtual void DiscardPendingFrames() = 0;
  virtual bool Render(uint32_t stage_width, uint32_t stage_height,
                      uint32_t frame_left, uint32_t frame_top,
                      uint32_t frame_width, uint32_t frame_height,
                      uint32_t target_width, uint32_t target_height,
                      std::vector<uint8_t>* rgba,
                      ArtemisEmoteFrameMetadata* metadata,
                      std::string* error) = 0;
  virtual bool Invoke(const std::string& method,
                      const std::vector<ArtemisEmoteValue>& arguments,
                      std::vector<ArtemisEmoteValue>* results,
                      std::string* error) = 0;
};

#if defined(AETHERARTEMIS_EMOTE_BRIDGE)
std::unique_ptr<ArtemisEmotePlayerBridge> CreateArtemisEmotePlayerBridge(
    const ArtemisEmoteCreateOptions& options, std::string* error);
#endif

#if defined(AETHERARTEMIS_LIVE2D)
std::unique_ptr<ArtemisEmotePlayerBridge> CreateArtemisLive2dPlayerBridge(
    const ArtemisLive2dCreateOptions& options, std::string* error);
#endif

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_EMOTE_BRIDGE_H_
