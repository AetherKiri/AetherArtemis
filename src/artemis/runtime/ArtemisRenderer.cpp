#include "ArtemisRenderer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <utility>

#include <png.h>

#if defined(__APPLE__)
#include <dispatch/dispatch.h>
#endif

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace aetherinternal::artemis::runtime {
namespace {

std::atomic<ArtemisFragmentShaderExecutor*> g_fragment_shader_executor{
    nullptr};

std::string NormalizePath(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  while (path.rfind("./", 0) == 0) path.erase(0, 2);
  return path;
}

std::string Lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

uint8_t ClampByte(double value) {
  if (value <= 0.0) return 0;
  if (value >= 255.0) return 255;
  return static_cast<uint8_t>(value + 0.5);
}

uint8_t UnpremultiplyChannel(uint8_t value, uint8_t alpha) {
  if (alpha == 0u) return 0u;
  if (alpha == 255u) return value;
  return static_cast<uint8_t>(std::min<unsigned>(
      255u, (static_cast<unsigned>(value) * 255u + alpha / 2u) / alpha));
}

void ConvertToStraightAlpha(RgbaImage* image) {
  if (image == nullptr || !image->valid() || !image->alpha_premultiplied) {
    return;
  }
  for (size_t offset = 0; offset < image->pixels.size(); offset += 4u) {
    const uint8_t alpha = image->pixels[offset + 3u];
    image->pixels[offset] =
        UnpremultiplyChannel(image->pixels[offset], alpha);
    image->pixels[offset + 1u] =
        UnpremultiplyChannel(image->pixels[offset + 1u], alpha);
    image->pixels[offset + 2u] =
        UnpremultiplyChannel(image->pixels[offset + 2u], alpha);
  }
  image->alpha_premultiplied = false;
}

// Blend premultiplied SDK output into the renderer's straight-alpha target.
// The overwhelmingly common opaque-backdrop case contains no division.
inline void BlendPremultipliedNormalPixel(
    uint8_t* destination, uint8_t red, uint8_t green, uint8_t blue,
    uint8_t alpha, double opacity = 1.0) {
  if (destination == nullptr || alpha == 0u || opacity <= 0.0) return;
  opacity = std::clamp(opacity, 0.0, 1.0);

  if (opacity >= 1.0) {
    if (alpha == 255u) {
      destination[0] = red;
      destination[1] = green;
      destination[2] = blue;
      destination[3] = 255u;
      return;
    }
    if (destination[3] == 255u) {
      const unsigned inverse_alpha = 255u - alpha;
      destination[0] = static_cast<uint8_t>(std::min<unsigned>(
          255u, static_cast<unsigned>(red) +
                    (static_cast<unsigned>(destination[0]) * inverse_alpha +
                     127u) /
                        255u));
      destination[1] = static_cast<uint8_t>(std::min<unsigned>(
          255u, static_cast<unsigned>(green) +
                    (static_cast<unsigned>(destination[1]) * inverse_alpha +
                     127u) /
                        255u));
      destination[2] = static_cast<uint8_t>(std::min<unsigned>(
          255u, static_cast<unsigned>(blue) +
                    (static_cast<unsigned>(destination[2]) * inverse_alpha +
                     127u) /
                        255u));
      return;
    }
    if (destination[3] == 0u) {
      destination[0] = UnpremultiplyChannel(red, alpha);
      destination[1] = UnpremultiplyChannel(green, alpha);
      destination[2] = UnpremultiplyChannel(blue, alpha);
      destination[3] = alpha;
      return;
    }
  }

  const double source_alpha = static_cast<double>(alpha) / 255.0 * opacity;
  const double destination_alpha =
      static_cast<double>(destination[3]) / 255.0;
  const double inverse_source = 1.0 - source_alpha;
  const double output_alpha =
      source_alpha + destination_alpha * inverse_source;
  if (output_alpha <= 0.0) return;
  destination[0] = ClampByte(
      (static_cast<double>(red) * opacity +
       destination[0] * destination_alpha * inverse_source) /
      output_alpha);
  destination[1] = ClampByte(
      (static_cast<double>(green) * opacity +
       destination[1] * destination_alpha * inverse_source) /
      output_alpha);
  destination[2] = ClampByte(
      (static_cast<double>(blue) * opacity +
       destination[2] * destination_alpha * inverse_source) /
      output_alpha);
  destination[3] = ClampByte(255.0 * output_alpha);
}

template <typename RowFunction>
void ParallelForLargeRowRange(int begin_y, int end_y, int width,
                              RowFunction&& function) {
  const int row_count = std::max(0, end_y - begin_y);
  const uint64_t pixel_count =
      static_cast<uint64_t>(row_count) * static_cast<uint64_t>(std::max(0, width));
  if (row_count < 128 || pixel_count < 256u * 1024u) {
    for (int y = begin_y; y < end_y; ++y) function(y);
    return;
  }

  const unsigned hardware = std::thread::hardware_concurrency();
  unsigned worker_count = std::min<unsigned>(
      8u, hardware == 0u ? 2u : hardware);
  worker_count = std::min<unsigned>(
      worker_count, static_cast<unsigned>(row_count / 64));
  if (worker_count <= 1u) {
    for (int y = begin_y; y < end_y; ++y) function(y);
    return;
  }

  const auto run_worker = [&](unsigned worker) {
    const int worker_begin = begin_y + static_cast<int>(
        static_cast<int64_t>(row_count) * worker / worker_count);
    const int worker_end = begin_y + static_cast<int>(
        static_cast<int64_t>(row_count) * (worker + 1u) / worker_count);
    for (int y = worker_begin; y < worker_end; ++y) function(y);
  };
#if defined(__APPLE__)
  // CompositeLayer runs once per large layer and frame. Creating and joining
  // fresh std::threads here made E-mote animation noticeably stutter on both
  // macOS and iOS. libdispatch keeps the workers alive between calls.
  struct DispatchContext {
    const decltype(run_worker)* run;
  } context{&run_worker};
  dispatch_apply_f(
      worker_count,
      dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 0), &context,
      [](void* opaque, size_t worker) {
        const auto* context = static_cast<const DispatchContext*>(opaque);
        (*context->run)(static_cast<unsigned>(worker));
      });
#else
  std::vector<std::thread> workers;
  workers.reserve(worker_count - 1u);
  for (unsigned worker = 1; worker < worker_count; ++worker) {
    workers.emplace_back(run_worker, worker);
  }
  run_worker(0);
  for (auto& worker : workers) worker.join();
#endif
}

bool IsDescendant(const std::string& candidate, const std::string& parent) {
  return candidate == parent ||
         (candidate.size() > parent.size() &&
          candidate.compare(0, parent.size(), parent) == 0 &&
          candidate[parent.size()] == '.');
}

std::string ParentId(const std::string& id) {
  const size_t separator = id.rfind('.');
  return separator == std::string::npos ? std::string() : id.substr(0, separator);
}

bool ParseFourNumbers(const std::string& source,
                      std::array<double, 4>* output) {
  if (output == nullptr) return false;
  size_t begin = 0;
  for (size_t index = 0; index < output->size(); ++index) {
    const size_t end = source.find(',', begin);
    if (index + 1u != output->size() && end == std::string::npos) return false;
    if (index + 1u == output->size() && end != std::string::npos) return false;
    const std::string field = source.substr(
        begin, end == std::string::npos ? std::string::npos : end - begin);
    char* parse_end = nullptr;
    (*output)[index] = std::strtod(field.c_str(), &parse_end);
    if (parse_end == field.c_str()) (*output)[index] = 0;
    begin = end == std::string::npos ? source.size() : end + 1u;
  }
  return true;
}

}  // namespace

ArtemisRenderer::ArtemisRenderer(storage::ArtemisVfs* vfs)
    : vfs_(vfs), text_renderer_(std::make_unique<ArtemisTextRenderer>(vfs)) {
  Resize(width_, height_);
}

ArtemisRenderer::~ArtemisRenderer() {
  StopSurfaceWorkers();
}

void ArtemisRenderer::SetDefaultFragmentShaderExecutor(
    ArtemisFragmentShaderExecutor* executor) {
  g_fragment_shader_executor.store(executor, std::memory_order_release);
}

void ArtemisRenderer::MarkFrameDirty(bool invalidate_gpu_plan) {
  dirty_ = true;
  dirty_region_ = DirtyRegion{};
  dirty_region_valid_ = false;
  if (invalidate_gpu_plan) gpu_plan_structure_dirty_ = true;
}

bool ArtemisRenderer::ImageContentBounds(const Layer& layer,
                                         const RgbaImage& image,
                                         DirtyRegion* bounds) const {
  if (bounds == nullptr || !image.valid() || !layer.visible ||
      layer.alpha == 0u) {
    return false;
  }
  Matrix world;
  double inherited_alpha = 1.0;
  bool inherited_visible = true;
  if (!ImageWorldTransform(layer, &world, &inherited_alpha,
                           &inherited_visible) ||
      !inherited_visible || inherited_alpha <= 0.0) {
    return false;
  }

  const double image_origin_x = static_cast<double>(image.origin_x);
  const double image_origin_y = static_cast<double>(image.origin_y);
  const uint32_t canvas_width =
      image.canvas_width != 0u ? image.canvas_width : image.width;
  const uint32_t canvas_height =
      image.canvas_height != 0u ? image.canvas_height : image.height;
  const double source_left = layer.has_clip ? layer.clip_left : 0.0;
  const double source_top = layer.has_clip ? layer.clip_top : 0.0;
  const double visible_width =
      layer.has_clip ? layer.clip_width : static_cast<double>(canvas_width);
  const double visible_height =
      layer.has_clip ? layer.clip_height : static_cast<double>(canvas_height);
  if (visible_width <= 0.0 || visible_height <= 0.0) return false;

  const double available_left = std::max(source_left, image_origin_x);
  const double available_top = std::max(source_top, image_origin_y);
  const double available_right = std::min(
      source_left + visible_width,
      image_origin_x + static_cast<double>(image.width));
  const double available_bottom = std::min(
      source_top + visible_height,
      image_origin_y + static_cast<double>(image.height));
  if (available_right <= available_left ||
      available_bottom <= available_top) {
    return false;
  }

  double content_left = available_left - source_left;
  double content_top = available_top - source_top;
  double content_right = available_right - source_left;
  double content_bottom = available_bottom - source_top;
  // A fragment shader can create visible pixels from a transparent source,
  // so alpha bounds are only safe for the ordinary E-mote surface path.
  if (layer.shader.empty() && image.alpha_bounds_known) {
    if (image.alpha_right <= image.alpha_left ||
        image.alpha_bottom <= image.alpha_top) {
      return false;
    }
    content_left = std::max(
        content_left,
        image_origin_x + static_cast<double>(image.alpha_left) - source_left);
    content_top = std::max(
        content_top,
        image_origin_y + static_cast<double>(image.alpha_top) - source_top);
    content_right = std::min(
        content_right,
        image_origin_x + static_cast<double>(image.alpha_right) - source_left);
    content_bottom = std::min(
        content_bottom,
        image_origin_y + static_cast<double>(image.alpha_bottom) - source_top);
    if (content_right <= content_left || content_bottom <= content_top) {
      return false;
    }
  }

  const std::array<std::pair<double, double>, 4> corners = {{
      {content_left, content_top},
      {content_right, content_top},
      {content_left, content_bottom},
      {content_right, content_bottom},
  }};
  double minimum_x = std::numeric_limits<double>::max();
  double minimum_y = std::numeric_limits<double>::max();
  double maximum_x = std::numeric_limits<double>::lowest();
  double maximum_y = std::numeric_limits<double>::lowest();
  for (const auto& corner : corners) {
    const auto point = TransformPoint(world, corner.first, corner.second);
    minimum_x = std::min(minimum_x, point.first);
    minimum_y = std::min(minimum_y, point.second);
    maximum_x = std::max(maximum_x, point.first);
    maximum_y = std::max(maximum_y, point.second);
  }

  // Retain a two-pixel safety border for transformed sampling and shader
  // implementations that read immediate neighbours.
  bounds->left = std::max(0, static_cast<int>(std::floor(minimum_x)) - 2);
  bounds->top = std::max(0, static_cast<int>(std::floor(minimum_y)) - 2);
  bounds->right = std::min(
      static_cast<int>(width_), static_cast<int>(std::ceil(maximum_x)) + 2);
  bounds->bottom = std::min(
      static_cast<int>(height_), static_cast<int>(std::ceil(maximum_y)) + 2);
  return bounds->valid();
}

void ArtemisRenderer::MarkEmoteFrameDirty(const Layer& layer) {
  DirtyRegion changed;
  bool has_changed_region = false;
  const auto previous = emote_bounds_.find(layer.id);
  if (previous != emote_bounds_.end() && previous->second.valid()) {
    changed = previous->second;
    has_changed_region = true;
  }

  DirtyRegion current;
  if (layer.image != nullptr &&
      ImageContentBounds(layer, *layer.image, &current)) {
    if (has_changed_region) {
      changed.left = std::min(changed.left, current.left);
      changed.top = std::min(changed.top, current.top);
      changed.right = std::max(changed.right, current.right);
      changed.bottom = std::max(changed.bottom, current.bottom);
    } else {
      changed = current;
      has_changed_region = true;
    }
    emote_bounds_[layer.id] = current;
  } else {
    emote_bounds_.erase(layer.id);
  }

  if (!has_changed_region || (dirty_ && !dirty_region_valid_)) {
    MarkFrameDirty();
    return;
  }
  if (dirty_region_valid_) {
    dirty_region_.left = std::min(dirty_region_.left, changed.left);
    dirty_region_.top = std::min(dirty_region_.top, changed.top);
    dirty_region_.right = std::max(dirty_region_.right, changed.right);
    dirty_region_.bottom = std::max(dirty_region_.bottom, changed.bottom);
  } else {
    dirty_region_ = changed;
    dirty_region_valid_ = true;
  }
  dirty_ = true;
}

void ArtemisRenderer::RefreshEmoteBounds() {
  emote_bounds_.clear();
  for (const auto& item : layers_) {
    const Layer& layer = item.second;
    if (layer.source != "__artemis_emote__" || layer.image == nullptr) {
      continue;
    }
    DirtyRegion bounds;
    if (ImageContentBounds(layer, *layer.image, &bounds)) {
      emote_bounds_.emplace(layer.id, bounds);
    }
  }
}

const std::string* ArtemisRenderer::FindShaderSource(
    const std::string& id) const {
  const auto found = shaders_.find(id);
  return found == shaders_.end() ? nullptr : &found->second;
}

void ArtemisRenderer::Resize(uint32_t width, uint32_t height) {
  if (width == 0 || height == 0 ||
      static_cast<uint64_t>(width) * height * 4u >
          std::numeric_limits<size_t>::max()) {
    return;
  }
  width_ = width;
  height_ = height;
  surface_barrier_stage_active_ = false;
  surface_barrier_visible_frame_.clear();
  surface_barrier_visible_serial_ = 0;
  frame_.assign(static_cast<size_t>(width_) * height_ * 4u, 0);
  presented_frame_.assign(frame_.size(), 0);
  host_presented_frame_.assign(frame_.size(), 0);
  host_presented_serial_ = 0;
  intermediate_cache_.clear();
  intermediate_cache_bytes_ = 0;
  gpu_plan_cache_ = ArtemisGpuCompositionPlan{};
  gpu_plan_cache_revision_ = 0;
  transition_ = StageTransition{};
  transition_completion_pending_ = false;
  if (native_dialog_.active) RebuildNativeDialog();
  MarkFrameDirty();
  Composite();
  presented_frame_ = frame_;
  host_presented_frame_ = frame_;
  host_presented_serial_ = frame_serial_;
}

void ArtemisRenderer::CaptureHostPresentedFrame() {
  if (surface_barrier_stage_active_) return;
  host_presented_frame_ = frame_;
  host_presented_serial_ = frame_serial_;
}

const Value* ArtemisRenderer::Attribute(const RuntimeTag& tag,
                                        const char* name) {
  const auto found = tag.attributes.find(name);
  return found != tag.attributes.end() ? &found->second : nullptr;
}

std::string ArtemisRenderer::StringAttribute(const RuntimeTag& tag,
                                              const char* name,
                                              const std::string& fallback) {
  const Value* value = Attribute(tag, name);
  return value != nullptr ? value->ToString() : fallback;
}

double ArtemisRenderer::NumberAttribute(const RuntimeTag& tag, const char* name,
                                        double fallback) {
  const Value* value = Attribute(tag, name);
  return value != nullptr ? value->ToNumber() : fallback;
}

uint32_t ArtemisRenderer::ParseColor(const std::string& source,
                                     uint32_t fallback) {
  std::string value = source;
  if (!value.empty() && value.front() == '#') value.erase(value.begin());
  if (value.size() > 2u && value[0] == '0' &&
      (value[1] == 'x' || value[1] == 'X')) {
    value.erase(0, 2);
  }
  if (value.size() != 6u && value.size() != 8u) return fallback;
  char* end = nullptr;
  const unsigned long parsed = std::strtoul(value.c_str(), &end, 16);
  if (end == value.c_str() || *end != '\0') return fallback;
  if (value.size() == 6u) return 0xff000000u | static_cast<uint32_t>(parsed);
  return static_cast<uint32_t>(parsed);
}

ArtemisRenderer::BlendMode ArtemisRenderer::ParseBlendMode(
    const std::string& source) {
  const std::string value = Lower(source);
  if (value == "add" || value == "addition") return BlendMode::kAdd;
  if (value == "multiply" || value == "mul") return BlendMode::kMultiply;
  if (value == "screen") return BlendMode::kScreen;
  return BlendMode::kNormal;
}

bool ArtemisRenderer::NaturalLess(const std::string& left,
                                  const std::string& right) {
  size_t a = 0;
  size_t b = 0;
  while (a < left.size() && b < right.size()) {
    if (std::isdigit(static_cast<unsigned char>(left[a])) &&
        std::isdigit(static_cast<unsigned char>(right[b]))) {
      size_t a_end = a;
      size_t b_end = b;
      while (a_end < left.size() && std::isdigit(static_cast<unsigned char>(left[a_end]))) ++a_end;
      while (b_end < right.size() && std::isdigit(static_cast<unsigned char>(right[b_end]))) ++b_end;
      const unsigned long long a_number = std::strtoull(left.substr(a, a_end - a).c_str(), nullptr, 10);
      const unsigned long long b_number = std::strtoull(right.substr(b, b_end - b).c_str(), nullptr, 10);
      if (a_number != b_number) return a_number < b_number;
      a = a_end;
      b = b_end;
      continue;
    }
    const unsigned char a_character = static_cast<unsigned char>(left[a]);
    const unsigned char b_character = static_cast<unsigned char>(right[b]);
    if (a_character != b_character) return a_character < b_character;
    ++a;
    ++b;
  }
  return left.size() < right.size();
}

bool ArtemisRenderer::NumberStringLess(const std::string& left,
                                       const std::string& right) {
  // CLayerSet stores every sibling set in a map using SLessNumberString.
  // libartemis.so, compatible, and compatible-v2 compare wholly numeric keys
  // through atoi and all other keys lexicographically.
  const auto is_number = [](const std::string& value) {
    return std::all_of(value.begin(), value.end(), [](unsigned char character) {
      return character == '-' || std::isdigit(character);
    });
  };
  if (is_number(left) && is_number(right)) {
    return std::atoi(left.c_str()) < std::atoi(right.c_str());
  }
  return left < right;
}

bool ArtemisRenderer::LayerStackLess(const Layer* left,
                                     const Layer* right) const {
  if (left == nullptr || right == nullptr || left == right) return false;
  size_t left_begin = 0;
  size_t right_begin = 0;
  while (true) {
    const size_t left_end = left->id.find('.', left_begin);
    const size_t right_end = right->id.find('.', right_begin);
    const std::string left_component = left->id.substr(
        left_begin, left_end == std::string::npos
                        ? std::string::npos
                        : left_end - left_begin);
    const std::string right_component = right->id.substr(
        right_begin, right_end == std::string::npos
                         ? std::string::npos
                         : right_end - right_begin);
    if (left_component != right_component) {
      if (NumberStringLess(left_component, right_component)) return true;
      if (NumberStringLess(right_component, left_component)) return false;
      // Native's map treats numerically equivalent spellings as one key. Our
      // flat compatibility tree can retain both, so make their order stable.
      return left_component < right_component;
    }
    if (left_end == std::string::npos || right_end == std::string::npos) {
      // CLayerSet displays its own surface before visiting its children.
      return left_end == std::string::npos && right_end != std::string::npos;
    }
    left_begin = left_end + 1u;
    right_begin = right_end + 1u;
  }
}

ArtemisRenderer::Matrix ArtemisRenderer::Multiply(const Matrix& left,
                                                   const Matrix& right) {
  Matrix result;
  result.a = left.a * right.a + left.c * right.b;
  result.b = left.b * right.a + left.d * right.b;
  result.c = left.a * right.c + left.c * right.d;
  result.d = left.b * right.c + left.d * right.d;
  result.tx = left.a * right.tx + left.c * right.ty + left.tx;
  result.ty = left.b * right.tx + left.d * right.ty + left.ty;
  return result;
}

ArtemisRenderer::Matrix ArtemisRenderer::LocalTransform(const Layer& layer) {
  const double radians = layer.rotation * 3.14159265358979323846 / 180.0;
  const double cosine = std::cos(radians);
  const double sine = std::sin(radians);
  const double scale_x = layer.scale_x / 100.0 * (layer.reverse_x ? -1.0 : 1.0);
  const double scale_y = layer.scale_y / 100.0 * (layer.reverse_y ? -1.0 : 1.0);
  Matrix result;
  result.a = cosine * scale_x;
  result.b = sine * scale_x;
  result.c = -sine * scale_y;
  result.d = cosine * scale_y;
  // Native CDisplayObject::ApplyPropertyToMatrix composes local properties as
  // T(left, top) * T(anchor) * R * S * T(-anchor).  This order is shared by
  // libartemis.so, libartemis-compatible.so, and libartemis-compatible-v2.so.
  // In particular, an anchor is a rotation/scale pivot and must not change the
  // unscaled, unrotated position of a layer.
  result.tx = layer.left + layer.anchor_x -
              result.a * layer.anchor_x - result.c * layer.anchor_y;
  result.ty = layer.top + layer.anchor_y -
              result.b * layer.anchor_x - result.d * layer.anchor_y;
  return result;
}

bool ArtemisRenderer::Invert(const Matrix& matrix, Matrix* inverse) {
  if (inverse == nullptr) return false;
  const double determinant = matrix.a * matrix.d - matrix.b * matrix.c;
  if (std::abs(determinant) < 1e-12) return false;
  inverse->a = matrix.d / determinant;
  inverse->b = -matrix.b / determinant;
  inverse->c = -matrix.c / determinant;
  inverse->d = matrix.a / determinant;
  inverse->tx = -(inverse->a * matrix.tx + inverse->c * matrix.ty);
  inverse->ty = -(inverse->b * matrix.tx + inverse->d * matrix.ty);
  return true;
}

std::pair<double, double> ArtemisRenderer::TransformPoint(
    const Matrix& matrix, double x, double y) {
  return {matrix.a * x + matrix.c * y + matrix.tx,
          matrix.b * x + matrix.d * y + matrix.ty};
}

bool ArtemisRenderer::MaskUsesAlpha(const RgbaImage& image) {
  if (!image.valid()) return true;
  for (size_t offset = 3u; offset < image.pixels.size(); offset += 4u) {
    if (image.pixels[offset] != 255u) return true;
  }
  // Artemis accepts JPEG files as masks even though JPEG has no alpha plane.
  // The native texture upload exposes their grayscale byte as mask alpha.
  return false;
}

double ArtemisRenderer::MaskAlpha(const RgbaImage& image, bool uses_alpha,
                                  uint32_t x, uint32_t y) {
  if (!image.valid() || x >= image.width || y >= image.height) return 0.0;
  const uint8_t* pixel = image.pixels.data() +
      (static_cast<size_t>(y) * image.width + x) * 4u;
  return static_cast<double>(uses_alpha ? pixel[3] : pixel[0]) / 255.0;
}

std::shared_ptr<RgbaImage> ArtemisRenderer::LoadSurface(
    const std::string& requested, std::string* resolved, std::string* error) {
  if (vfs_ == nullptr || requested.empty()) {
    if (error != nullptr) *error = "image path is empty";
    return nullptr;
  }
  std::string path;
  if (!ResolveSurfacePath(requested, &path)) {
    last_missing_surface_ = requested;
    if (error != nullptr) *error = "Artemis image was not found: " + requested;
    return nullptr;
  }
  const std::string key = Lower(path);
  const auto cached = surfaces_.find(key);
  if (cached != surfaces_.end()) {
    surface_history_.erase(
        std::remove(surface_history_.begin(), surface_history_.end(), key),
        surface_history_.end());
    if (resolved != nullptr) *resolved = path;
    return cached->second;
  }
  // CSurfaceManager::Load checks active and inactive maps first, then calls
  // Correction before decoding a cache miss.  Correction removes the oldest
  // zero-reference surfaces until the configured byte budget is met.
  CorrectSurfaceCache();
  std::vector<uint8_t> bytes;
  storage::PfError storage_error;
  if (!vfs_->ReadAll(path, &bytes, &storage_error)) {
    last_missing_surface_ = requested;
    if (error != nullptr) *error = storage_error.message;
    return nullptr;
  }
  auto image = std::make_shared<RgbaImage>();
  if (!ImageDecoder::Decode(bytes.data(), bytes.size(), path, image.get(), error)) {
    return nullptr;
  }
  cached_surface_bytes_ += image->pixels.size();
  surfaces_[key] = image;
  if (resolved != nullptr) *resolved = path;
  return image;
}

bool ArtemisRenderer::ResolveSurfacePath(const std::string& requested,
                                         std::string* resolved) const {
  if (vfs_ == nullptr || requested.empty()) return false;
  const std::string normalized = NormalizePath(requested);
  // CImageLoaders advertises every lowercase/uppercase native suffix.
  const std::array<std::string, 9> candidates = {
      normalized,          normalized + ".png", normalized + ".PNG",
      normalized + ".jpg", normalized + ".jpeg", normalized + ".JPG",
      normalized + ".JPEG", normalized + ".psd", normalized + ".PSD"};
  for (const std::string& candidate : candidates) {
    if (!vfs_->Exists(candidate)) continue;
    if (resolved != nullptr) *resolved = candidate;
    return true;
  }
  return false;
}

bool ArtemisRenderer::BindSurface(const std::string& file,
                                  bool asynchronous, std::string* error,
                                  bool high_priority) {
  if (error != nullptr) error->clear();
  std::string resolved;
  if (!ResolveSurfacePath(file, &resolved)) {
    if (error != nullptr) *error = "Artemis image was not found: " + file;
    return false;
  }
  const std::string key = Lower(resolved);
  const auto cached = surfaces_.find(key);
  if (!asynchronous || cached != surfaces_.end()) {
    std::shared_ptr<RgbaImage> image =
        cached != surfaces_.end() ? cached->second
                                  : LoadSurface(resolved, nullptr, error);
    if (image == nullptr) return false;
    SurfaceBinding& binding = surface_bindings_[key];
    binding.image = std::move(image);
    ++binding.count;
    return true;
  }

  auto [pending, inserted] =
      pending_surface_bindings_.try_emplace(key);
  ++pending->second.count;
  if (inserted) {
    pending->second.generation = ++async_surface_generation_;
    StartSurfaceWorkers();
    {
      std::lock_guard<std::mutex> guard(async_surface_mutex_);
      AsyncSurfaceTask task{
          resolved, key, pending->second.generation, high_priority};
      if (high_priority) {
        const auto first_background = std::find_if(
            async_surface_tasks_.begin(), async_surface_tasks_.end(),
            [](const AsyncSurfaceTask& queued) {
              return !queued.high_priority;
            });
        async_surface_tasks_.insert(first_background, std::move(task));
      } else {
        async_surface_tasks_.push_back(std::move(task));
      }
    }
    async_surface_ready_.notify_one();
  } else if (high_priority) {
    // Lua's proactive cache can leave hundreds of decoded surfaces ahead of
    // a scenario image. A native synchronous CommandLyc would load the
    // scenario image immediately, so promote an existing queued cache request
    // to the foreground FIFO instead of waiting behind unrelated prefetches.
    std::lock_guard<std::mutex> guard(async_surface_mutex_);
    const uint64_t pending_generation = pending->second.generation;
    const auto queued = std::find_if(
        async_surface_tasks_.begin(), async_surface_tasks_.end(),
        [&](const AsyncSurfaceTask& task) {
          return task.key == key &&
                 task.generation == pending_generation;
        });
    if (queued != async_surface_tasks_.end() && !queued->high_priority) {
      AsyncSurfaceTask task = std::move(*queued);
      async_surface_tasks_.erase(queued);
      task.high_priority = true;
      const auto first_background = std::find_if(
          async_surface_tasks_.begin(), async_surface_tasks_.end(),
          [](const AsyncSurfaceTask& candidate) {
            return !candidate.high_priority;
          });
      async_surface_tasks_.insert(first_background, std::move(task));
      async_surface_ready_.notify_one();
    }
  }
  return true;
}

void ArtemisRenderer::UnbindSurface(const std::string& file) {
  std::string resolved;
  if (!ResolveSurfacePath(file, &resolved)) resolved = NormalizePath(file);
  const std::string key = Lower(resolved);

  const auto pending = pending_surface_bindings_.find(key);
  if (pending != pending_surface_bindings_.end()) {
    if (--pending->second.count == 0) {
      const uint64_t generation = pending->second.generation;
      pending_surface_bindings_.erase(pending);
      std::lock_guard<std::mutex> guard(async_surface_mutex_);
      async_surface_tasks_.erase(
          std::remove_if(
              async_surface_tasks_.begin(), async_surface_tasks_.end(),
              [&](const AsyncSurfaceTask& task) {
                return task.key == key && task.generation == generation;
              }),
          async_surface_tasks_.end());
    }
    return;
  }

  const auto binding = surface_bindings_.find(key);
  if (binding == surface_bindings_.end()) return;
  if (binding->second.count > 1) {
    --binding->second.count;
  } else {
    surface_bindings_.erase(binding);
  }
  CorrectSurfaceCache();
}

void ArtemisRenderer::ClearSurfaceLoadQueue() {
  pending_surface_bindings_.clear();
  std::lock_guard<std::mutex> guard(async_surface_mutex_);
  async_surface_tasks_.clear();
  async_surface_results_.clear();
}

bool ArtemisRenderer::IsLoadingSurface(
    const std::optional<std::string>& file) const {
  if (!file.has_value()) return !pending_surface_bindings_.empty();
  std::string resolved;
  if (!ResolveSurfacePath(*file, &resolved)) resolved = NormalizePath(*file);
  return pending_surface_bindings_.find(Lower(resolved)) !=
         pending_surface_bindings_.end();
}

bool ArtemisRenderer::IsSurfaceCached(const std::string& file) const {
  std::string resolved;
  if (!ResolveSurfacePath(file, &resolved)) return false;
  return surfaces_.find(Lower(resolved)) != surfaces_.end();
}

void ArtemisRenderer::ProcessSurfaceLoadQueue() {
  std::deque<AsyncSurfaceResult> completed;
  {
    std::lock_guard<std::mutex> guard(async_surface_mutex_);
    completed.swap(async_surface_results_);
  }
  for (AsyncSurfaceResult& result : completed) {
    const auto pending = pending_surface_bindings_.find(result.key);
    if (pending == pending_surface_bindings_.end() ||
        pending->second.generation != result.generation) {
      continue;
    }
    const size_t count = pending->second.count;
    pending_surface_bindings_.erase(pending);
    if (result.image == nullptr) continue;

    CorrectSurfaceCache();
    const auto cached = surfaces_.find(result.key);
    std::shared_ptr<RgbaImage> image;
    if (cached != surfaces_.end()) {
      image = cached->second;
    } else {
      cached_surface_bytes_ += result.image->pixels.size();
      image = std::move(result.image);
      surfaces_[result.key] = image;
    }
    SurfaceBinding& binding = surface_bindings_[result.key];
    binding.image = std::move(image);
    binding.count += count;
  }
}

void ArtemisRenderer::StartSurfaceWorkers() {
  if (vfs_ == nullptr || !async_surface_workers_.empty()) return;
  async_surface_stopping_ = false;
  const unsigned hardware = std::thread::hardware_concurrency();
  const unsigned worker_count =
      std::clamp(hardware == 0u ? 2u : hardware, 1u, 4u);
  async_surface_workers_.reserve(worker_count);
  for (unsigned index = 0; index < worker_count; ++index) {
    async_surface_workers_.emplace_back(
        [this]() { SurfaceWorkerMain(); });
  }
}

void ArtemisRenderer::StopSurfaceWorkers() {
  {
    std::lock_guard<std::mutex> guard(async_surface_mutex_);
    async_surface_stopping_ = true;
    async_surface_tasks_.clear();
  }
  async_surface_ready_.notify_all();
  for (std::thread& worker : async_surface_workers_) {
    if (worker.joinable()) worker.join();
  }
  async_surface_workers_.clear();
  std::lock_guard<std::mutex> guard(async_surface_mutex_);
  async_surface_results_.clear();
}

void ArtemisRenderer::SurfaceWorkerMain() {
  while (true) {
    AsyncSurfaceTask task;
    {
      std::unique_lock<std::mutex> lock(async_surface_mutex_);
      async_surface_ready_.wait(lock, [&]() {
        return async_surface_stopping_ || !async_surface_tasks_.empty();
      });
      if (async_surface_stopping_) return;
      task = std::move(async_surface_tasks_.front());
      async_surface_tasks_.pop_front();
    }

    AsyncSurfaceResult result;
    result.key = task.key;
    result.generation = task.generation;
    std::vector<uint8_t> bytes;
    storage::PfError storage_error;
    if (vfs_ != nullptr &&
        vfs_->ReadAll(task.resolved, &bytes, &storage_error)) {
      auto image = std::make_shared<RgbaImage>();
      std::string decode_error;
      if (ImageDecoder::Decode(bytes.data(), bytes.size(), task.resolved,
                               image.get(), &decode_error)) {
        result.image = std::move(image);
      }
    }

    {
      std::lock_guard<std::mutex> guard(async_surface_mutex_);
      if (async_surface_stopping_) return;
      async_surface_results_.push_back(std::move(result));
    }
  }
}

void ArtemisRenderer::CorrectSurfaceCache() {
  if (cached_surface_bytes_ > kSurfaceCacheLimitBytes) {
    // A bindSurface handle is a logical reservation, not a reason to keep a
    // decoded image resident forever.  Artemis games use async bindings as a
    // large prefetch list while restoring a save; retaining every shared_ptr
    // defeats the byte budget and can grow into multiple gigabytes.  Keep the
    // binding counts so a later use can reload the image, while allowing the
    // ordinary cache/history pass below to reclaim its decoded pixels.  Active
    // layers and transitions own their own shared_ptrs and remain unaffected.
    for (auto& item : surface_bindings_) item.second.image.reset();
  }
  // std::shared_ptr count one means only the manager cache still owns the
  // surface.  This is the CPU renderer's equivalent of CSurfaceManager's
  // active reference-count map and inactive FIFO history.
  for (const auto& item : surfaces_) {
    if (item.second.use_count() == 1 &&
        std::find(surface_history_.begin(), surface_history_.end(),
                  item.first) == surface_history_.end()) {
      surface_history_.push_back(item.first);
    }
  }
  while (cached_surface_bytes_ > kSurfaceCacheLimitBytes &&
         !surface_history_.empty()) {
    const std::string key = std::move(surface_history_.front());
    surface_history_.pop_front();
    const auto found = surfaces_.find(key);
    if (found == surfaces_.end() || found->second.use_count() != 1) continue;
    cached_surface_bytes_ -= std::min<uint64_t>(
        cached_surface_bytes_, found->second->pixels.size());
    surfaces_.erase(found);
  }
}

void ArtemisRenderer::ApplyProperties(Layer* layer, const RuntimeTag& tag) {
  if (Attribute(tag, "left") != nullptr) layer->left = NumberAttribute(tag, "left");
  if (Attribute(tag, "top") != nullptr) layer->top = NumberAttribute(tag, "top");
  if (Attribute(tag, "anchorx") != nullptr) layer->anchor_x = NumberAttribute(tag, "anchorx");
  if (Attribute(tag, "anchory") != nullptr) layer->anchor_y = NumberAttribute(tag, "anchory");
  if (Attribute(tag, "xscale") != nullptr) layer->scale_x = NumberAttribute(tag, "xscale", 100);
  if (Attribute(tag, "yscale") != nullptr) layer->scale_y = NumberAttribute(tag, "yscale", 100);
  if (Attribute(tag, "rotate") != nullptr) layer->rotation = NumberAttribute(tag, "rotate");
  if (Attribute(tag, "alpha") != nullptr) layer->alpha = ClampByte(NumberAttribute(tag, "alpha", 255));
  if (Attribute(tag, "visible") != nullptr) layer->visible = Attribute(tag, "visible")->ToBoolean();
  if (Attribute(tag, "reversex") != nullptr) layer->reverse_x = Attribute(tag, "reversex")->ToBoolean();
  if (Attribute(tag, "reversey") != nullptr) layer->reverse_y = Attribute(tag, "reversey")->ToBoolean();
  if (Attribute(tag, "clip") != nullptr) {
    std::array<double, 4> clip{};
    if (ParseFourNumbers(StringAttribute(tag, "clip"), &clip)) {
      layer->has_clip = true;
      layer->clip_left = clip[0];
      layer->clip_top = clip[1];
      layer->clip_width = clip[2];
      layer->clip_height = clip[3];
    }
  }
  if (Attribute(tag, "clickablethreshold") != nullptr) {
    layer->clickable_threshold = NumberAttribute(tag, "clickablethreshold");
  }
  if (Attribute(tag, "draggable") != nullptr) {
    layer->draggable = Attribute(tag, "draggable")->ToBoolean();
  }
  if (Attribute(tag, "dragarea") != nullptr) {
    std::array<double, 4> drag{};
    if (ParseFourNumbers(StringAttribute(tag, "dragarea"), &drag)) {
      layer->has_drag_area = true;
      layer->drag_left = drag[0];
      layer->drag_top = drag[1];
      layer->drag_width = drag[2];
      layer->drag_height = drag[3];
    }
  }
  if (Attribute(tag, "intermediate_render") != nullptr) {
    // CommandLyprop first treats every value except the literal string "0"
    // as enabled. It then maps script mode 1 -> PIXEL_BITS 2 and mode 2 ->
    // PIXEL_BITS 1. We retain the script-facing mode because the CPU backend
    // always stores RGBA, but preserve the native enable semantics.
    const std::string mode = StringAttribute(tag, "intermediate_render");
    layer->intermediate_render = mode == "0" ? 0 : (mode == "2" ? 2 : 1);
  }
  if (Attribute(tag, "intermediate_render_mask") != nullptr) {
    std::string ignored_path;
    std::string ignored_error;
    layer->intermediate_render_mask = LoadSurface(
        StringAttribute(tag, "intermediate_render_mask"), &ignored_path,
        &ignored_error);
    layer->intermediate_render_mask_uses_alpha =
        !layer->intermediate_render_mask ||
        MaskUsesAlpha(*layer->intermediate_render_mask);
  }
  if (Attribute(tag, "negative") != nullptr) layer->negative = Attribute(tag, "negative")->ToBoolean();
  if (Attribute(tag, "grayscale") != nullptr) layer->grayscale = Attribute(tag, "grayscale")->ToBoolean();
  if (Attribute(tag, "colormultiply") != nullptr) {
    layer->color_multiply = ParseColor(StringAttribute(tag, "colormultiply"), 0xffffffffu);
  }
  if (Attribute(tag, "layermode") != nullptr) {
    layer->blend = ParseBlendMode(StringAttribute(tag, "layermode"));
  }
  if (Attribute(tag, "shader") != nullptr) {
    layer->shader = StringAttribute(tag, "shader");
  }
  if (Attribute(tag, "shaderconstant") != nullptr) {
    layer->shader_constants.clear();
    size_t begin = 0;
    const std::string names = StringAttribute(tag, "shaderconstant");
    while (begin <= names.size()) {
      const size_t end = names.find(',', begin);
      const std::string name = names.substr(
          begin, end == std::string::npos ? std::string::npos : end - begin);
      const auto value = tag.attributes.find(name);
      if (!name.empty() && value != tag.attributes.end()) {
        std::vector<float>& constants = layer->shader_constants[name];
        size_t value_begin = 0;
        const std::string fields = value->second.ToString();
        while (value_begin <= fields.size()) {
          const size_t value_end = fields.find(',', value_begin);
          const std::string field = fields.substr(
              value_begin,
              value_end == std::string::npos ? std::string::npos
                                             : value_end - value_begin);
          constants.push_back(
              static_cast<float>(std::strtod(field.c_str(), nullptr)));
          if (value_end == std::string::npos) break;
          value_begin = value_end + 1u;
        }
      }
      if (end == std::string::npos) break;
      begin = end + 1u;
    }
  }
  if (Attribute(tag, "shadertexture") != nullptr) {
    layer->shader_textures.clear();
    size_t begin = 0;
    const std::string names = StringAttribute(tag, "shadertexture");
    while (begin <= names.size()) {
      const size_t end = names.find(',', begin);
      const std::string name = names.substr(
          begin, end == std::string::npos ? std::string::npos : end - begin);
      const auto value = tag.attributes.find(name);
      if (!name.empty() && value != tag.attributes.end()) {
        const auto source = layers_.find(value->second.ToString());
        if (source != layers_.end() && source->second.image != nullptr) {
          layer->shader_textures[name] = source->second.image;
        }
      }
      if (end == std::string::npos) break;
      begin = end + 1u;
    }
  }
  MarkFrameDirty();
}

bool ArtemisRenderer::CreateLayer(const RuntimeTag& tag, std::string* error) {
  const std::string id = StringAttribute(tag, "id", "0");
  // CommandLyc calls CommandLydel before constructing CArtemisLayer. Do not
  // leak descendants, transforms, shaders, or a mask from the old subtree.
  Layer replacement;
  replacement.id = id;
  Layer& layer = replacement;
  layer.id = id;
  if (const Value* file = Attribute(tag, "file"); file != nullptr &&
      !file->ToString().empty()) {
    std::string resolved;
    auto image = LoadSurface(file->ToString(), &resolved, error);
    if (image == nullptr) return false;
    layer.image = std::move(image);
    layer.source = std::move(resolved);
    if (const Value* mask = Attribute(tag, "mask"); mask != nullptr &&
        !mask->ToString().empty()) {
      std::string mask_path;
      layer.mask = LoadSurface(mask->ToString(), &mask_path, error);
      if (layer.mask == nullptr) return false;
      layer.mask_uses_alpha = MaskUsesAlpha(*layer.mask);
      layer.source += "|mask=" + mask_path;
    }
  } else if (const Value* color = Attribute(tag, "color"); color != nullptr) {
    const uint32_t image_width = static_cast<uint32_t>(
        std::max<double>(1, NumberAttribute(tag, "width", width_)));
    const uint32_t image_height = static_cast<uint32_t>(
        std::max<double>(1, NumberAttribute(tag, "height", height_)));
    if (static_cast<uint64_t>(image_width) * image_height * 4u >
        std::numeric_limits<size_t>::max()) {
      if (error != nullptr) *error = "solid layer dimensions are too large";
      return false;
    }
    auto image = std::make_shared<RgbaImage>();
    image->width = image_width;
    image->height = image_height;
    image->pixels.resize(static_cast<size_t>(image_width) * image_height * 4u);
    const uint32_t argb = ParseColor(color->ToString(), 0xff000000u);
    const uint8_t a = static_cast<uint8_t>(argb >> 24u);
    const uint8_t r = static_cast<uint8_t>(argb >> 16u);
    const uint8_t g = static_cast<uint8_t>(argb >> 8u);
    const uint8_t b = static_cast<uint8_t>(argb);
    for (size_t offset = 0; offset < image->pixels.size(); offset += 4u) {
      image->pixels[offset] = r;
      image->pixels[offset + 1u] = g;
      image->pixels[offset + 2u] = b;
      image->pixels[offset + 3u] = a;
    }
    layer.image = std::move(image);
    layer.source.clear();
  }
  ApplyProperties(&layer, tag);
  DeleteLayerTree(id);
  EnsureLayerAncestors(id);
  layers_[id] = std::move(replacement);
  CorrectSurfaceCache();
  return true;
}

namespace {

std::vector<std::string> SplitEventIds(const std::string& value) {
  std::vector<std::string> result;
  size_t begin = 0;
  while (begin <= value.size()) {
    const size_t end = value.find(',', begin);
    std::string id = value.substr(
        begin, end == std::string::npos ? std::string::npos : end - begin);
    while (!id.empty() && std::isspace(static_cast<unsigned char>(id.front())))
      id.erase(id.begin());
    while (!id.empty() && std::isspace(static_cast<unsigned char>(id.back())))
      id.pop_back();
    if (!id.empty()) result.push_back(std::move(id));
    if (end == std::string::npos) break;
    begin = end + 1u;
  }
  return result;
}

std::string EventCgSurfacePath(const std::string& st) {
  if (st.empty()) return {};
  const std::string normalized = NormalizePath(st);
  if (normalized.rfind("_data/", 0) == 0 ||
      normalized.rfind("image/", 0) == 0 ||
      normalized.rfind(":", 0) == 0) {
    return normalized;
  }
  // Artemis' event-image path is exposed to scripts as ev_image_path and
  // resolves to _data/evimage in the packaged mobile data layout.
  return "_data/evimage/" + normalized;
}

bool EventCgCoordinate(const Value* value, double* number,
                       bool* centered) {
  if (number == nullptr || centered == nullptr || value == nullptr) return false;
  const std::string text = value->ToString();
  if (Lower(text) == "center") {
    *centered = true;
    *number = 0;
    return true;
  }
  bool converted = false;
  *number = value->ToNumber(&converted);
  *centered = false;
  return converted;
}

}  // namespace

bool ArtemisRenderer::ExecuteEventCgReserve(const RuntimeTag& tag,
                                             std::string* error) {
  if (error != nullptr) error->clear();
  for (const std::string& id : SplitEventIds(StringAttribute(tag, "deleteid"))) {
    event_cg_reservations_.erase(id);
    DeleteLayerTree(id);
  }
  const std::string id = StringAttribute(tag, "id");
  if (!id.empty()) event_cg_reservations_[id] = tag;
  return true;
}

bool ArtemisRenderer::ExecuteEventCg(const RuntimeTag& tag,
                                     std::string* error) {
  if (error != nullptr) error->clear();
  const std::string id = StringAttribute(tag, "id", "0");
  RuntimeTag effective = tag;
  const auto reserved = event_cg_reservations_.find(id);
  if (reserved != event_cg_reservations_.end()) {
    for (const auto& attribute : reserved->second.attributes) {
      if (effective.attributes.find(attribute.first) == effective.attributes.end())
        effective.attributes.emplace(attribute.first, attribute.second);
    }
  }
  const std::string st = StringAttribute(effective, "st");
  if (Lower(st) == "del") {
    const uint64_t duration = static_cast<uint64_t>(std::max(
        0.0, NumberAttribute(effective, "time")));
    const auto found = layers_.find(id);
    if (duration != 0 && found != layers_.end()) {
      RuntimeTag tween;
      tween.name = "lytween";
      tween.attributes["id"] = Value(id);
      tween.attributes["param"] = Value("alpha");
      tween.attributes["from"] = Value(static_cast<double>(found->second.alpha));
      tween.attributes["to"] = Value(0.0);
      tween.attributes["time"] = Value(static_cast<double>(duration));
      tween.attributes["delete"] = Value("1");
      return Execute(tween, nullptr, error);
    }
    DeleteLayerTree(id);
    return true;
  }

  RuntimeTag layer;
  layer.name = "lyc";
  layer.attributes["id"] = Value(id);
  if (!st.empty()) {
    layer.attributes["file"] = Value(EventCgSurfacePath(st));
  } else {
    std::string color = StringAttribute(effective, "color");
    if (Lower(color) == "white") color = "FFFFFFFF";
    else if (Lower(color) == "black") color = "FF000000";
    else if (Lower(color) == "red") color = "FFFF0000";
    else if (Lower(color) == "green") color = "FF00FF00";
    else if (Lower(color) == "blue") color = "FF0000FF";
    if (!color.empty()) layer.attributes["color"] = Value(color);
    layer.attributes["width"] = Value(static_cast<int64_t>(width_));
    layer.attributes["height"] = Value(static_cast<int64_t>(height_));
  }
  for (const char* name : {"left", "top", "anchorx", "anchory", "xscale",
                           "yscale", "rotate", "alpha", "visible",
                           "reversex", "reversey", "layermode", "negative",
                           "grayscale"}) {
    if (const Value* value = Attribute(effective, name); value != nullptr)
      layer.attributes[name] = *value;
  }
  double left = 0;
  double top = 0;
  bool center_left = false;
  bool center_top = false;
  EventCgCoordinate(Attribute(effective, "left"), &left, &center_left);
  EventCgCoordinate(Attribute(effective, "top"), &top, &center_top);
  // CreateLayer's numeric property parser treats the source spelling "center"
  // as zero. Resolve it after decoding, when the image dimensions are known.
  if (center_left) layer.attributes.erase("left");
  if (center_top) layer.attributes.erase("top");
  std::string render_error;
  if (!CreateLayer(layer, &render_error)) {
    // Native CommandEventCG logs a missing optional image and continues; a
    // missing cut-in must never strand the script at an external wait.
    if (error != nullptr) error->clear();
    return true;
  }
  auto found = layers_.find(id);
  if (found != layers_.end()) {
    if (center_left && found->second.image != nullptr)
      found->second.left = (static_cast<double>(width_) -
                            found->second.image->width * found->second.scale_x / 100.0) *
                           0.5;
    else if (Attribute(effective, "left") != nullptr) found->second.left = left;
    if (center_top && found->second.image != nullptr)
      found->second.top = (static_cast<double>(height_) -
                           found->second.image->height * found->second.scale_y / 100.0) *
                          0.5;
    else if (Attribute(effective, "top") != nullptr) found->second.top = top;
    MarkFrameDirty();
  }
  const uint64_t duration = static_cast<uint64_t>(std::max(
      0.0, NumberAttribute(effective, "time")));
  if (duration != 0 && Attribute(effective, "alpha") == nullptr &&
      found != layers_.end()) {
    const uint8_t target_alpha = found->second.alpha;
    found->second.alpha = 0;
    RuntimeTag tween;
    tween.name = "lytween";
    tween.attributes["id"] = Value(id);
    tween.attributes["param"] = Value("alpha");
    tween.attributes["from"] = Value(0.0);
    tween.attributes["to"] = Value(static_cast<double>(target_alpha));
    tween.attributes["time"] = Value(static_cast<double>(duration));
    Execute(tween, nullptr, nullptr);
  }
  return true;
}

bool ArtemisRenderer::LoadAnimationFrame(const RuntimeTag& tag,
                                         AnimationFrame* frame,
                                         std::string* error) {
  if (frame == nullptr) return false;
  *frame = {};
  const std::string file = StringAttribute(tag, "file");
  if (file.empty()) {
    if (error != nullptr) *error = "Artemis animation file is empty";
    return false;
  }
  frame->image = LoadSurface(file, &frame->source, error);
  if (frame->image == nullptr) return false;
  const std::string mask = StringAttribute(tag, "mask");
  if (!mask.empty()) {
    std::string mask_path;
    frame->mask = LoadSurface(mask, &mask_path, error);
    if (frame->mask == nullptr) return false;
    frame->mask_uses_alpha = MaskUsesAlpha(*frame->mask);
    frame->source += "|mask=" + mask_path;
  }
  return true;
}

void ArtemisRenderer::ApplyAnimationFrame(Layer* layer,
                                          const AnimationFrame& frame) {
  if (layer == nullptr || frame.image == nullptr || !frame.image->valid()) {
    return;
  }
  layer->image = frame.image;
  layer->mask = frame.mask;
  layer->mask_uses_alpha = frame.mask_uses_alpha;
  layer->source = frame.source;
  MarkFrameDirty();
}

bool ArtemisRenderer::ExecuteAnimation(const RuntimeTag& tag,
                                       std::string* error) {
  const std::string id = StringAttribute(tag, "id", "0");
  const std::string mode = StringAttribute(tag, "mode");
  if (mode == "init") {
    AnimationFrame first;
    if (!LoadAnimationFrame(tag, &first, error)) {
      // All three native CommandAnime implementations log surface-load
      // failures and return without putting the script in the error state.
      if (error != nullptr) error->clear();
      return true;
    }
    DeleteLayerTree(id);
    Layer layer;
    layer.id = id;
    layer.animation = true;
    layer.animation_repeat = Attribute(tag, "loop") != nullptr
                                 ? static_cast<int>(NumberAttribute(tag, "loop"))
                                 : -1;
    layer.animation_frames.emplace(0, first);
    ApplyProperties(&layer, tag);
    ApplyAnimationFrame(&layer, first);
    EnsureLayerAncestors(id);
    layers_[id] = std::move(layer);
    return true;
  }

  const auto found = layers_.find(id);
  if (found == layers_.end() || !found->second.animation) {
    // Native DownCast<CAnimationLayer> failure is a logged command warning.
    if (error != nullptr) error->clear();
    return true;
  }
  Layer& layer = found->second;
  const uint64_t time_ms = static_cast<uint64_t>(
      std::max(0.0, NumberAttribute(tag, "time")));
  if (mode == "add") {
    if (time_ms == 0) return true;  // CAnimationLayer::Add ignores key zero.
    AnimationFrame frame;
    if (!LoadAnimationFrame(tag, &frame, error)) {
      if (error != nullptr) error->clear();
      return true;
    }
    layer.animation_frames[time_ms] = std::move(frame);
    return true;
  }
  if (mode == "end") {
    if (time_ms != 0) layer.animation_frames[time_ms] = AnimationFrame{};
    return true;
  }
  return true;
}

void ArtemisRenderer::UpdateAnimation(Layer* layer) {
  if (layer == nullptr || !layer->animation ||
      layer->animation_frames.empty()) {
    return;
  }
  const auto first = layer->animation_frames.find(0);
  if (first == layer->animation_frames.end() || !first->second.image) return;
  if (!layer->animation_started) {
    layer->animation_started = true;
    layer->animation_start_ms = tween_clock_ms_;
    layer->animation_frame_time_ms = 0;
    ApplyAnimationFrame(layer, first->second);
  }

  // This is CAnimationLayer::CalcFrame's map walk from all three libraries:
  // non-null entries select a frame, a null entry is the end sentinel, zero
  // repeat stops on the last frame, positive repeat counts down, and -1 loops.
  while (true) {
    const uint64_t elapsed = tween_clock_ms_ - layer->animation_start_ms;
    auto current = layer->animation_frames.find(
        layer->animation_frame_time_ms);
    if (current == layer->animation_frames.end()) current = first;
    const auto next = std::next(current);
    if (next == layer->animation_frames.end() || elapsed < next->first) return;
    if (next->second.image != nullptr) {
      layer->animation_frame_time_ms = next->first;
      ApplyAnimationFrame(layer, next->second);
      continue;
    }
    if (layer->animation_repeat == 0 || next->first == 0) return;
    if (layer->animation_repeat > 0) --layer->animation_repeat;
    layer->animation_frame_time_ms = 0;
    layer->animation_start_ms += next->first;
    ApplyAnimationFrame(layer, first->second);
  }
}

void ArtemisRenderer::EnsureLayerAncestors(const std::string& id) {
  // Native CLayerSet resolves dotted IDs through a tree and keeps every
  // intermediate CLayerSet alive.  The target relies on this by creating
  // animation 90.0.0 and later configuring glyph layer 90.
  size_t separator = id.find('.');
  while (separator != std::string::npos) {
    const std::string ancestor = id.substr(0, separator);
    Layer& layer = layers_[ancestor];
    layer.id = ancestor;
    separator = id.find('.', separator + 1u);
  }
}

void ArtemisRenderer::DeleteLayerTree(const std::string& id) {
  InvalidateIntermediateCacheForLayer(id);
  if ((!active_glyph_layer_.empty() &&
       IsDescendant(active_glyph_layer_, id)) ||
      (active_glyph_message_.has_value() &&
       IsDescendant(*active_glyph_message_, id))) {
    GlyphOff();
  }
  for (auto iterator = layers_.begin(); iterator != layers_.end();) {
    if (IsDescendant(iterator->first, id)) iterator = layers_.erase(iterator);
    else ++iterator;
  }
  tween_sequences_.erase(
      std::remove_if(tween_sequences_.begin(), tween_sequences_.end(),
                     [&](const TweenSequence& sequence) {
                       return std::any_of(
                           sequence.queue.begin(), sequence.queue.end(),
                           [&](const Tween& tween) {
                             return IsDescendant(tween.id, id);
                           });
                     }),
      tween_sequences_.end());
  if (building_tween_sequence_.has_value()) {
    auto& queue = building_tween_sequence_->queue;
    queue.erase(std::remove_if(queue.begin(), queue.end(),
                               [&](const Tween& tween) {
                                 return IsDescendant(tween.id, id);
                               }),
                queue.end());
  }
  CorrectSurfaceCache();
  MarkFrameDirty();
}

void ArtemisRenderer::SyncMessageSurface(const std::string& id) {
  const ArtemisMessageSurface* surface = text_renderer_->FindSurface(id);
  if (surface == nullptr || surface->image == nullptr) {
    const auto found = layers_.find(id);
    if (found != layers_.end() &&
        found->second.source == "__artemis_message__") {
      DeleteLayerTree(id);
    }
    return;
  }
  EnsureLayerAncestors(id);
  const bool inserted = layers_.find(id) == layers_.end();
  Layer& layer = layers_[id];
  const bool dynamic_geometry_unchanged =
      !inserted && layer.source == "__artemis_message__" && layer.image &&
      surface->image && layer.image->width == surface->image->width &&
      layer.image->height == surface->image->height &&
      layer.image->canvas_width == surface->image->canvas_width &&
      layer.image->canvas_height == surface->image->canvas_height &&
      layer.image->origin_x == surface->image->origin_x &&
      layer.image->origin_y == surface->image->origin_y &&
      layer.left == surface->left && layer.top == surface->top &&
      layer.visible == surface->visible &&
      layer.blend == ParseBlendMode(surface->layer_mode) &&
      layer.intermediate_render == 0 && !layer.mask &&
      layer.shader.empty() && !layer.negative && !layer.grayscale &&
      layer.color_multiply == 0xffffffffu &&
      layer.blend == BlendMode::kNormal;
  if (inserted) {
    layer.id = id;
    layer.scale_x = 100;
    layer.scale_y = 100;
    layer.alpha = 255;
    layer.visible = true;
  }
  layer.image = surface->image;
  ++image_revisions_[layer.image.get()];
  layer.source = "__artemis_message__";
  layer.left = surface->left;
  layer.top = surface->top;
  layer.visible = surface->visible;
  layer.blend = ParseBlendMode(surface->layer_mode);
  // Artemis scripts may temporarily reset a message surface to the default
  // 700x500 geometry and restore its authored size in the same command tick.
  // Defer structural invalidation until presentation so only the final state
  // is compared with the cached GPU plan.
  MarkFrameDirty(!dynamic_geometry_unchanged);
}

void ArtemisRenderer::SyncMessageTree(const std::string& id) {
  const std::vector<std::string> surfaces =
      text_renderer_->SurfaceIdsUnder(id);
  const std::unordered_set<std::string> live(surfaces.begin(),
                                              surfaces.end());
  for (auto iterator = layers_.begin(); iterator != layers_.end();) {
    if (iterator->second.source == "__artemis_message__" &&
        IsDescendant(iterator->first, id) &&
        live.find(iterator->first) == live.end()) {
      iterator = layers_.erase(iterator);
      MarkFrameDirty();
    } else {
      ++iterator;
    }
  }
  for (const std::string& surface : surfaces) SyncMessageSurface(surface);
}

void ArtemisRenderer::ExecuteGlyph(const RuntimeTag& tag) {
  // CommandGlyph/CGlyphInfo have the same field layout in libartemis.so,
  // libartemis-compatible.so and libartemis-compatible-v2.so: byte 8 is
  // homing, bytes 9/10 enable the normal/rp entries, followed by the two
  // layer IDs and their integer left/top pairs.
  GlyphInfo& info = glyphs_[text_renderer_->current_message()];
  const Value* layer = Attribute(tag, "layer");
  if (layer == nullptr) {
    info.normal_enabled = false;
  } else {
    info.normal_enabled = true;
    info.normal_layer = layer->ToString();
    if (const Value* left = Attribute(tag, "left")) {
      info.normal_left = static_cast<int32_t>(left->ToNumber());
    }
    if (const Value* top = Attribute(tag, "top")) {
      info.normal_top = static_cast<int32_t>(top->ToNumber());
    }
    const auto found = layers_.find(info.normal_layer);
    if (found != layers_.end()) {
      found->second.visible = false;
      MarkFrameDirty();
    }
  }

  const Value* page_break_layer = Attribute(tag, "rplayer");
  if (page_break_layer == nullptr) {
    // Native CommandGlyph copies the complete normal entry when rplayer is
    // omitted, including its enabled flag and the last retained position.
    info.page_break_enabled = info.normal_enabled;
    info.page_break_layer = info.normal_layer;
    info.page_break_left = info.normal_left;
    info.page_break_top = info.normal_top;
  } else {
    info.page_break_enabled = true;
    info.page_break_layer = page_break_layer->ToString();
    if (const Value* left = Attribute(tag, "rpleft")) {
      info.page_break_left = static_cast<int32_t>(left->ToNumber());
    }
    if (const Value* top = Attribute(tag, "rptop")) {
      info.page_break_top = static_cast<int32_t>(top->ToNumber());
    }
    const auto found = layers_.find(info.page_break_layer);
    if (found != layers_.end()) {
      found->second.visible = false;
      MarkFrameDirty();
    }
  }
  if (const Value* homing = Attribute(tag, "homing")) {
    // CScriptBlock stores command values as strings here. The native code
    // treats every supplied value except the literal "0" as true.
    info.homing = homing->ToString() != "0";
  }
}

void ArtemisRenderer::GlyphOn(bool page_break) {
  if (!active_glyph_layer_.empty()) return;
  const auto configured = glyphs_.find(text_renderer_->current_message());
  if (configured == glyphs_.end()) return;
  const GlyphInfo& info = configured->second;
  const bool enabled = page_break ? info.page_break_enabled
                                  : info.normal_enabled;
  const std::string& id = page_break ? info.page_break_layer
                                     : info.normal_layer;
  if (!enabled || id.empty()) return;
  const auto found = layers_.find(id);
  if (found == layers_.end()) return;
  Layer& layer = found->second;
  if (info.homing) {
    layer.left = page_break ? info.page_break_left : info.normal_left;
    layer.top = page_break ? info.page_break_top : info.normal_top;
    const std::string message = text_renderer_->current_message().empty()
                                    ? "message"
                                    : text_renderer_->current_message();
    if (!IsDescendant(message, id) &&
        text_renderer_->WaitIconPlacement(message, 0).has_value()) {
      active_glyph_message_ = message;
      // Native's glyph container measures its child content, not the padded
      // RGBA backing store of a message surface.
      double minimum_x = 0;
      double maximum_x = 0;
      for (const auto& [child_id, child] : layers_) {
        if (!IsDescendant(child_id, id) || !child.image) continue;
        double width = child.image->width;
        double height = child.image->height;
        text_renderer_->GetContentSize(child_id, &width, &height);
        Matrix local = LocalTransform(child);
        std::string parent = ParentId(child_id);
        while (IsDescendant(parent, id)) {
          const auto ancestor = layers_.find(parent);
          if (ancestor != layers_.end()) {
            local = Multiply(LocalTransform(ancestor->second), local);
          }
          parent = ParentId(parent);
        }
        for (const auto& point : std::array<std::pair<double, double>, 4>{{
                 {0, 0}, {width, 0}, {0, height}, {width, height}}}) {
          const double x = TransformPoint(local, point.first, point.second).first;
          minimum_x = std::min(minimum_x, x);
          maximum_x = std::max(maximum_x, x);
        }
      }
      active_glyph_width_ = maximum_x - minimum_x;
    }
  }
  layer.visible = true;
  active_glyph_layer_ = id;
  MarkFrameDirty();
}

void ArtemisRenderer::GlyphOff() {
  if (active_glyph_layer_.empty()) return;
  const auto found = layers_.find(active_glyph_layer_);
  if (found != layers_.end()) found->second.visible = false;
  active_glyph_layer_.clear();
  active_glyph_message_.reset();
  MarkFrameDirty();
}

void ArtemisRenderer::SetInputWaiting(bool waiting, bool page_break) {
  input_waiting_ = waiting;
  input_page_break_ = page_break;
  if (!waiting) {
    GlyphOff();
    return;
  }
  // GlyphOn is called from all three native CArtemis::Execute variants only
  // after CTextLayer::WasTweenFinished. Update repeats this check for a wait
  // whose incoming text tween is still active.
  if (!text_renderer_->HasActiveTweens(text_renderer_->current_message())) {
    GlyphOn(page_break);
  }
}

bool ArtemisRenderer::SetAvoidSurface(const std::string& file,
                                      std::string* error) {
  if (error != nullptr) error->clear();
  if (file.empty()) {
    avoid_surface_.reset();
    MarkFrameDirty();
    Composite();
    return true;
  }
  std::string resolved;
  std::shared_ptr<RgbaImage> surface = LoadSurface(file, &resolved, error);
  if (surface == nullptr) return false;
  avoid_surface_ = std::move(surface);
  MarkFrameDirty();
  Composite();
  return true;
}

void ArtemisRenderer::FadeLayer(const std::string& id, bool visible) {
  const auto found = layers_.find(id);
  if (found == layers_.end()) return;

  // LayerFadein/LayerFadeout call CArtemisLayer::FinishTween before creating
  // their fixed one-second alpha tween.
  for (auto iterator = tween_sequences_.begin();
       iterator != tween_sequences_.end();) {
    const bool owns_layer = std::any_of(
        iterator->queue.begin(), iterator->queue.end(),
        [&](const Tween& tween) { return tween.id == id; });
    if (owns_layer) {
      FinishSequence(&*iterator);
      iterator = tween_sequences_.erase(iterator);
    } else {
      ++iterator;
    }
  }

  Layer& layer = found->second;
  Tween tween;
  tween.id = id;
  tween.property = "alpha";
  tween.duration_ms = 1000;
  if (visible) {
    const auto saved = hidden_layer_alphas_.find(id);
    tween.from = 0;
    tween.to = saved != hidden_layer_alphas_.end() ? saved->second : 255;
    layer.visible = true;
    hidden_layer_alphas_.erase(id);
  } else {
    hidden_layer_alphas_[id] = layer.alpha;
    tween.from = layer.alpha;
    tween.to = 0;
  }
  SetProperty(&layer, "alpha", tween.from);
  TweenSequence sequence;
  sequence.queue.push_back(std::move(tween));
  tween_sequences_.push_back(std::move(sequence));
}

void ArtemisRenderer::SetLayerVisible(const std::string& id, bool visible) {
  const auto found = layers_.find(id);
  if (found == layers_.end()) return;
  found->second.visible = visible;
  MarkFrameDirty();
}

void ArtemisRenderer::ShowNativeDialog(const std::string& title,
                                       const std::string& message,
                                       bool yes_no, bool text_field,
                                       const std::string& text) {
  native_dialog_.active = true;
  native_dialog_.yes_no = yes_no;
  native_dialog_.text_field = text_field;
  native_dialog_.title = title;
  native_dialog_.message = message;
  native_dialog_.text = text;
  RebuildNativeDialog();
  MarkFrameDirty();
  Composite();
}

void ArtemisRenderer::UpdateNativeDialogText(const std::string& text) {
  if (!native_dialog_.active || native_dialog_.text == text) return;
  native_dialog_.text = text;
  RebuildNativeDialog();
  MarkFrameDirty();
  Composite();
}

void ArtemisRenderer::HideNativeDialog() {
  if (!native_dialog_.active) return;
  native_dialog_ = NativeDialogView{};
  MarkFrameDirty();
  Composite();
}

int ArtemisRenderer::NativeDialogChoiceAt(double x, double y) const {
  if (!native_dialog_.active || width_ == 0 || height_ == 0) return -1;
  const double margin_x = std::max(16.0, width_ * 0.10);
  const double panel_height = std::min(
      std::max(1.0, static_cast<double>(height_) - 32.0),
      std::max(208.0, height_ * 0.46));
  const double panel_top = (height_ - panel_height) * 0.5;
  const double button_top = panel_top + panel_height - 58.0;
  const double button_bottom = panel_top + panel_height - 18.0;
  if (y < button_top || y >= button_bottom) return -1;
  const double center = width_ * 0.5;
  if (native_dialog_.yes_no) {
    const double gap = std::max(12.0, width_ * 0.01);
    const double button_width = std::min(180.0,
        (static_cast<double>(width_) - margin_x * 2.0 - gap) * 0.5);
    if (x >= center - gap * 0.5 - button_width &&
        x < center - gap * 0.5) {
      return 1;
    }
    if (x >= center + gap * 0.5 &&
        x < center + gap * 0.5 + button_width) {
      return 0;
    }
    return -1;
  }
  return x >= center - 100.0 && x < center + 100.0 ? 1 : -1;
}

void ArtemisRenderer::RebuildNativeDialog() {
  if (!native_dialog_.active || width_ == 0 || height_ == 0) {
    native_dialog_.overlay.reset();
    return;
  }
  auto overlay = std::make_shared<RgbaImage>();
  overlay->width = width_;
  overlay->height = height_;
  overlay->pixels.assign(static_cast<size_t>(width_) * height_ * 4u, 0);
  const auto fill = [&](int left, int top, int right, int bottom,
                        uint8_t red, uint8_t green, uint8_t blue,
                        uint8_t alpha) {
    left = std::clamp(left, 0, static_cast<int>(width_));
    right = std::clamp(right, 0, static_cast<int>(width_));
    top = std::clamp(top, 0, static_cast<int>(height_));
    bottom = std::clamp(bottom, 0, static_cast<int>(height_));
    for (int y = top; y < bottom; ++y) {
      for (int x = left; x < right; ++x) {
        uint8_t* pixel = overlay->pixels.data() +
            (static_cast<size_t>(y) * width_ + static_cast<size_t>(x)) * 4u;
        pixel[0] = red;
        pixel[1] = green;
        pixel[2] = blue;
        pixel[3] = alpha;
      }
    }
  };
  fill(0, 0, width_, height_, 0, 0, 0, 150);

  const int margin_x = static_cast<int>(std::max(16.0, width_ * 0.10));
  const int panel_height = static_cast<int>(std::min(
      std::max(1.0, static_cast<double>(height_) - 32.0),
      std::max(208.0, height_ * 0.46)));
  const int panel_top = (static_cast<int>(height_) - panel_height) / 2;
  const int panel_bottom = panel_top + panel_height;
  fill(margin_x, panel_top, static_cast<int>(width_) - margin_x,
       panel_bottom, 245, 242, 236, 255);
  fill(margin_x, panel_top, static_cast<int>(width_) - margin_x,
       panel_top + 3, 83, 65, 56, 255);
  fill(margin_x, panel_bottom - 3, static_cast<int>(width_) - margin_x,
       panel_bottom, 83, 65, 56, 255);
  fill(margin_x, panel_top, margin_x + 3, panel_bottom, 83, 65, 56, 255);
  fill(static_cast<int>(width_) - margin_x - 3, panel_top,
       static_cast<int>(width_) - margin_x, panel_bottom, 83, 65, 56, 255);

  const auto text = [&](const std::string& value, int left, int top,
                        uint32_t text_width, uint32_t text_height,
                        double size, uint32_t color) {
    if (value.empty() || text_width == 0 || text_height == 0) return;
    std::string ignored;
    const auto raster = text_renderer_->RenderUiText(
        value, text_width, text_height, size, color, &ignored);
    if (!raster || !raster->valid()) return;
    for (uint32_t y = 0; y < raster->height; ++y) {
      const int destination_y = top + static_cast<int>(y);
      if (destination_y < 0 || destination_y >= static_cast<int>(height_)) {
        continue;
      }
      for (uint32_t x = 0; x < raster->width; ++x) {
        const int destination_x = left + static_cast<int>(x);
        if (destination_x < 0 || destination_x >= static_cast<int>(width_)) {
          continue;
        }
        const uint8_t* source = raster->pixels.data() +
            (static_cast<size_t>(y) * raster->width + x) * 4u;
        BlendPixel(&overlay->pixels,
                   (static_cast<size_t>(destination_y) * width_ +
                    static_cast<size_t>(destination_x)) * 4u,
                   source[0], source[1], source[2], source[3] / 255.0,
                   BlendMode::kNormal);
      }
    }
  };

  const int content_left = margin_x + 28;
  const uint32_t content_width = static_cast<uint32_t>(std::max(
      1, static_cast<int>(width_) - margin_x * 2 - 56));
  const double title_size = std::clamp(height_ / 28.0, 18.0, 32.0);
  const double body_size = std::clamp(height_ / 36.0, 16.0, 26.0);
  text(native_dialog_.title, content_left, panel_top + 18, content_width, 48,
       title_size, 0xff3f302au);
  const int message_top = panel_top + 68;
  const int field_height = native_dialog_.text_field ? 52 : 0;
  const int message_height = std::max(
      24, panel_bottom - 86 - message_top - field_height);
  text(native_dialog_.message, content_left, message_top, content_width,
       static_cast<uint32_t>(message_height), body_size, 0xff302a27u);

  if (native_dialog_.text_field) {
    const int field_top = panel_bottom - 118;
    fill(content_left, field_top, static_cast<int>(width_) - content_left,
         field_top + 42, 255, 255, 255, 255);
    fill(content_left, field_top, static_cast<int>(width_) - content_left,
         field_top + 2, 112, 96, 88, 255);
    fill(content_left, field_top + 40,
         static_cast<int>(width_) - content_left, field_top + 42,
         112, 96, 88, 255);
    text(native_dialog_.text + "_", content_left + 10, field_top + 4,
         content_width - 20u, 36, body_size, 0xff201b19u);
  }

  const int button_top = panel_bottom - 58;
  const int button_bottom = panel_bottom - 18;
  const int center = static_cast<int>(width_) / 2;
  const int gap = static_cast<int>(std::max(12.0, width_ * 0.01));
  if (native_dialog_.yes_no) {
    const int button_width = static_cast<int>(std::min(
        180.0, (static_cast<double>(width_) - margin_x * 2.0 - gap) * 0.5));
    fill(center - gap / 2 - button_width, button_top, center - gap / 2,
         button_bottom, 83, 65, 56, 255);
    fill(center + gap / 2, button_top, center + gap / 2 + button_width,
         button_bottom, 83, 65, 56, 255);
    text("YES", center - gap / 2 - button_width + 18, button_top + 2,
         static_cast<uint32_t>(std::max(1, button_width - 36)), 34,
         body_size, 0xffffffffu);
    text("NO", center + gap / 2 + 18, button_top + 2,
         static_cast<uint32_t>(std::max(1, button_width - 36)), 34,
         body_size, 0xffffffffu);
  } else {
    fill(center - 100, button_top, center + 100, button_bottom,
         83, 65, 56, 255);
    text("OK", center - 82, button_top + 2, 164, 34, body_size,
         0xffffffffu);
  }
  native_dialog_.overlay = std::move(overlay);
}

void ArtemisRenderer::CompositeNativeDialog() {
  if (!native_dialog_.active || !native_dialog_.overlay ||
      !native_dialog_.overlay->valid() ||
      native_dialog_.overlay->pixels.size() != frame_.size()) {
    return;
  }
  for (size_t offset = 0; offset < frame_.size(); offset += 4u) {
    const uint8_t* source = native_dialog_.overlay->pixels.data() + offset;
    BlendPixel(&frame_, offset, source[0], source[1], source[2],
               source[3] / 255.0, BlendMode::kNormal);
  }
}

void ArtemisRenderer::SetProperty(Layer* layer, const std::string& property,
                                  double value) {
  if (layer == nullptr) return;
  const std::string normalized = Lower(property);
  bool changed = false;
  const auto assign = [&](double* target) {
    if (*target == value) return;
    *target = value;
    changed = true;
  };
  if (normalized == "left") {
    assign(&layer->left);
  } else if (normalized == "top") {
    assign(&layer->top);
  } else if (normalized == "alpha") {
    const uint8_t alpha = ClampByte(value);
    if (layer->alpha != alpha) {
      layer->alpha = alpha;
      changed = true;
    }
  } else if (normalized == "xscale") {
    assign(&layer->scale_x);
  } else if (normalized == "yscale") {
    assign(&layer->scale_y);
  } else if (normalized == "rotate") {
    assign(&layer->rotation);
  }
  // ArtemisRuntime advances animation time before dispatching the script,
  // then calls Update(0) once more at the native frame boundary. A live tween
  // therefore evaluates the exact same value twice in one tick. The native
  // display object dirties its stage only when the effective property changes;
  // doing so unconditionally here recomposited every animated stage twice.
  if (changed) MarkFrameDirty();
}

double ArtemisRenderer::Ease(double progress, const std::string& source) {
  progress = std::clamp(progress, 0.0, 1.0);
  const std::string easing = Lower(source);
  const double pi = 3.14159265358979323846;
  const auto bounce_out = [](double value) {
    constexpr double n1 = 7.5625;
    constexpr double d1 = 2.75;
    if (value < 1.0 / d1) return n1 * value * value;
    if (value < 2.0 / d1) {
      value -= 1.5 / d1;
      return n1 * value * value + 0.75;
    }
    if (value < 2.5 / d1) {
      value -= 2.25 / d1;
      return n1 * value * value + 0.9375;
    }
    value -= 2.625 / d1;
    return n1 * value * value + 0.984375;
  };
  if (easing == "easein_quad") return progress * progress;
  if (easing == "easeout_quad") return 1.0 - (1.0 - progress) * (1.0 - progress);
  if (easing == "easeinout_quad") {
    return progress < 0.5 ? 2.0 * progress * progress
                          : 1.0 - std::pow(-2.0 * progress + 2.0, 2.0) / 2.0;
  }
  if (easing == "easein_cubic") return progress * progress * progress;
  if (easing == "easeout_cubic") return 1.0 - std::pow(1.0 - progress, 3.0);
  if (easing == "easeinout_cubic") {
    return progress < 0.5 ? 4.0 * progress * progress * progress
                          : 1.0 - std::pow(-2.0 * progress + 2.0, 3.0) / 2.0;
  }
  if (easing == "easein_quart") return std::pow(progress, 4.0);
  if (easing == "easeout_quart") return 1.0 - std::pow(1.0 - progress, 4.0);
  if (easing == "easeinout_quart") {
    return progress < 0.5 ? 8.0 * std::pow(progress, 4.0)
                          : 1.0 - std::pow(-2.0 * progress + 2.0, 4.0) / 2.0;
  }
  if (easing == "easein_quint") return std::pow(progress, 5.0);
  if (easing == "easeout_quint") return 1.0 - std::pow(1.0 - progress, 5.0);
  if (easing == "easeinout_quint") {
    return progress < 0.5 ? 16.0 * std::pow(progress, 5.0)
                          : 1.0 - std::pow(-2.0 * progress + 2.0, 5.0) / 2.0;
  }
  if (easing == "easein_expo") return progress == 0.0 ? 0.0 : std::pow(2.0, 10.0 * progress - 10.0);
  if (easing == "easeout_expo") return progress == 1.0 ? 1.0 : 1.0 - std::pow(2.0, -10.0 * progress);
  if (easing == "easeinout_expo") {
    if (progress == 0.0 || progress == 1.0) return progress;
    return progress < 0.5
               ? std::pow(2.0, 20.0 * progress - 10.0) / 2.0
               : (2.0 - std::pow(2.0, -20.0 * progress + 10.0)) / 2.0;
  }
  if (easing == "easein_circ") return 1.0 - std::sqrt(1.0 - progress * progress);
  if (easing == "easeout_circ") return std::sqrt(1.0 - std::pow(progress - 1.0, 2.0));
  if (easing == "easeinout_circ") {
    return progress < 0.5
               ? (1.0 - std::sqrt(1.0 - std::pow(2.0 * progress, 2.0))) / 2.0
               : (std::sqrt(1.0 - std::pow(-2.0 * progress + 2.0, 2.0)) + 1.0) / 2.0;
  }
  if (easing == "easein_sine") return 1.0 - std::cos(progress * pi / 2.0);
  if (easing == "easeout_sine") return std::sin(progress * pi / 2.0);
  if (easing == "easeinout_sine") return -(std::cos(pi * progress) - 1.0) / 2.0;
  constexpr double back = 1.70158005;
  if (easing == "easein_back") return (back + 1.0) * progress * progress * progress - back * progress * progress;
  if (easing == "easeout_back") {
    return 1.0 + (back + 1.0) * std::pow(progress - 1.0, 3.0) + back * std::pow(progress - 1.0, 2.0);
  }
  if (easing == "easeinout_back") {
    constexpr double c2 = back * 1.525;
    return progress < 0.5
               ? std::pow(2.0 * progress, 2.0) * ((c2 + 1.0) * 2.0 * progress - c2) / 2.0
               : (std::pow(2.0 * progress - 2.0, 2.0) *
                      ((c2 + 1.0) * (progress * 2.0 - 2.0) + c2) +
                  2.0) /
                     2.0;
  }
  const double elastic = 2.0 * pi / 3.0;
  if (easing == "easein_elastic") {
    if (progress == 0.0 || progress == 1.0) return progress;
    return -std::pow(2.0, 10.0 * progress - 10.0) *
           std::sin((progress * 10.0 - 10.75) * elastic);
  }
  if (easing == "easeout_elastic") {
    if (progress == 0.0 || progress == 1.0) return progress;
    return std::pow(2.0, -10.0 * progress) *
               std::sin((progress * 10.0 - 0.75) * elastic) +
           1.0;
  }
  if (easing == "easeinout_elastic") {
    if (progress == 0.0 || progress == 1.0) return progress;
    const double c5 = 2.0 * pi / 4.5;
    return progress < 0.5
               ? -(std::pow(2.0, 20.0 * progress - 10.0) *
                   std::sin((20.0 * progress - 11.125) * c5)) /
                     2.0
               : (std::pow(2.0, -20.0 * progress + 10.0) *
                      std::sin((20.0 * progress - 11.125) * c5)) /
                         2.0 +
                     1.0;
  }
  if (easing == "easein_bounce") return 1.0 - bounce_out(1.0 - progress);
  if (easing == "easeout_bounce") return bounce_out(progress);
  if (easing == "easeinout_bounce") {
    return progress < 0.5
               ? (1.0 - bounce_out(1.0 - 2.0 * progress)) / 2.0
               : (1.0 + bounce_out(2.0 * progress - 1.0)) / 2.0;
  }
  return progress;
}

void ArtemisRenderer::CompleteTween(Tween* tween) {
  if (tween == nullptr) return;
  const auto layer = layers_.find(tween->id);
  if (layer != layers_.end()) SetProperty(&layer->second, tween->property, tween->to);
  if (tween->delete_layer) pending_tween_deletes_.push_back(tween->id);
  if (tween->sync || tween->has_callback) {
    ArtemisTweenCompletion completion;
    completion.id = tween->id;
    completion.sync = tween->sync;
    completion.has_callback = tween->has_callback;
    completion.callback = tween->callback;
    tween_completions_.push_back(std::move(completion));
  }
}

void ArtemisRenderer::DeleteFinishedTweenLayers() {
  std::vector<std::string> deletes;
  deletes.swap(pending_tween_deletes_);
  for (const std::string& id : deletes) {
    DeleteLayerTree(id);
    text_renderer_->DeleteSurfaceTree(id);
    completed_tween_deletes_.push_back(id);
  }
}

std::vector<std::string> ArtemisRenderer::DrainTweenLayerDeletions() {
  std::vector<std::string> result;
  result.swap(completed_tween_deletes_);
  return result;
}

bool ArtemisRenderer::UpdateTween(Tween* tween) {
  if (tween == nullptr) return true;
  const auto layer = layers_.find(tween->id);
  if (layer == layers_.end()) return true;
  if (!tween->started) {
    tween->started = true;
    tween->start_ms = tween_clock_ms_ + tween->delay_ms;
    tween->end_ms = tween->start_ms + tween->duration_ms;
    SetProperty(&layer->second, tween->property, tween->from);
    return false;
  }
  if (tween_clock_ms_ <= tween->start_ms) {
    SetProperty(&layer->second, tween->property, tween->from);
    return false;
  }
  if (tween_clock_ms_ < tween->end_ms && tween->duration_ms != 0) {
    const double progress =
        static_cast<double>(tween_clock_ms_ - tween->start_ms) /
        static_cast<double>(tween->duration_ms);
    SetProperty(&layer->second, tween->property,
                tween->from + (tween->to - tween->from) *
                                  Ease(progress, tween->easing));
    return false;
  }

  const auto restart = [&](bool reverse) {
    uint64_t overshoot = tween_clock_ms_ - tween->end_ms;
    if (overshoot >= tween->duration_ms) overshoot = 0;
    tween->start_ms = tween_clock_ms_ + tween->loop_delay_ms - overshoot;
    tween->end_ms = tween->start_ms + tween->duration_ms;
    if (reverse) {
      std::swap(tween->from, tween->to);
      tween->reversed = !tween->reversed;
    }
    if (tween_clock_ms_ <= tween->start_ms || tween->duration_ms == 0) {
      SetProperty(&layer->second, tween->property, tween->from);
    } else {
      const double progress =
          static_cast<double>(tween_clock_ms_ - tween->start_ms) /
          static_cast<double>(tween->duration_ms);
      SetProperty(&layer->second, tween->property,
                  tween->from + (tween->to - tween->from) *
                                    Ease(progress, tween->easing));
    }
  };
  if (tween->loop != 0) {
    if (tween->loop != -1) --tween->loop;
    restart(false);
    return false;
  }
  if (tween->yoyo != 0) {
    if (tween->yoyo != -1) --tween->yoyo;
    restart(true);
    return false;
  }
  CompleteTween(tween);
  return true;
}

void ArtemisRenderer::FinishSequence(TweenSequence* sequence) {
  if (sequence == nullptr) return;
  for (Tween& tween : sequence->queue) CompleteTween(&tween);
  sequence->queue.clear();
}

void ArtemisRenderer::Update(uint32_t delta_ms) {
  ProcessSurfaceLoadQueue();
  tween_clock_ms_ += delta_ms;
  for (auto& item : layers_) UpdateAnimation(&item.second);
  if (!transition_.active && !surface_barrier_stage_active_) {
    bool crossfade_changed = false;
    bool crossfade_completed = false;
    for (auto& item : layers_) {
      Layer& layer = item.second;
      if (!layer.gpu_previous_frame.valid() ||
          layer.gpu_crossfade_duration_ms == 0) {
        continue;
      }
      const uint32_t remaining =
          layer.gpu_crossfade_duration_ms > layer.gpu_crossfade_elapsed_ms
              ? layer.gpu_crossfade_duration_ms -
                    layer.gpu_crossfade_elapsed_ms
              : 0u;
      layer.gpu_crossfade_elapsed_ms += std::min(delta_ms, remaining);
      crossfade_changed = crossfade_changed || delta_ms != 0;
      if (layer.gpu_crossfade_elapsed_ms >=
          layer.gpu_crossfade_duration_ms) {
        layer.gpu_previous_frame = {};
        layer.gpu_crossfade_elapsed_ms = 0;
        layer.gpu_crossfade_duration_ms = 0;
        crossfade_completed = true;
      }
    }
    if (crossfade_changed) MarkFrameDirty(crossfade_completed);
  }
  for (auto iterator = tween_sequences_.begin();
       iterator != tween_sequences_.end();) {
    if (iterator->queue.empty()) {
      iterator = tween_sequences_.erase(iterator);
      continue;
    }
    if (UpdateTween(&iterator->queue.front())) {
      iterator->queue.pop_front();
      if (!iterator->queue.empty()) UpdateTween(&iterator->queue.front());
    }
    if (iterator->queue.empty()) iterator = tween_sequences_.erase(iterator);
    else ++iterator;
  }
  DeleteFinishedTweenLayers();
  for (const std::string& id : text_renderer_->Update(delta_ms)) {
    if (text_renderer_->FindSurface(id) != nullptr) {
      SyncMessageSurface(id);
    } else {
      SyncMessageTree(id);
    }
  }
  if (input_waiting_ && active_glyph_layer_.empty() &&
      !text_renderer_->HasActiveTweens(text_renderer_->current_message())) {
    GlyphOn(input_page_break_);
  }
  if (text_tween_wait_id_.has_value() &&
      !text_renderer_->HasActiveTweens(*text_tween_wait_id_)) {
    text_tween_wait_id_.reset();
    text_tween_completion_pending_ = true;
  }
  if (transition_.active) {
    // Native Artemis keeps rendering the live stage into the transition's
    // destination surface.  Layer tweens therefore continue to evolve while
    // the transition is visible.  Keeping only the snapshot captured by
    // CommandTrans makes the completed tween suddenly snap into place on the
    // first pointer event after the transition.
    if (dirty_) {
      Composite();
      // Composite produced the new live destination in frame_. Reuse the
      // previous destination buffer as the transition output instead of
      // deep-copying an entire stage-sized RGBA frame every video tick.
      transition_.to.swap(frame_);
    }
    transition_.elapsed_ms = std::min<uint64_t>(
        transition_.duration_ms, transition_.elapsed_ms + delta_ms);
    if (transition_.elapsed_ms >= transition_.duration_ms) {
      CompleteTransition();
    } else {
      RenderTransition();
    }
  } else if (dirty_) {
    Composite();
    // A completed host update is now the stage's visible LayerSet. Native
    // CStage::Evolution/CLayerSet::GoNext uses that currently displayed set
    // as the source of a later transition, including properties changed by
    // a live tween after the last explicit flip. Keep commands executed
    // later in the same script tick isolated: they dirty frame_ but cannot
    // replace this snapshot until the next Update presents them.
    presented_frame_ = frame_;
  }
  CorrectSurfaceCache();
}

void ArtemisRenderer::PollSurfaceLoads() {
  ProcessSurfaceLoadQueue();
  CorrectSurfaceCache();
}

void ArtemisRenderer::BeginSurfaceBarrierStage() {
  if (surface_barrier_stage_active_) return;
  surface_barrier_stage_active_ = true;
  // BeginTransition renders its first visible frame immediately. A surface
  // miss issued later in that same native script batch must freeze that
  // transition output, not the host snapshot captured before the batch. An
  // active transition normally owns a frame, but keep the empty-frame guard
  // so the barrier never publishes an invalid visible surface.
  if (transition_.active && !frame_.empty()) {
    surface_barrier_visible_frame_ = frame_;
    surface_barrier_visible_serial_ = frame_serial_;
  } else if (host_presented_frame_.size() == frame_.size()) {
    surface_barrier_visible_frame_ = host_presented_frame_;
    surface_barrier_visible_serial_ = host_presented_serial_;
  } else {
    surface_barrier_visible_frame_ = frame_;
    surface_barrier_visible_serial_ = frame_serial_;
  }
}

void ArtemisRenderer::CommitSurfaceBarrierStage(bool publish_writable_stage) {
  ProcessSurfaceLoadQueue();
  if (!dirty_) {
    surface_barrier_stage_active_ = false;
    surface_barrier_visible_frame_.clear();
    surface_barrier_visible_serial_ = 0;
    CorrectSurfaceCache();
    return;
  }
  if (!transition_.active) {
    if (publish_writable_stage) {
      Composite();
      surface_barrier_stage_active_ = false;
      surface_barrier_visible_frame_.clear();
      surface_barrier_visible_serial_ = 0;
      CorrectSurfaceCache();
      return;
    }
    // CommandLyc opens surfaces synchronously, but it still writes the
    // writable CLayerSet.  Finishing our asynchronous replacement must not
    // expose that next set before CommandFlip/CommandTrans evolves the
    // stage.  In particular, shipped logo scripts deliberately load the next
    // cover, wait while the old cover remains visible, and only then issue a
    // transition.  Publishing the decoded layer here makes that cover appear
    // early and the later transition visibly flashes the preceding frame.
    std::vector<uint8_t> visible_frame =
        surface_barrier_stage_active_ ? surface_barrier_visible_frame_
                                      : frame_;
    const uint64_t visible_serial =
        surface_barrier_stage_active_ ? surface_barrier_visible_serial_
                                      : frame_serial_;
    Composite();
    frame_ = std::move(visible_frame);
    frame_serial_ = visible_serial;
    surface_barrier_stage_active_ = false;
    surface_barrier_visible_frame_.clear();
    surface_barrier_visible_serial_ = 0;
    CorrectSurfaceCache();
    return;
  }

  // Update() normally recomposites a dirty live stage into transition_.to,
  // then renders the transition at its current progress. A synchronous
  // CommandLyc cannot expose the intermediate deleted/unloaded layer tree, so
  // retain the already presented transition frame while atomically replacing
  // only its destination with the completely replayed command batch.
  std::vector<uint8_t> visible_frame =
      surface_barrier_stage_active_ ? surface_barrier_visible_frame_ : frame_;
  const uint64_t visible_serial =
      surface_barrier_stage_active_ ? surface_barrier_visible_serial_
                                    : frame_serial_;
  Composite();
  transition_.to = frame_;
  frame_ = std::move(visible_frame);
  frame_serial_ = visible_serial;
  surface_barrier_stage_active_ = false;
  surface_barrier_visible_frame_.clear();
  surface_barrier_visible_serial_ = 0;
  CorrectSurfaceCache();
}

std::shared_ptr<RgbaImage> ArtemisRenderer::TileToStage(
    const RgbaImage& image) const {
  if (!image.valid() || width_ == 0 || height_ == 0) return nullptr;
  auto result = std::make_shared<RgbaImage>();
  result->width = width_;
  result->height = height_;
  result->alpha_premultiplied = image.alpha_premultiplied;
  result->pixels.resize(static_cast<size_t>(width_) * height_ * 4u);
  for (uint32_t y = 0; y < height_; ++y) {
    for (uint32_t x = 0; x < width_; ++x) {
      const uint32_t source_x = x % image.width;
      const uint32_t source_y = y % image.height;
      const uint8_t* source = image.pixels.data() +
          (static_cast<size_t>(source_y) * image.width + source_x) * 4u;
      uint8_t* destination = result->pixels.data() +
          (static_cast<size_t>(y) * width_ + x) * 4u;
      std::copy_n(source, 4u, destination);
    }
  }
  return result;
}

bool ArtemisRenderer::BeginTransition(const RuntimeTag& tag,
                                      std::string* error) {
  // CArtemis::CommandTrans returns while its previous CTween is still live.
  if (transition_.active) return true;

  const int type = static_cast<int>(NumberAttribute(tag, "type", 0));
  Composite();
  if (type == 0) {
    // CStage::Evolution swaps the writable/readonly LayerSet immediately.
    presented_frame_ = frame_;
    transition_completion_pending_ = false;
    return true;
  }
  if (type != 1 && type != 2) return true;

  StageTransition transition;
  transition.active = true;
  transition.type = type;
  transition.duration_ms = static_cast<uint64_t>(
      std::max(0.0, NumberAttribute(tag, "time")));
  transition.skippable =
      Attribute(tag, "input") != nullptr && StringAttribute(tag, "input") != "0";
  transition.from = presented_frame_.size() == frame_.size()
                        ? presented_frame_
                        : std::vector<uint8_t>(frame_.size(), 0);
  transition.to = frame_;

  if (type == 2) {
    transition.vague =
        std::max(0, static_cast<int>(NumberAttribute(tag, "vague")));
    const std::string rule_file = StringAttribute(tag, "rule");
    std::string resolved;
    std::shared_ptr<RgbaImage> rule = LoadSurface(rule_file, &resolved, error);
    if (!rule || !rule->valid()) return false;
    transition.rule = rule->width == width_ && rule->height == height_
                          ? std::move(rule)
                          : TileToStage(*rule);
    if (!transition.rule || !transition.rule->valid()) {
      if (error != nullptr) {
        *error = "could not tile Artemis transition rule: " + rule_file;
      }
      return false;
    }
  }

  transition_ = std::move(transition);
  transition_completion_pending_ = false;
  if (transition_.duration_ms == 0) {
    CompleteTransition();
  } else {
    RenderTransition();
  }
  return true;
}

void ArtemisRenderer::RenderTransition() {
  if (!transition_.active || transition_.from.size() != frame_.size() ||
      transition_.to.size() != frame_.size()) {
    return;
  }
  const double progress = transition_.duration_ms == 0
                              ? 1.0
                              : std::clamp(
                                    static_cast<double>(transition_.elapsed_ms) /
                                        transition_.duration_ms,
                                    0.0, 1.0);
  const int step = static_cast<int>(
      -transition_.vague +
      (255 + transition_.vague * 2) * progress);
  std::array<uint8_t, 256u * 256u> opaque_lerp{};
  std::array<double, 256u> mask_amount{};
  if (transition_.type == 1) {
    const double inverse_progress = 1.0 - progress;
    for (unsigned from = 0; from < 256u; ++from) {
      for (unsigned to = 0; to < 256u; ++to) {
        opaque_lerp[(from << 8u) | to] =
            ClampByte(to * progress + from * inverse_progress);
      }
    }
  } else if (transition_.type == 2) {
    for (size_t mask = 0; mask < mask_amount.size(); ++mask) {
      if (transition_.vague == 0) {
        mask_amount[mask] = step >= static_cast<int>(mask) ? 1.0 : 0.0;
      } else {
        mask_amount[mask] = std::clamp(
            static_cast<double>(step + transition_.vague -
                                static_cast<int>(mask)) /
                static_cast<double>(transition_.vague * 2),
            0.0, 1.0);
      }
    }
  }
  if (transition_.type == 1) {
    for (size_t offset = 0; offset < frame_.size(); offset += 4u) {
      if (progress <= 0.0) {
        std::copy_n(transition_.from.data() + offset, 4u,
                    frame_.data() + offset);
        continue;
      }
      if (progress >= 1.0 && transition_.to[offset + 3u] == 255u) {
        std::copy_n(transition_.to.data() + offset, 4u,
                    frame_.data() + offset);
        continue;
      }
      if (transition_.from[offset + 3u] == 255u &&
          transition_.to[offset + 3u] == 255u) {
        const uint8_t* from = transition_.from.data() + offset;
        const uint8_t* to = transition_.to.data() + offset;
        uint8_t* output = frame_.data() + offset;
        output[0] = opaque_lerp[
            (static_cast<unsigned>(from[0]) << 8u) | to[0]];
        output[1] = opaque_lerp[
            (static_cast<unsigned>(from[1]) << 8u) | to[1]];
        output[2] = opaque_lerp[
            (static_cast<unsigned>(from[2]) << 8u) | to[2]];
        output[3] = 255u;
        continue;
      }
      const double foreground_alpha =
          static_cast<double>(transition_.to[offset + 3u]) / 255.0 *
          progress;
      const double background_scale = 1.0 - foreground_alpha;
      for (size_t channel = 0; channel < 3u; ++channel) {
        frame_[offset + channel] = ClampByte(
            transition_.to[offset + channel] * progress +
            transition_.from[offset + channel] * background_scale);
      }
      frame_[offset + 3u] = ClampByte(
          transition_.to[offset + 3u] * progress +
          transition_.from[offset + 3u] * background_scale);
    }
    ++frame_serial_;
    return;
  }
  for (size_t offset = 0; offset < frame_.size(); offset += 4u) {
    double amount = progress;
    if (transition_.type == 2) {
      // CLayer::TransitionMask reads one byte per rule pixel from a
      // PIXEL_BITS_GRAY surface. CImageLoaders converts an opaque grayscale
      // PNG into that byte plane; it does not use the PNG's ordinary alpha
      // channel. The RGBA cache keeps the converted gray value in RGB.
      // This is the native mask-transition fragment shader expressed in byte
      // space. The rule plane has only 256 possible values, so the per-mask
      // result is calculated once above rather than dividing per stage pixel.
      amount = mask_amount[transition_.rule->pixels[offset]];
    }
    if (amount <= 0.0) {
      std::copy_n(transition_.from.data() + offset, 4u,
                  frame_.data() + offset);
      continue;
    }
    if (amount >= 1.0 && transition_.to[offset + 3u] == 255u) {
      std::copy_n(transition_.to.data() + offset, 4u,
                  frame_.data() + offset);
      continue;
    }
    const double foreground_alpha =
        static_cast<double>(transition_.to[offset + 3u]) / 255.0 * amount;
    const double background_scale = 1.0 - foreground_alpha;
    for (size_t channel = 0; channel < 3u; ++channel) {
      frame_[offset + channel] = ClampByte(
          transition_.to[offset + channel] * amount +
          transition_.from[offset + channel] * background_scale);
    }
    frame_[offset + 3u] = ClampByte(
        transition_.to[offset + 3u] * amount +
        transition_.from[offset + 3u] * background_scale);
  }
  ++frame_serial_;
}

void ArtemisRenderer::CompleteTransition() {
  if (!transition_.active) return;
  frame_ = transition_.to;
  presented_frame_ = transition_.to;
  transition_ = StageTransition{};
  transition_completion_pending_ = true;
  dirty_ = false;
  ++frame_serial_;
}

void ArtemisRenderer::FinishTransition() {
  CompleteTransition();
}

bool ArtemisRenderer::DrainTransitionCompletion() {
  const bool completed = transition_completion_pending_;
  transition_completion_pending_ = false;
  return completed;
}

void ArtemisRenderer::QueryLayer(const RuntimeTag& tag,
                                 VariableStore* variables) {
  if (variables == nullptr) return;
  const std::string name = StringAttribute(tag, "name");
  const bool local =
      (Attribute(tag, "writelocal") != nullptr &&
       Attribute(tag, "writelocal")->ToBoolean()) ||
      (Attribute(tag, "local") != nullptr &&
       Attribute(tag, "local")->ToBoolean());
  const auto set = [&](const std::string& field, Value value) {
    variables->Set(name + field, std::move(value), local);
  };
  const auto set_fields = [&](const std::string& prefix,
                              const Layer& layer) {
    set(prefix + ".left", Value(static_cast<int64_t>(layer.left)));
    set(prefix + ".top", Value(static_cast<int64_t>(layer.top)));
    set(prefix + ".width",
        Value(static_cast<int64_t>(
            layer.image
                ? (layer.image->canvas_width != 0u
                       ? layer.image->canvas_width
                       : layer.image->width)
                : 0)));
    set(prefix + ".height",
        Value(static_cast<int64_t>(
            layer.image
                ? (layer.image->canvas_height != 0u
                       ? layer.image->canvas_height
                       : layer.image->height)
                : 0)));
    set(prefix + ".alpha", Value(static_cast<int64_t>(layer.alpha)));
    set(prefix + ".xscale", Value(static_cast<int64_t>(layer.scale_x)));
    set(prefix + ".yscale", Value(static_cast<int64_t>(layer.scale_y)));
    set(prefix + ".rotate", Value(static_cast<int64_t>(layer.rotation)));
    set(prefix + ".layermode",
        Value(static_cast<int64_t>(layer.blend)));
    set(prefix + ".negative",
        Value(static_cast<int64_t>(layer.negative)));
    set(prefix + ".grayscale",
        Value(static_cast<int64_t>(layer.grayscale)));
    set(prefix + ".colormultiply",
        Value(static_cast<int64_t>(layer.color_multiply)));
    set(prefix + ".shader", Value(layer.shader));
    set(prefix + ".visible",
        Value(static_cast<int64_t>(layer.visible)));
  };

  // CommandVar distinguishes an absent id attribute from id="". A direct
  // lookup emits no detection fields when the layer does not exist.
  if (Attribute(tag, "id") != nullptr) {
    const auto found = layers_.find(StringAttribute(tag, "id"));
    if (found != layers_.end()) set_fields({}, found->second);
    return;
  }

  const bool map_style = StringAttribute(tag, "style") == "map";
  const std::vector<std::string> ids = layer_ids();
  set(".size", Value(static_cast<int64_t>(ids.size())));
  for (size_t index = 0; index < ids.size(); ++index) {
    const auto found = layers_.find(ids[index]);
    if (found == layers_.end()) continue;
    const std::string key =
        map_style ? ids[index] : std::to_string(index);
    const std::string prefix = "." + key;
    set(prefix + ".id", Value(ids[index]));
    set_fields(prefix, found->second);
  }
}

bool ArtemisRenderer::WorldTransform(const Layer& layer, Matrix* transform,
                                     double* alpha, bool* visible) const {
  if (transform == nullptr) return false;
  std::vector<const Layer*> chain;
  chain.push_back(&layer);
  std::string parent = ParentId(layer.id);
  bool attached_glyph = active_glyph_message_.has_value() &&
                        layer.id == active_glyph_layer_;
  while (!parent.empty() && !attached_glyph) {
    const auto found = layers_.find(parent);
    if (found != layers_.end()) chain.push_back(&found->second);
    attached_glyph = active_glyph_message_.has_value() &&
                     parent == active_glyph_layer_;
    parent = ParentId(parent);
  }
  std::reverse(chain.begin(), chain.end());
  Matrix result;
  double inherited_alpha = 1.0;
  bool inherited_visible = true;
  if (attached_glyph) {
    // GlyphOn reparents the native glyph under the selected CTextLayer's
    // last block. Use that virtual parent in the shared CPU/GPU transform
    // path, so text scaling, visibility and layer transforms also affect it.
    const auto message = layers_.find(*active_glyph_message_);
    const auto placement = text_renderer_->WaitIconPlacement(
        *active_glyph_message_, active_glyph_width_);
    if (message == layers_.end() || !placement.has_value()) {
      inherited_visible = false;
    } else {
      WorldTransform(message->second, &result, &inherited_alpha,
                     &inherited_visible);
      const auto& m = placement->transform;
      result = Multiply(result, Matrix{m[0], m[1], m[2], m[3], m[4], m[5]});
      inherited_alpha *= placement->alpha;
      inherited_visible = inherited_visible && placement->visible;
    }
  }
  for (const Layer* item : chain) {
    result = Multiply(result, LocalTransform(*item));
    // CDisplayObject::ExecuteOrDisplay multiplies the incoming opacity by
    // its own alpha before CPropertyHolder forwards it to DisplayChildren.
    // Ordinary groups therefore fade their descendants too. Intermediate
    // groups remove this factor while rendering their offscreen contents
    // and apply it once when compositing the completed group.
    inherited_alpha *= static_cast<double>(item->alpha) / 255.0;
    inherited_visible = inherited_visible && item->visible;
  }
  *transform = result;
  if (alpha != nullptr) *alpha = inherited_alpha;
  if (visible != nullptr) *visible = inherited_visible;
  return true;
}

bool ArtemisRenderer::ImageWorldTransform(const Layer& layer,
                                          Matrix* transform, double* alpha,
                                          bool* visible) const {
  // CAnimationLayer centers its inner display object by assigning both its
  // position and anchor to half the surface dimensions. Those terms cancel
  // at the default transform, so an anime surface has the same top-left
  // origin as a same-sized lyc surface. Only the outer CArtemisLayer
  // properties participate in the stage transform.
  return WorldTransform(layer, transform, alpha, visible);
}

bool ArtemisRenderer::HitTestLayer(const Layer& layer, double x,
                                   double y) const {
  if (!layer.visible || !layer.image || !layer.image->valid()) return false;
  Matrix world;
  Matrix inverse;
  bool visible = true;
  if (!ImageWorldTransform(layer, &world, nullptr, &visible) || !visible ||
      !Invert(world, &inverse)) {
    return false;
  }
  const auto local = TransformPoint(inverse, x, y);
  const double source_left = layer.has_clip ? layer.clip_left : 0.0;
  const double source_top = layer.has_clip ? layer.clip_top : 0.0;
  const double visible_width =
      layer.has_clip ? layer.clip_width
                     : static_cast<double>(
                           layer.image->canvas_width != 0u
                               ? layer.image->canvas_width
                               : layer.image->width);
  const double visible_height =
      layer.has_clip ? layer.clip_height
                     : static_cast<double>(
                           layer.image->canvas_height != 0u
                               ? layer.image->canvas_height
                               : layer.image->height);
  const double source_x = local.first + source_left;
  const double source_y = local.second + source_top;
  if (local.first < 0 || local.second < 0 ||
      local.first >= visible_width || local.second >= visible_height ||
      source_x < 0 || source_y < 0 ||
      source_x >= static_cast<double>(
                      layer.image->canvas_width != 0u
                          ? layer.image->canvas_width
                          : layer.image->width) ||
      source_y >= static_cast<double>(
                      layer.image->canvas_height != 0u
                          ? layer.image->canvas_height
                          : layer.image->height)) {
    return false;
  }
  // Artemis lyevent uses the transformed layer rectangle, not texture alpha.
  // Its sbtn macro deliberately creates a fully transparent 1x1 dummy layer
  // and scales it to the desired interactive rectangle.
  return true;
}

std::vector<std::string> ArtemisRenderer::HitTest(double x, double y) const {
  std::vector<const Layer*> matches;
  for (const auto& item : layers_) {
    if (HitTestLayer(item.second, x, y)) matches.push_back(&item.second);
  }
  std::sort(matches.begin(), matches.end(), [this](const Layer* left,
                                                   const Layer* right) {
    return LayerStackLess(right, left);
  });
  std::vector<std::string> result;
  result.reserve(matches.size());
  for (const Layer* layer : matches) result.push_back(layer->id);
  return result;
}

bool ArtemisRenderer::IsLayerVisible(const std::string& id) const {
  const auto found = layers_.find(id);
  if (found == layers_.end()) return false;
  Matrix world;
  bool visible = true;
  if (!WorldTransform(found->second, &world, nullptr, &visible)) {
    return false;
  }
  return visible;
}

std::vector<std::string> ArtemisRenderer::layer_ids() const {
  std::vector<std::string> result;
  result.reserve(layers_.size());
  for (const auto& item : layers_) result.push_back(item.first);
  std::sort(result.begin(), result.end(), NaturalLess);
  return result;
}

std::vector<std::string> ArtemisRenderer::root_layer_order() const {
  std::vector<const Layer*> ordered;
  ordered.reserve(layers_.size());
  for (const auto& item : layers_) {
    if (item.first.find('.') == std::string::npos) {
      ordered.push_back(&item.second);
    }
  }
  std::sort(ordered.begin(), ordered.end(), [this](const Layer* left,
                                                   const Layer* right) {
    return LayerStackLess(left, right);
  });
  std::vector<std::string> result;
  result.reserve(ordered.size());
  for (const Layer* layer : ordered) result.push_back(layer->id);
  return result;
}

void ArtemisRenderer::RestoreRootLayerOrder(
    const std::vector<std::string>& roots) {
  // Older Aether saves carry this engine-specific field. Accept it for file
  // compatibility, but native CLayerSet order is intrinsic to the layer IDs.
  (void)roots;
  MarkFrameDirty();
}

bool ArtemisRenderer::IsLayerDraggable(const std::string& id) const {
  const auto found = layers_.find(id);
  return found != layers_.end() && found->second.draggable;
}

bool ArtemisRenderer::RenameLayerTree(const std::string& id,
                                      const std::string& to) {
  if (id.empty() || to.empty() || id == to) return false;
  const auto renamed = [&](const std::string& value) {
    return IsDescendant(value, id) ? to + value.substr(id.size()) : value;
  };
  std::vector<std::pair<std::string, Layer>> moved_layers;
  for (auto iterator = layers_.begin(); iterator != layers_.end();) {
    if (!IsDescendant(iterator->first, id)) {
      ++iterator;
      continue;
    }
    std::string next = renamed(iterator->first);
    Layer layer = std::move(iterator->second);
    iterator = layers_.erase(iterator);
    layer.id = next;
    moved_layers.emplace_back(std::move(next), std::move(layer));
  }
  if (moved_layers.empty()) return false;
  for (auto& item : moved_layers) {
    layers_.insert_or_assign(std::move(item.first), std::move(item.second));
  }
  const auto rename_value_map = [&](auto* values) {
    using ValueType = typename std::decay_t<decltype(*values)>::mapped_type;
    std::vector<std::pair<std::string, ValueType>> moved;
    for (auto iterator = values->begin(); iterator != values->end();) {
      if (!IsDescendant(iterator->first, id)) {
        ++iterator;
        continue;
      }
      std::string next = renamed(iterator->first);
      ValueType value = std::move(iterator->second);
      iterator = values->erase(iterator);
      moved.emplace_back(std::move(next), std::move(value));
    }
    for (auto& item : moved) {
      values->insert_or_assign(std::move(item.first), std::move(item.second));
    }
  };
  rename_value_map(&hidden_layer_alphas_);
  rename_value_map(&glyphs_);
  for (auto& item : glyphs_) {
    item.second.normal_layer = renamed(item.second.normal_layer);
    item.second.page_break_layer = renamed(item.second.page_break_layer);
  }
  active_glyph_layer_ = renamed(active_glyph_layer_);
  if (active_glyph_message_.has_value()) {
    *active_glyph_message_ = renamed(*active_glyph_message_);
  }
  if (text_tween_wait_id_.has_value()) {
    *text_tween_wait_id_ = renamed(*text_tween_wait_id_);
  }
  const auto rename_sequence = [&](TweenSequence* sequence) {
    for (Tween& tween : sequence->queue) tween.id = renamed(tween.id);
  };
  for (TweenSequence& sequence : tween_sequences_) rename_sequence(&sequence);
  if (building_tween_sequence_.has_value()) {
    rename_sequence(&*building_tween_sequence_);
  }
  for (ArtemisTweenCompletion& completion : tween_completions_) {
    completion.id = renamed(completion.id);
  }
  for (std::string& pending : pending_tween_deletes_) pending = renamed(pending);
  text_renderer_->RenameSurfaceTree(id, to);
  intermediate_cache_.clear();
  intermediate_cache_bytes_ = 0;
  MarkFrameDirty();
  return true;
}

bool ArtemisRenderer::GetLayerDragOrigin(const std::string& id, double* left,
                                         double* top) const {
  const auto found = layers_.find(id);
  if (found == layers_.end()) return false;
  if (left != nullptr) *left = found->second.left;
  if (top != nullptr) *top = found->second.top;
  return true;
}

bool ArtemisRenderer::SetLayerDragPosition(const std::string& id, double left,
                                           double top) {
  const auto found = layers_.find(id);
  if (found == layers_.end() || !found->second.draggable) return false;
  Layer& layer = found->second;
  if (layer.has_drag_area) {
    // CLayer stores dragarea as the four absolute clamp edges, despite the
    // script syntax sharing the usual four-number rectangle parser.
    left = std::clamp(left, layer.drag_left, layer.drag_width);
    top = std::clamp(top, layer.drag_top, layer.drag_height);
  }
  return SetLayerPosition(id, left, top);
}

bool ArtemisRenderer::SetLayerPosition(const std::string& id, double left,
                                       double top) {
  const auto found = layers_.find(id);
  if (found == layers_.end()) return false;
  Layer& layer = found->second;
  if (layer.left != left || layer.top != top) {
    layer.left = left;
    layer.top = top;
    MarkFrameDirty();
  }
  return true;
}

bool ArtemisRenderer::GetLayerBounds(const std::string& id, double* left,
                                     double* top, double* width,
                                     double* height) const {
  const auto found = layers_.find(id);
  if (found == layers_.end() || !found->second.image ||
      !found->second.image->valid()) {
    return false;
  }
  const Layer& layer = found->second;
  Matrix world;
  if (!ImageWorldTransform(layer, &world, nullptr, nullptr)) return false;
  const double visible_width =
      layer.has_clip ? layer.clip_width
                     : static_cast<double>(
                           layer.image->canvas_width != 0u
                               ? layer.image->canvas_width
                               : layer.image->width);
  const double visible_height =
      layer.has_clip ? layer.clip_height
                     : static_cast<double>(
                           layer.image->canvas_height != 0u
                               ? layer.image->canvas_height
                               : layer.image->height);
  if (visible_width <= 0.0 || visible_height <= 0.0) return false;
  const std::array<std::pair<double, double>, 4> corners = {{
      {0.0, 0.0},
      {visible_width, 0.0},
      {0.0, visible_height},
      {visible_width, visible_height},
  }};
  double minimum_x = std::numeric_limits<double>::max();
  double minimum_y = std::numeric_limits<double>::max();
  double maximum_x = std::numeric_limits<double>::lowest();
  double maximum_y = std::numeric_limits<double>::lowest();
  for (const auto& corner : corners) {
    const auto point = TransformPoint(world, corner.first, corner.second);
    minimum_x = std::min(minimum_x, point.first);
    minimum_y = std::min(minimum_y, point.second);
    maximum_x = std::max(maximum_x, point.first);
    maximum_y = std::max(maximum_y, point.second);
  }
  if (left != nullptr) *left = minimum_x;
  if (top != nullptr) *top = minimum_y;
  if (width != nullptr) *width = maximum_x - minimum_x;
  if (height != nullptr) *height = maximum_y - minimum_y;
  return true;
}

bool ArtemisRenderer::GetLayerHitPoint(const std::string& id, double* x,
                                       double* y) const {
  const auto found = layers_.find(id);
  if (found == layers_.end() || !found->second.visible ||
      !found->second.image || !found->second.image->valid()) {
    return false;
  }
  const Layer& layer = found->second;
  Matrix world;
  bool visible = true;
  if (!ImageWorldTransform(layer, &world, nullptr, &visible) || !visible) {
    return false;
  }
  const double source_left = layer.has_clip ? layer.clip_left : 0.0;
  const double source_top = layer.has_clip ? layer.clip_top : 0.0;
  const int image_origin_x = static_cast<int>(layer.image->origin_x);
  const int image_origin_y = static_cast<int>(layer.image->origin_y);
  const int canvas_width = static_cast<int>(
      layer.image->canvas_width != 0u ? layer.image->canvas_width
                                     : layer.image->width);
  const int canvas_height = static_cast<int>(
      layer.image->canvas_height != 0u ? layer.image->canvas_height
                                      : layer.image->height);
  const int clip_left = std::max<int>(
      image_origin_x, static_cast<int>(std::floor(source_left)));
  const int clip_top = std::max<int>(
      image_origin_y, static_cast<int>(std::floor(source_top)));
  const int clip_right = std::min<int>(
      std::min(canvas_width,
               image_origin_x + static_cast<int>(layer.image->width)),
      static_cast<int>(std::ceil(layer.has_clip
                                     ? layer.clip_left + layer.clip_width
                                     : static_cast<double>(canvas_width))));
  const int clip_bottom = std::min<int>(
      std::min(canvas_height,
               image_origin_y + static_cast<int>(layer.image->height)),
      static_cast<int>(std::ceil(layer.has_clip
                                     ? layer.clip_top + layer.clip_height
                                     : static_cast<double>(canvas_height))));
  for (int source_y = clip_top; source_y < clip_bottom; ++source_y) {
    for (int source_x = clip_left; source_x < clip_right; ++source_x) {
      const int pixel_x = source_x - image_origin_x;
      const int pixel_y = source_y - image_origin_y;
      const size_t alpha =
          (static_cast<size_t>(pixel_y) * layer.image->width +
           static_cast<size_t>(pixel_x)) *
              4u +
          3u;
      if (layer.image->pixels[alpha] == 0) continue;
      const double local_x =
          static_cast<double>(source_x) + 0.5 - source_left;
      const double local_y =
          static_cast<double>(source_y) + 0.5 - source_top;
      const auto point = TransformPoint(world, local_x, local_y);
      if (x != nullptr) *x = point.first;
      if (y != nullptr) *y = point.second;
      return true;
    }
  }
  return false;
}

std::optional<ArtemisTextLinkHit> ArtemisRenderer::TextLinkAt(
    double x, double y) const {
  std::vector<const Layer*> ordered;
  ordered.reserve(layers_.size());
  for (const auto& item : layers_) ordered.push_back(&item.second);
  std::sort(ordered.begin(), ordered.end(),
            [this](const Layer* left, const Layer* right) {
              return LayerStackLess(left, right);
            });
  for (auto layer = ordered.rbegin(); layer != ordered.rend(); ++layer) {
    if ((*layer)->source != "__artemis_message__" || !(*layer)->visible ||
        (*layer)->alpha == 0) {
      continue;
    }
    Matrix world;
    Matrix inverse;
    bool visible = true;
    if (!ImageWorldTransform(**layer, &world, nullptr, &visible) || !visible ||
        !Invert(world, &inverse)) {
      continue;
    }
    const auto point = TransformPoint(inverse, x, y);
    if (auto hit =
            text_renderer_->FindLink((*layer)->id, point.first, point.second)) {
      return hit;
    }
  }
  return std::nullopt;
}

void ArtemisRenderer::SetTextLinkHovered(uint64_t id, bool hovered) {
  if (text_renderer_->SetLinkHovered(id, hovered)) MarkFrameDirty();
}

bool ArtemisRenderer::NavigateBacklog(bool toward_older,
                                      std::string* error) {
  std::string changed_id;
  if (!text_renderer_->NavigateBacklog(toward_older, &changed_id, error)) {
    return false;
  }
  if (!changed_id.empty()) SyncMessageTree(changed_id);
  return true;
}

bool ArtemisRenderer::Execute(const RuntimeTag& tag, VariableStore* variables,
                              std::string* error) {
  if (error != nullptr) error->clear();
  const std::string command = Lower(tag.name);
  if (command == "glyph") {
    ExecuteGlyph(tag);
    return true;
  }
  if (command == "lyshader") {
    // CommandLyshader in main/v2 loads the complete file as a NUL-terminated
    // fragment shader and registers it under id. compatible does not register
    // this command at all.
    if (vfs_ == nullptr) return true;
    std::vector<uint8_t> bytes;
    storage::PfError storage_error;
    if (!vfs_->ReadAll(StringAttribute(tag, "file"), &bytes,
                       &storage_error)) {
      // The native command logs pack-open failures and continues.
      return true;
    }
    shaders_[StringAttribute(tag, "id")] =
        std::string(bytes.begin(), bytes.end());
    MarkFrameDirty();
    return true;
  }
  if (text_renderer_->Handles(command)) {
    // Both CommandChgmsg variants call GlyphOff before changing the message
    // layer whose CGlyphInfo entry is selected by GlyphOn.
    const bool changes_message_selection =
        command == "chgmsg" || command == "/chgmsg" ||
        command == "__aether_restore_message_state";
    const std::string previous_message =
        changes_message_selection ? text_renderer_->current_message()
                                  : std::string();
    if (command == "chgmsg" || command == "/chgmsg") GlyphOff();
    std::string changed_id;
    if (!text_renderer_->Execute(tag, variables, &changed_id, error)) {
      return false;
    }
    if (changes_message_selection) {
      const std::string& current_message = text_renderer_->current_message();
      if (previous_message != current_message) {
        SyncMessageSurface(previous_message);
      }
      SyncMessageSurface(current_message);
    } else if (!changed_id.empty()) {
      if (command == "backloglayer") {
        const Value* bind = Attribute(tag, "bind");
        const bool unbind =
            bind != nullptr &&
            (bind->ToString().empty() || bind->ToString() == "0");
        if (unbind) {
          DeleteLayerTree(changed_id);
        } else {
          SyncMessageTree(changed_id);
        }
      } else {
        SyncMessageSurface(changed_id);
      }
    }
    const int scenario =
        command == "wait"
            ? static_cast<int>(NumberAttribute(tag, "scenario"))
            : 0;
    if (command == "wait" && (scenario == 1 || scenario == 2) &&
        !changed_id.empty() &&
        text_renderer_->HasActiveTweens(changed_id)) {
      text_tween_wait_id_ = changed_id;
      text_tween_completion_pending_ = false;
    }
    return true;
  }
  if (command == "lyc") return CreateLayer(tag, error);
  // These Japanese command names are native Artemis event-CG primitives,
  // not macros. Keep their source spelling (the script engine preserves it)
  // and emulate them with ordinary renderer layers so all platform variants
  // share the same resource and transition behavior.
  if (command == "イベントcg") return ExecuteEventCg(tag, error);
  if (command == "イベントcg予約") return ExecuteEventCgReserve(tag, error);
  if (command == "anime") return ExecuteAnimation(tag, error);
  if (command == "animedel") {
    // The native registry binds animedel to the same tree deletion path as
    // CommandLydel, not to CommandAnime's mode dispatcher.
    const std::string id = StringAttribute(tag, "id", "0");
    DeleteLayerTree(id);
    text_renderer_->DeleteSurfaceTree(id);
    return true;
  }
  if (command == "lyedit") return EditLayer(tag, error);
  if (command == "lydel" || command == "lydel2") {
    const std::string id = StringAttribute(tag, "id", "0");
    DeleteLayerTree(id);
    text_renderer_->DeleteSurfaceTree(id);
    return true;
  }
  if (command == "lyrename") {
    const std::string id = StringAttribute(tag, "id");
    const std::string to = StringAttribute(tag, "to", StringAttribute(tag, "name"));
    RenameLayerTree(id, to);
    return true;
  }
  if (command == "lyprop") {
    const std::string id = StringAttribute(tag, "id", "0");
    EnsureLayerAncestors(id);
    Layer& layer = layers_[id];
    layer.id = id;
    ApplyProperties(&layer, tag);
    return true;
  }
  if (command == "tweenset") {
    if (!building_tween_sequence_.has_value()) {
      building_tween_sequence_.emplace();
    }
    return true;
  }
  if (command == "/tweenset") {
    if (building_tween_sequence_.has_value()) {
      if (!building_tween_sequence_->queue.empty()) {
        tween_sequences_.push_back(std::move(*building_tween_sequence_));
      }
      building_tween_sequence_.reset();
    }
    return true;
  }
  if (command == "lytween") {
    Tween tween;
    tween.id = StringAttribute(tag, "id", "0");
    tween.property = Lower(StringAttribute(tag, "param"));
    if (tween.property != "left" && tween.property != "top" &&
        tween.property != "alpha" && tween.property != "xscale" &&
        tween.property != "yscale" && tween.property != "rotate") {
      return true;
    }
    tween.from = NumberAttribute(tag, "from");
    tween.to = NumberAttribute(tag, "to");
    const double duration = Attribute(tag, "time") != nullptr
                                ? NumberAttribute(tag, "time")
                                : NumberAttribute(tag, "msec");
    tween.duration_ms = static_cast<uint64_t>(std::max(0.0, duration));
    tween.delay_ms = static_cast<uint64_t>(
        std::max(0.0, NumberAttribute(tag, "delay")));
    tween.loop_delay_ms = static_cast<uint64_t>(
        std::max(0.0, NumberAttribute(tag, "loopdelay")));
    tween.easing = StringAttribute(tag, "ease");
    tween.loop = static_cast<int>(
        Attribute(tag, "loop") != nullptr ? NumberAttribute(tag, "loop")
                                          : NumberAttribute(tag, "repeat"));
    tween.yoyo = static_cast<int>(NumberAttribute(tag, "yoyo"));
    tween.sync = Attribute(tag, "sync") != nullptr &&
                 Attribute(tag, "sync")->ToBoolean();
    tween.delete_layer = !tween.sync && Attribute(tag, "delete") != nullptr &&
                         Attribute(tag, "delete")->ToBoolean();
    tween.has_callback =
        !tween.sync && !tween.delete_layer &&
        (Attribute(tag, "file") != nullptr || Attribute(tag, "label") != nullptr ||
         Attribute(tag, "handler") != nullptr);
    if (tween.has_callback) tween.callback = tag;
    EnsureLayerAncestors(tween.id);
    Layer& layer = layers_[tween.id];
    layer.id = tween.id;
    if (building_tween_sequence_.has_value()) {
      building_tween_sequence_->queue.push_back(std::move(tween));
    } else {
      // CommandLytween writes the initial value immediately for standalone
      // tweens; members of CTweenQueue do so when their turn starts.
      SetProperty(&layer, tween.property, tween.from);
      TweenSequence sequence;
      sequence.queue.push_back(std::move(tween));
      tween_sequences_.push_back(std::move(sequence));
    }
    return true;
  }
  if (command == "lytweendel") {
    const std::string id = StringAttribute(tag, "id");
    for (auto iterator = tween_sequences_.begin();
         iterator != tween_sequences_.end();) {
      const bool matches = std::any_of(
          iterator->queue.begin(), iterator->queue.end(),
          [&](const Tween& tween) {
            return id.empty() || IsDescendant(tween.id, id);
          });
      if (matches) {
        // Native CommandLytweendel calls CTween::Finish rather than Cancel.
        // For a reported CTweenQueue ID this finishes the complete queue.
        FinishSequence(&*iterator);
        iterator = tween_sequences_.erase(iterator);
      } else {
        ++iterator;
      }
    }
    DeleteFinishedTweenLayers();
    return true;
  }
  if (command == "flip") {
    Composite();
    presented_frame_ = frame_;
    transition_completion_pending_ = false;
    return true;
  }
  if (command == "trans") return BeginTransition(tag, error);
  if (command == "clear_all_layer" || command == "reset") {
    layers_.clear();
    event_cg_reservations_.clear();
    intermediate_cache_.clear();
    intermediate_cache_bytes_ = 0;
    image_revisions_.clear();
    hidden_layer_alphas_.clear();
    tween_sequences_.clear();
    building_tween_sequence_.reset();
    tween_completions_.clear();
    pending_tween_deletes_.clear();
    completed_tween_deletes_.clear();
    text_renderer_->Clear();
    glyphs_.clear();
    active_glyph_layer_.clear();
    active_glyph_message_.reset();
    input_waiting_ = false;
    input_page_break_ = false;
    text_tween_wait_id_.reset();
    text_tween_completion_pending_ = false;
    transition_ = StageTransition{};
    transition_completion_pending_ = false;
    if (command == "reset") avoid_surface_.reset();
    MarkFrameDirty();
    Composite();
    presented_frame_ = frame_;
    return true;
  }
  if (command == "var") {
    const std::string system = Lower(StringAttribute(tag, "system"));
    if (text_renderer_->QuerySystemVariable(tag, variables)) return true;
    if (system == "get_layer_info") {
      QueryLayer(tag, variables);
      return true;
    }
    return false;
  }
  // CArtemis dispatches registered native commands to a concrete command
  // implementation. Do not silently accept a command that none of the
  // reconstructed subsystems handled: that would let route tests pass while
  // hiding missing native behavior.
  if (error != nullptr) {
    *error = "unsupported Artemis renderer command: " + tag.name;
  }
  return false;
}

bool ArtemisRenderer::DrainTextTweenCompletion() {
  const bool completed = text_tween_completion_pending_;
  text_tween_completion_pending_ = false;
  return completed;
}

bool ArtemisRenderer::FinishTextTweenWait() {
  if (!text_tween_wait_id_.has_value()) return false;
  const std::string id = *text_tween_wait_id_;
  if (!text_renderer_->FinishActiveTweens(id)) return false;
  SyncMessageSurface(id);
  text_tween_wait_id_.reset();
  text_tween_completion_pending_ = true;
  MarkFrameDirty(false);
  return true;
}

bool ArtemisRenderer::input_text_tween_active() const {
  return text_renderer_->HasActiveTweens(text_renderer_->current_message());
}

bool ArtemisRenderer::FinishInputTextTween() {
  const std::string id = text_renderer_->current_message();
  if (!text_renderer_->FinishActiveTweens(id)) return false;
  SyncMessageSurface(id);
  MarkFrameDirty(false);
  return true;
}

RgbaImage ArtemisRenderer::Resample(const RgbaImage& image, uint32_t width,
                                    uint32_t height) {
  if (width == 0) width = image.width;
  if (height == 0) height = image.height;
  RgbaImage result;
  if (!image.valid() || width == 0 || height == 0 ||
      static_cast<uint64_t>(width) * height * 4u >
          std::numeric_limits<size_t>::max()) {
    return result;
  }
  result.width = width;
  result.height = height;
  // Interpolating premultiplied colour and alpha independently is the
  // correct representation-preserving resample operation.
  result.alpha_premultiplied = image.alpha_premultiplied;
  result.pixels.resize(static_cast<size_t>(width) * height * 4u);
  for (uint32_t y = 0; y < height; ++y) {
    const double source_y = std::clamp(
        (static_cast<double>(y) + 0.5) * image.height / height - 0.5,
        0.0, static_cast<double>(image.height - 1u));
    const uint32_t y0 = static_cast<uint32_t>(std::clamp(
        std::floor(source_y), 0.0, static_cast<double>(image.height - 1u)));
    const uint32_t y1 = std::min<uint32_t>(y0 + 1u, image.height - 1u);
    const double y_fraction = std::clamp(source_y - std::floor(source_y),
                                         0.0, 1.0);
    for (uint32_t x = 0; x < width; ++x) {
      const double source_x = std::clamp(
          (static_cast<double>(x) + 0.5) * image.width / width - 0.5,
          0.0, static_cast<double>(image.width - 1u));
      const uint32_t x0 = static_cast<uint32_t>(std::clamp(
          std::floor(source_x), 0.0, static_cast<double>(image.width - 1u)));
      const uint32_t x1 = std::min<uint32_t>(x0 + 1u, image.width - 1u);
      const double x_fraction = std::clamp(source_x - std::floor(source_x),
                                           0.0, 1.0);
      uint8_t* destination = result.pixels.data() +
          (static_cast<size_t>(y) * width + x) * 4u;
      const uint8_t* top_left = image.pixels.data() +
          (static_cast<size_t>(y0) * image.width + x0) * 4u;
      const uint8_t* top_right = image.pixels.data() +
          (static_cast<size_t>(y0) * image.width + x1) * 4u;
      const uint8_t* bottom_left = image.pixels.data() +
          (static_cast<size_t>(y1) * image.width + x0) * 4u;
      const uint8_t* bottom_right = image.pixels.data() +
          (static_cast<size_t>(y1) * image.width + x1) * 4u;
      for (size_t channel = 0; channel < 4u; ++channel) {
        const double top = top_left[channel] * (1.0 - x_fraction) +
                           top_right[channel] * x_fraction;
        const double bottom = bottom_left[channel] * (1.0 - x_fraction) +
                              bottom_right[channel] * x_fraction;
        destination[channel] = ClampByte(
            top * (1.0 - y_fraction) + bottom * y_fraction);
      }
    }
  }
  result.AnalyzeAlpha();
  return result;
}

bool ArtemisRenderer::EncodePng(const RgbaImage& image,
                                std::vector<uint8_t>* output,
                                std::string* error) {
  if (output == nullptr || !image.valid()) {
    if (error != nullptr) *error = "invalid Artemis PNG image";
    return false;
  }
  png_image png{};
  png.version = PNG_IMAGE_VERSION;
  png.width = image.width;
  png.height = image.height;
  png.format = PNG_FORMAT_RGBA;
  png_alloc_size_t size = 0;
  if (!png_image_write_to_memory(&png, nullptr, &size, 0,
                                 image.pixels.data(), 0, nullptr)) {
    if (error != nullptr) {
      *error = png.message[0] != '\0' ? png.message
                                      : "unable to measure Artemis PNG";
    }
    png_image_free(&png);
    return false;
  }
  output->resize(static_cast<size_t>(size));
  if (!png_image_write_to_memory(&png, output->data(), &size, 0,
                                 image.pixels.data(), 0, nullptr)) {
    if (error != nullptr) {
      *error = png.message[0] != '\0' ? png.message
                                      : "unable to encode Artemis PNG";
    }
    output->clear();
    png_image_free(&png);
    return false;
  }
  output->resize(static_cast<size_t>(size));
  png_image_free(&png);
  return true;
}

bool ArtemisRenderer::EncodeFramePng(uint32_t output_width,
                                     uint32_t output_height,
                                     std::vector<uint8_t>* output,
                                     std::string* error) {
  if (dirty_) Composite();
  RgbaImage image;
  image.width = width_;
  image.height = height_;
  image.pixels = frame_;
  if (output_width != 0 || output_height != 0) {
    image = Resample(image, output_width == 0 ? image.width : output_width,
                     output_height == 0 ? image.height : output_height);
  }
  return EncodePng(image, output, error);
}

void ArtemisRenderer::TakeScreenshot() {
  if (dirty_) Composite();
  auto screenshot = std::make_shared<RgbaImage>();
  screenshot->width = width_;
  screenshot->height = height_;
  screenshot->pixels = frame_;
  screenshot_surface_ = std::move(screenshot);
}

bool ArtemisRenderer::EncodeScreenshotPng(uint32_t output_width,
                                          uint32_t output_height,
                                          std::vector<uint8_t>* output,
                                          std::string* error) {
  if (!screenshot_surface_ || !screenshot_surface_->valid()) {
    if (error != nullptr) *error = "Artemis screenshot has not been taken";
    return false;
  }
  RgbaImage image = *screenshot_surface_;
  if (output_width != 0 || output_height != 0) {
    image = Resample(image, output_width == 0 ? image.width : output_width,
                     output_height == 0 ? image.height : output_height);
  }
  return EncodePng(image, output, error);
}

bool ArtemisRenderer::EncodeLayerPng(const std::string& id,
                                     uint32_t output_width,
                                     uint32_t output_height,
                                     std::vector<uint8_t>* output,
                                     std::string* error) {
  const auto found = layers_.find(id);
  if (found == layers_.end() || !found->second.image ||
      !found->second.image->valid()) {
    if (error != nullptr) *error = "Artemis layer was not found: " + id;
    return false;
  }
  RgbaImage image = *found->second.image;
  if (output_width != 0 || output_height != 0) {
    image = Resample(image, output_width == 0 ? image.width : output_width,
                     output_height == 0 ? image.height : output_height);
  }
  // PNG consumers expect straight RGBA even when the live SDK surface stays
  // premultiplied for efficient stage composition.
  ConvertToStraightAlpha(&image);
  // CPng::Save in main, compatible and compatible-v2 passes ScanLine rows to
  // libpng from height-1 down to zero. GPU screenshots arrive bottom-up from
  // glReadPixels and therefore become upright, while an ordinary layer
  // surface is intentionally written upside down on these native builds.
  const size_t row_bytes = static_cast<size_t>(image.width) * 4u;
  for (uint32_t top = 0, bottom = image.height - 1u; top < bottom;
       ++top, --bottom) {
    auto top_row = image.pixels.begin() +
                   static_cast<std::ptrdiff_t>(top * row_bytes);
    auto bottom_row = image.pixels.begin() +
                      static_cast<std::ptrdiff_t>(bottom * row_bytes);
    std::swap_ranges(top_row, top_row + static_cast<std::ptrdiff_t>(row_bytes),
                     bottom_row);
  }
  return EncodePng(image, output, error);
}

void ArtemisRenderer::SetVideoFrame(const std::string& id,
                                    const std::shared_ptr<RgbaImage>& image,
                                    bool fullscreen) {
  if (id.empty() || !image || !image->valid()) return;
  EnsureLayerAncestors(id);
  const bool inserted = layers_.find(id) == layers_.end();
  Layer& layer = layers_[id];
  layer.id = id;
  if (fullscreen && (image->width != width_ || image->height != height_)) {
    layer.image = std::make_shared<RgbaImage>(Resample(*image, width_, height_));
  } else {
    layer.image = image;
  }
  ++image_revisions_[layer.image.get()];
  layer.source = "__artemis_video__";
  // Native Artemis creates a layer for the first decoded frame and lets
  // subsequent lyprop commands own its transform.  Resetting these fields on
  // every frame makes animated character parts jump back to (0, 0).
  if (inserted || fullscreen) {
    layer.left = 0;
    layer.top = 0;
    layer.visible = true;
  }
  MarkFrameDirty();
}

void ArtemisRenderer::DeleteVideoFrame(const std::string& id) {
  const auto found = layers_.find(id);
  if (found != layers_.end() && found->second.source == "__artemis_video__") {
    layers_.erase(found);
    MarkFrameDirty();
  }
}

void ArtemisRenderer::SetEmoteFrame(
    const std::string& id, const std::shared_ptr<RgbaImage>& image) {
  if (id.empty() || !image || !image->valid()) return;
  const auto found = layers_.find(id);
  if (found != layers_.end() &&
      found->second.source != "__artemis_emote__") {
    DeleteLayerTree(id);
  }
  EnsureLayerAncestors(id);
  const bool inserted = layers_.find(id) == layers_.end();
  Layer& layer = layers_[id];
  layer.id = id;
  if (layer.source == "__artemis_emote__" && layer.image &&
      layer.image.get() != image.get()) {
    image_revisions_.erase(layer.image.get());
  }
  layer.image = image;
  layer.gpu_frame = {};
  layer.gpu_previous_frame = {};
  layer.gpu_player_generation = 0;
  layer.gpu_crossfade_elapsed_ms = 0;
  layer.gpu_crossfade_duration_ms = 0;
  ++image_revisions_[layer.image.get()];
  layer.source = "__artemis_emote__";
  if (inserted) {
    layer.left = 0;
    layer.top = 0;
    layer.visible = true;
  }
  MarkEmoteFrameDirty(layer);
}

void ArtemisRenderer::SetEmoteGpuFrame(const std::string& id,
                                       ArtemisEmoteGpuFrame frame,
                                       uint64_t player_generation) {
  if (id.empty() || !frame.valid()) return;
  const auto found = layers_.find(id);
  if (found != layers_.end() &&
      found->second.source != "__artemis_emote__") {
    DeleteLayerTree(id);
  }
  EnsureLayerAncestors(id);
  const bool inserted = layers_.find(id) == layers_.end();
  Layer& layer = layers_[id];
  const bool player_replaced =
      player_generation != 0 && layer.gpu_player_generation != 0 &&
      player_generation != layer.gpu_player_generation;
  ArtemisEmoteGpuFrame previous_frame;
  if (player_replaced) {
    const double progress = layer.gpu_crossfade_duration_ms == 0
        ? 1.0
        : std::clamp(
              static_cast<double>(layer.gpu_crossfade_elapsed_ms) /
                  layer.gpu_crossfade_duration_ms,
              0.0, 1.0);
    previous_frame = progress < 0.5 && layer.gpu_previous_frame.valid()
        ? layer.gpu_previous_frame
        : layer.gpu_frame;
  } else if (player_generation != 0 &&
             layer.gpu_player_generation == 0 &&
             !layer.gpu_frame.valid() &&
             (surface_barrier_stage_active_ || transition_.active)) {
    // The script commonly deletes the old layer immediately before creating
    // its same-id replacement. The last complete GPU plan still owns that
    // texture, so use it as the fade source instead of flashing transparent.
    float strongest_opacity = -1.0f;
    for (const ArtemisGpuCompositionEntry& entry : gpu_plan_cache_.entries) {
      if (entry.source_layer_id == id && entry.gpu_frame.valid() &&
          entry.opacity > strongest_opacity) {
        previous_frame = entry.gpu_frame;
        strongest_opacity = entry.opacity;
      }
    }
  }
  const ArtemisEmoteFrameMetadata previous_metadata =
      layer.gpu_frame.metadata;
  const bool previous_flipped_y = layer.gpu_frame.flipped_y;
  const bool metadata_changed =
      !layer.gpu_frame.valid() ||
      previous_metadata.canvas_width != frame.metadata.canvas_width ||
      previous_metadata.canvas_height != frame.metadata.canvas_height ||
      previous_metadata.frame_left != frame.metadata.frame_left ||
      previous_metadata.frame_top != frame.metadata.frame_top ||
      previous_metadata.frame_width != frame.metadata.frame_width ||
      previous_metadata.frame_height != frame.metadata.frame_height ||
      previous_metadata.texture_width != frame.metadata.texture_width ||
      previous_metadata.texture_height != frame.metadata.texture_height ||
      previous_flipped_y != frame.flipped_y;
  layer.id = id;
  layer.source = "__artemis_emote__";
  layer.gpu_frame = std::move(frame);
  if (player_generation != 0) {
    layer.gpu_player_generation = player_generation;
  }
  const bool crossfade_started =
      previous_frame.valid() &&
      previous_frame.texture != layer.gpu_frame.texture;
  if (crossfade_started) {
    layer.gpu_previous_frame = std::move(previous_frame);
    layer.gpu_crossfade_elapsed_ms = 0;
    layer.gpu_crossfade_duration_ms = 120;
  }
  if (inserted) {
    layer.left = 0;
    layer.top = 0;
    layer.visible = true;
  }
  // A same-player, same-geometry SDK frame lives only in the GPU composition
  // plan. Rebuilding the CPU stage for it paints no E-mote pixels, yet costs a
  // full 1080p layer walk on every animation tick. Advance the visible frame
  // serial so the cached plan refreshes its external texture, and reserve a
  // CPU recomposite for structural changes or a replacement crossfade.
  if (inserted || metadata_changed || crossfade_started) {
    MarkFrameDirty(true);
  } else {
    ++frame_serial_;
  }
}

bool ArtemisRenderer::CanPresentGpuEmote(const std::string& id) const {
  return GpuEmoteRejectReason(id).empty();
}

bool ArtemisRenderer::ComputeEmoteGpuTargetSize(
    const std::string& id, uint32_t logical_width, uint32_t logical_height,
    uint32_t* target_width, uint32_t* target_height) const {
  if (target_width == nullptr || target_height == nullptr ||
      logical_width == 0 || logical_height == 0 ||
      !CanPresentGpuEmote(id)) {
    return false;
  }
  const auto found = layers_.find(id);
  if (found == layers_.end()) return false;
  Matrix world;
  double inherited_alpha = 1.0;
  bool inherited_visible = true;
  if (!ImageWorldTransform(found->second, &world, &inherited_alpha,
                           &inherited_visible) ||
      !inherited_visible || inherited_alpha <= 0.0) {
    return false;
  }

  // A texture axis only needs as many samples as that logical axis occupies
  // on the final Artemis stage. Use vector length rather than an axis-aligned
  // bounding box so rotation does not inflate both dimensions, and never
  // render more pixels than the logical crop or the final stage can expose.
  const double x_scale = std::hypot(world.a, world.b);
  const double y_scale = std::hypot(world.c, world.d);
  if (!std::isfinite(x_scale) || !std::isfinite(y_scale) ||
      x_scale <= 0.0 || y_scale <= 0.0) {
    return false;
  }
  const double desired_width = logical_width * x_scale;
  const double desired_height = logical_height * y_scale;
  // If either axis exceeds the stage, reduce both axes by the same factor.
  // Independent clamps change the raster aspect ratio and can horizontally
  // squeeze a character whose authored canvas is especially tall.
  const double cap = std::min(
      {1.0, static_cast<double>(width_) / desired_width,
       static_cast<double>(height_) / desired_height});
  *target_width = std::max<uint32_t>(
      1u, static_cast<uint32_t>(std::ceil(desired_width * cap)));
  *target_height = std::max<uint32_t>(
      1u, static_cast<uint32_t>(std::ceil(desired_height * cap)));
  return true;
}

bool ArtemisRenderer::CanFlattenGpuIntermediate(const Layer& layer) const {
  if (layer.intermediate_render == 0) return true;
  // Artemis uses intermediate_render without a mask as a transparent
  // grouping surface.  With full opacity its source-over result is identical
  // to replaying the descendants directly in natural layer order.  This is
  // the common E-mote stage layout and lets the imported SDK texture stay on
  // the GPU.  A group mask or partial group opacity must retain the CPU
  // fallback until the GPU plan can express a post-composite group operation.
  return (!layer.intermediate_render_mask ||
          !layer.intermediate_render_mask->valid()) &&
         layer.alpha == 255u && layer.visible && !layer.mask &&
         layer.shader.empty() && !layer.negative && !layer.grayscale &&
         layer.color_multiply == 0xffffffffu &&
         layer.blend == BlendMode::kNormal;
}

std::string ArtemisRenderer::GpuEmoteRejectReason(
    const std::string& id) const {
  const auto found = layers_.find(id);
  if (found == layers_.end()) return "missing";
  if (found->second.source != "__artemis_emote__") return "not_emote";
  const Layer& layer = found->second;
  if (layer.intermediate_render != 0) return "intermediate";
  if (layer.mask) return "mask";
  if (!layer.shader.empty()) return "shader";
  if (layer.negative) return "negative";
  if (layer.grayscale) return "grayscale";
  if (layer.color_multiply != 0xffffffffu) return "color_multiply";
  if (layer.blend != BlendMode::kNormal) return "blend";
  std::string parent = ParentId(id);
  while (!parent.empty()) {
    const auto ancestor = layers_.find(parent);
    if (ancestor != layers_.end() &&
        !CanFlattenGpuIntermediate(ancestor->second)) {
      return "parent_intermediate:" + parent;
    }
    parent = ParentId(parent);
  }
  return {};
}

std::string ArtemisRenderer::gpu_emote_reject_summary() const {
  std::string summary;
  for (const auto& item : layers_) {
    if (item.second.source != "__artemis_emote__") continue;
    const std::string reason = GpuEmoteRejectReason(item.first);
    if (reason.empty()) continue;
    if (!summary.empty()) summary += ';';
    summary += item.first + '=' + reason;
  }
  return summary.empty() ? "none" : summary;
}

size_t ArtemisRenderer::gpu_emote_frame_count() const {
  return static_cast<size_t>(std::count_if(
      layers_.begin(), layers_.end(), [](const auto& item) {
        return item.second.gpu_frame.valid();
      }));
}

bool ArtemisRenderer::BuildGpuCompositionPlan(
    ArtemisGpuCompositionPlan* plan) {
  gpu_plan_reject_reason_.clear();
  if (plan == nullptr || width_ == 0 || height_ == 0 ||
      avoid_surface_ != nullptr || native_dialog_.active) {
    gpu_plan_reject_reason_ = "presentation_state";
    return false;
  }
  if (gpu_plan_structure_dirty_ ||
      gpu_plan_cache_revision_ != gpu_plan_structure_revision_) {
    const uint64_t fingerprint = GpuPlanStructureFingerprint();
    // Artemis scripts frequently create, move, and restore temporary layers
    // several times inside one command tick. Compare the final scene with the
    // last presented scene instead of invalidating the plan for every
    // intermediate mutation.
    if (gpu_plan_structure_dirty_ &&
        gpu_plan_structure_fingerprint_ != 0 &&
        fingerprint != gpu_plan_structure_fingerprint_) {
      ++gpu_plan_structure_revision_;
    }
    gpu_plan_structure_fingerprint_ = fingerprint;
    gpu_plan_structure_dirty_ = false;
  }
  if (transition_.active || surface_barrier_stage_active_) {
    // A GPU E-mote layer has no CPU pixels in frame_. During an Artemis
    // transition or an asynchronous surface barrier, falling back to frame_
    // therefore presents the background by itself and makes every character
    // disappear for a frame. Keep the last complete composition plan visible
    // until the replacement layer tree can be published atomically.
    if (gpu_plan_cache_.width != width_ ||
        gpu_plan_cache_.height != height_ ||
        gpu_plan_cache_.entries.empty()) {
      gpu_plan_reject_reason_ = "transition_without_cached_plan";
      return false;
    }

    // A transition may begin after the script has retired its final E-mote
    // layer (for example when moving from a standing character to an event
    // CG). The cached plan still owns that SDK texture, but there is no live
    // GPU layer waiting to replace it. Holding the plan in that state draws
    // the retired character above the CPU transition and repeatedly brings
    // it back as later transition frames are published. Keep the atomic
    // partial-replacement behavior below only while at least one cached GPU
    // layer is still represented by a live GPU frame.
    const bool has_live_cached_gpu_layer = std::any_of(
        gpu_plan_cache_.entries.begin(), gpu_plan_cache_.entries.end(),
        [&](const ArtemisGpuCompositionEntry& entry) {
          if (!entry.gpu_frame.valid() || entry.source_layer_id.empty()) {
            return false;
          }
          const auto found = layers_.find(entry.source_layer_id);
          return found != layers_.end() && found->second.gpu_frame.valid();
        });
    // A replacement E-mote layer is installed before its first shared GPU
    // frame is ready. During that short window the old cached plan is still
    // the only complete image; falling back to frame_ exposes the writable
    // stage (usually the model's default pose) and produces a visible flash.
    // Keep the cache while a new E-mote identity is present, but still retire
    // it when the final character layer was actually deleted (for example an
    // event CG transition).
    const bool has_pending_emote_layer = std::any_of(
        layers_.begin(), layers_.end(), [](const auto& item) {
          return item.second.source == "__artemis_emote__" &&
                 !item.second.gpu_frame.valid();
        });
    // A face-difference command may retire one E-mote id and publish a new
    // id in the same script batch. The replacement can already own a live
    // GPU frame by the time the transition is sampled, but it still cannot
    // refresh the cached entries whose ids were retired. Keep the last
    // complete plan for that case and let the first post-transition build
    // publish the new layer tree atomically.
    const bool has_live_emote_layer = std::any_of(
        layers_.begin(), layers_.end(), [](const auto& item) {
          return item.second.source == "__artemis_emote__" &&
                 item.second.gpu_frame.valid();
        });
    if (!has_live_cached_gpu_layer && !has_pending_emote_layer &&
        !has_live_emote_layer) {
      gpu_plan_cache_revision_ = 0;
      gpu_plan_reject_reason_ = "transition_without_live_gpu_frame";
      return false;
    }

    // Advance the held characters only when every cached GPU layer already
    // has a replacement. This avoids mixing three new characters with one
    // missing/initializing character while still allowing E-mote motion to
    // continue across a longer transition.
    ArtemisGpuCompositionPlan held = gpu_plan_cache_;
    bool complete_gpu_refresh = true;
    for (ArtemisGpuCompositionEntry& entry : held.entries) {
      if (!entry.gpu_frame.valid() || entry.source_layer_id.empty()) continue;
      const auto found = layers_.find(entry.source_layer_id);
      if (found == layers_.end() || !found->second.gpu_frame.valid()) {
        complete_gpu_refresh = false;
        break;
      }
      const Layer& layer = found->second;
      if (layer.gpu_previous_frame.valid()) {
        complete_gpu_refresh = false;
        break;
      }
      if (entry.gpu_crossfade_previous) {
        if (!layer.gpu_previous_frame.valid()) {
          complete_gpu_refresh = false;
          break;
        }
        entry.gpu_frame = layer.gpu_previous_frame;
      } else {
        entry.gpu_frame = layer.gpu_frame;
      }
    }
    if (complete_gpu_refresh) gpu_plan_cache_ = held;
    held = gpu_plan_cache_;
    held.frame_serial = frame_serial();
    *plan = std::move(held);
    return true;
  }
  if (gpu_plan_cache_revision_ == gpu_plan_structure_revision_ &&
      gpu_plan_cache_.width == width_ && gpu_plan_cache_.height == height_ &&
      !gpu_plan_cache_.entries.empty()) {
    for (ArtemisGpuCompositionEntry& entry : gpu_plan_cache_.entries) {
      if (entry.source_layer_id.empty()) continue;
      const auto found = layers_.find(entry.source_layer_id);
      if (found == layers_.end()) {
        gpu_plan_cache_revision_ = 0;
        break;
      }
      const Layer& layer = found->second;
      if (entry.gpu_frame.valid()) {
        const ArtemisEmoteGpuFrame& dynamic_frame =
            entry.gpu_crossfade_previous
                ? layer.gpu_previous_frame : layer.gpu_frame;
        if (!dynamic_frame.valid()) {
          gpu_plan_cache_revision_ = 0;
          break;
        }
        entry.gpu_frame = dynamic_frame;
        if (layer.gpu_previous_frame.valid() &&
            layer.gpu_crossfade_duration_ms != 0) {
          const double linear_progress = std::clamp(
              static_cast<double>(layer.gpu_crossfade_elapsed_ms) /
                  layer.gpu_crossfade_duration_ms,
              0.0, 1.0);
          const double progress = linear_progress * linear_progress *
                                  (3.0 - 2.0 * linear_progress);
          entry.opacity = static_cast<float>(
              entry.base_opacity *
              (entry.gpu_crossfade_previous ? 1.0 - progress : 1.0));
        } else {
          entry.opacity = entry.base_opacity;
        }
      } else {
        if (!layer.image || !layer.image->valid()) {
          gpu_plan_cache_revision_ = 0;
          break;
        }
        entry.cpu_image = layer.image;
        const uintptr_t image_pointer =
            reinterpret_cast<uintptr_t>(layer.image.get());
        const auto revision = image_revisions_.find(layer.image.get());
        const uint64_t image_revision = revision == image_revisions_.end()
            ? 0u : revision->second;
        entry.cpu_texture_revision =
            static_cast<uint64_t>(image_pointer) ^
            (image_revision + 0x9e3779b97f4a7c15ull +
             (static_cast<uint64_t>(image_pointer) << 6u) +
             (static_cast<uint64_t>(image_pointer) >> 2u));
      }
    }
    if (gpu_plan_cache_revision_ == gpu_plan_structure_revision_) {
      gpu_plan_cache_.frame_serial = frame_serial_;
      *plan = gpu_plan_cache_;
      return true;
    }
  }
  std::vector<const Layer*> ordered;
  ordered.reserve(layers_.size());
  bool has_gpu_frame = false;
  for (const auto& item : layers_) {
    ordered.push_back(&item.second);
    has_gpu_frame = has_gpu_frame || item.second.gpu_frame.valid();
  }
  if (!has_gpu_frame) {
    gpu_plan_reject_reason_ = "no_gpu_frame";
    return false;
  }
  std::sort(ordered.begin(), ordered.end(),
            [this](const Layer* left, const Layer* right) {
              return LayerStackLess(left, right);
            });

  ArtemisGpuCompositionPlan built;
  built.width = width_;
  built.height = height_;
  built.frame_serial = frame_serial_;
  std::shared_ptr<RgbaImage> cpu_segment;
  RenderTarget cpu_target;
  bool cpu_has_content = false;
  std::vector<const Layer*> cpu_segment_layers;
  uint64_t cpu_cache_key = 1469598103934665603ull;
  const auto mix_cpu_key = [&](uint64_t value) {
    cpu_cache_key ^= value;
    cpu_cache_key *= 1099511628211ull;
  };
  mix_cpu_key(width_);
  mix_cpu_key(height_);
  const auto ensure_cpu_segment = [&]() {
    if (cpu_segment) return;
    if (!cpu_has_content) return;
    cpu_segment = std::make_shared<RgbaImage>();
    cpu_segment->width = width_;
    cpu_segment->height = height_;
    cpu_segment->pixels.assign(
        static_cast<size_t>(width_) * height_ * 4u, 0u);
    cpu_target = RenderTarget{&cpu_segment->pixels, 0, 0, width_, height_};
  };
  const auto flush_cpu_segment = [&]() {
    if (!cpu_has_content) {
      cpu_segment.reset();
      cpu_segment_layers.clear();
      cpu_has_content = false;
      return;
    }
    auto cached_segment = gpu_cpu_segment_cache_.find(cpu_cache_key);
    if (cached_segment != gpu_cpu_segment_cache_.end() &&
        cached_segment->second.image &&
        cached_segment->second.image->valid()) {
      cached_segment->second.last_used = ++gpu_cpu_segment_cache_clock_;
      ArtemisGpuCompositionEntry entry;
      entry.cpu_image = cached_segment->second.image;
      entry.cpu_cache_key = cpu_cache_key;
      entry.cpu_texture_key = cpu_cache_key;
      entry.cpu_texture_revision = cpu_cache_key;
      entry.destination = cached_segment->second.destination;
      entry.source = cached_segment->second.source;
      entry.clip_left = cached_segment->second.clip_left;
      entry.clip_top = cached_segment->second.clip_top;
      entry.clip_right = cached_segment->second.clip_right;
      entry.clip_bottom = cached_segment->second.clip_bottom;
      built.entries.push_back(std::move(entry));
      cpu_segment.reset();
      cpu_segment_layers.clear();
      cpu_has_content = false;
      cpu_cache_key = 1469598103934665603ull;
      mix_cpu_key(width_);
      mix_cpu_key(height_);
      return;
    }
    ensure_cpu_segment();
    if (!cpu_segment) return;
    for (const Layer* layer : cpu_segment_layers) {
      if (layer->intermediate_render != 0) {
        CompositeIntermediate(*layer, ordered, cpu_target, 1.0);
      } else {
        CompositeLayer(*layer, cpu_target);
      }
    }
    cpu_segment->AnalyzeAlpha();
    if (cpu_segment->alpha_bounds_known &&
        cpu_segment->alpha_right <= cpu_segment->alpha_left) {
      cpu_segment.reset();
      cpu_segment_layers.clear();
      cpu_has_content = false;
      cpu_cache_key = 1469598103934665603ull;
      mix_cpu_key(width_);
      mix_cpu_key(height_);
      return;
    }
    const uint32_t left = cpu_segment->alpha_bounds_known
        ? cpu_segment->alpha_left : 0u;
    const uint32_t top = cpu_segment->alpha_bounds_known
        ? cpu_segment->alpha_top : 0u;
    const uint32_t right = cpu_segment->alpha_bounds_known
        ? cpu_segment->alpha_right : cpu_segment->width;
    const uint32_t bottom = cpu_segment->alpha_bounds_known
        ? cpu_segment->alpha_bottom : cpu_segment->height;
    const uint32_t cropped_width = right - left;
    const uint32_t cropped_height = bottom - top;
    if (left != 0u || top != 0u || right != cpu_segment->width ||
        bottom != cpu_segment->height) {
      auto cropped = std::make_shared<RgbaImage>();
      cropped->width = cropped_width;
      cropped->height = cropped_height;
      cropped->canvas_width = width_;
      cropped->canvas_height = height_;
      cropped->origin_x = left;
      cropped->origin_y = top;
      cropped->alpha_bounds_known = true;
      cropped->alpha_opaque = cpu_segment->alpha_opaque;
      cropped->alpha_premultiplied = cpu_segment->alpha_premultiplied;
      cropped->alpha_right = cropped_width;
      cropped->alpha_bottom = cropped_height;
      cropped->pixels.resize(
          static_cast<size_t>(cropped_width) * cropped_height * 4u);
      const size_t source_stride = static_cast<size_t>(width_) * 4u;
      const size_t cropped_stride = static_cast<size_t>(cropped_width) * 4u;
      for (uint32_t y = 0; y < cropped_height; ++y) {
        std::memcpy(cropped->pixels.data() +
                        static_cast<size_t>(y) * cropped_stride,
                    cpu_segment->pixels.data() +
                        static_cast<size_t>(top + y) * source_stride +
                        static_cast<size_t>(left) * 4u,
                    cropped_stride);
      }
      cpu_segment = std::move(cropped);
    }
    ArtemisGpuCompositionEntry entry;
    entry.cpu_image = std::move(cpu_segment);
    entry.cpu_cache_key = cpu_cache_key;
    entry.cpu_texture_key = cpu_cache_key;
    entry.cpu_texture_revision = cpu_cache_key;
    entry.destination = {{{static_cast<double>(left),
                           static_cast<double>(top)},
                          {static_cast<double>(right),
                           static_cast<double>(top)},
                          {static_cast<double>(left),
                           static_cast<double>(bottom)},
                          {static_cast<double>(right),
                           static_cast<double>(top)},
                          {static_cast<double>(left),
                           static_cast<double>(bottom)},
                          {static_cast<double>(right),
                           static_cast<double>(bottom)}}};
    entry.source = {{{0.0, 0.0},
                     {static_cast<double>(cropped_width), 0.0},
                     {0.0, static_cast<double>(cropped_height)},
                     {static_cast<double>(cropped_width), 0.0},
                     {0.0, static_cast<double>(cropped_height)},
                     {static_cast<double>(cropped_width),
                      static_cast<double>(cropped_height)}}};
    entry.clip_left = static_cast<int>(left);
    entry.clip_top = static_cast<int>(top);
    entry.clip_right = static_cast<int>(right);
    entry.clip_bottom = static_cast<int>(bottom);
    GpuCpuSegmentCache cache;
    cache.image = entry.cpu_image;
    cache.destination = entry.destination;
    cache.source = entry.source;
    cache.clip_left = entry.clip_left;
    cache.clip_top = entry.clip_top;
    cache.clip_right = entry.clip_right;
    cache.clip_bottom = entry.clip_bottom;
    cache.last_used = ++gpu_cpu_segment_cache_clock_;
    gpu_cpu_segment_cache_.insert_or_assign(entry.cpu_cache_key,
                                            std::move(cache));
    built.entries.push_back(std::move(entry));
    cpu_segment_layers.clear();
    cpu_has_content = false;
    cpu_cache_key = 1469598103934665603ull;
    mix_cpu_key(width_);
    mix_cpu_key(height_);
  };
  const auto append_gpu_layer = [&](
      const Layer& layer, const ArtemisEmoteGpuFrame& gpu_frame,
      double opacity_scale, bool crossfade_previous) -> bool {
    if (!CanPresentGpuEmote(layer.id)) return false;
    Matrix world;
    double inherited_alpha = 1.0;
    bool inherited_visible = true;
    if (!ImageWorldTransform(layer, &world, &inherited_alpha,
                             &inherited_visible)) {
      return false;
    }
    if (!inherited_visible || inherited_alpha <= 0.0) return true;
    const ArtemisEmoteFrameMetadata& metadata = gpu_frame.metadata;
    const double source_left = layer.has_clip ? layer.clip_left : 0.0;
    const double source_top = layer.has_clip ? layer.clip_top : 0.0;
    // A cropped SDK texture still represents a rectangle inside the full
    // Artemis surface.  Match CompositeLayer's RgbaImage canvas semantics:
    // the default visible rectangle is the full logical stage, not the crop
    // texture's local dimensions.  Using frame_width/frame_height here makes
    // frame_left/frame_top act like an implicit clip extent and moves or
    // truncates a character as soon as it switches from the first CPU frame
    // to the shared GPU frame.
    const uint32_t canvas_width = metadata.canvas_width != 0u
        ? metadata.canvas_width : width_;
    const uint32_t canvas_height = metadata.canvas_height != 0u
        ? metadata.canvas_height : height_;
    const double visible_width = layer.has_clip
        ? layer.clip_width : static_cast<double>(canvas_width);
    const double visible_height = layer.has_clip
        ? layer.clip_height : static_cast<double>(canvas_height);
    const double available_left = std::max(
        source_left, static_cast<double>(metadata.frame_left));
    const double available_top = std::max(
        source_top, static_cast<double>(metadata.frame_top));
    const double available_right = std::min(
        source_left + visible_width,
        static_cast<double>(metadata.frame_left + metadata.frame_width));
    const double available_bottom = std::min(
        source_top + visible_height,
        static_cast<double>(metadata.frame_top + metadata.frame_height));
    if (available_right <= available_left ||
        available_bottom <= available_top) {
      return true;
    }
    const double local_left = available_left - source_left;
    const double local_top = available_top - source_top;
    const double local_right = available_right - source_left;
    const double local_bottom = available_bottom - source_top;
    const auto top_left = TransformPoint(world, local_left, local_top);
    const auto top_right = TransformPoint(world, local_right, local_top);
    const auto bottom_left = TransformPoint(world, local_left, local_bottom);
    const auto bottom_right = TransformPoint(world, local_right, local_bottom);
    const double texture_scale_x =
        static_cast<double>(metadata.texture_width != 0u
                                ? metadata.texture_width
                                : metadata.frame_width) /
        std::max<double>(1.0, metadata.frame_width);
    const double texture_scale_y =
        static_cast<double>(metadata.texture_height != 0u
                                ? metadata.texture_height
                                : metadata.frame_height) /
        std::max<double>(1.0, metadata.frame_height);
    const double texture_left =
        (available_left - metadata.frame_left) * texture_scale_x;
    const double texture_right =
        (available_right - metadata.frame_left) * texture_scale_x;
    double texture_top =
        (available_top - metadata.frame_top) * texture_scale_y;
    double texture_bottom =
        (available_bottom - metadata.frame_top) * texture_scale_y;
    if (gpu_frame.flipped_y) {
      const double physical_height = metadata.texture_height != 0u
          ? metadata.texture_height : metadata.frame_height;
      texture_top = physical_height - texture_top;
      texture_bottom = physical_height - texture_bottom;
    }
    ArtemisGpuCompositionEntry entry;
    entry.source_layer_id = layer.id;
    entry.gpu_frame = gpu_frame;
    entry.gpu_crossfade_previous = crossfade_previous;
    entry.destination = {{{top_left.first, top_left.second},
                          {top_right.first, top_right.second},
                          {bottom_left.first, bottom_left.second},
                          {top_right.first, top_right.second},
                          {bottom_left.first, bottom_left.second},
                          {bottom_right.first, bottom_right.second}}};
    entry.source = {{{texture_left, texture_top},
                     {texture_right, texture_top},
                     {texture_left, texture_bottom},
                     {texture_right, texture_top},
                     {texture_left, texture_bottom},
                     {texture_right, texture_bottom}}};
    const double minimum_x = std::min(
        std::min(top_left.first, top_right.first),
        std::min(bottom_left.first, bottom_right.first));
    const double minimum_y = std::min(
        std::min(top_left.second, top_right.second),
        std::min(bottom_left.second, bottom_right.second));
    const double maximum_x = std::max(
        std::max(top_left.first, top_right.first),
        std::max(bottom_left.first, bottom_right.first));
    const double maximum_y = std::max(
        std::max(top_left.second, top_right.second),
        std::max(bottom_left.second, bottom_right.second));
    entry.clip_left = std::max(0, static_cast<int>(std::floor(minimum_x)));
    entry.clip_top = std::max(0, static_cast<int>(std::floor(minimum_y)));
    entry.clip_right = std::min(
        static_cast<int>(width_), static_cast<int>(std::ceil(maximum_x)));
    entry.clip_bottom = std::min(
        static_cast<int>(height_), static_cast<int>(std::ceil(maximum_y)));
    entry.base_opacity = static_cast<float>(
        std::clamp(inherited_alpha, 0.0, 1.0));
    entry.opacity = static_cast<float>(
        entry.base_opacity * std::clamp(opacity_scale, 0.0, 1.0));
    if (entry.clip_right > entry.clip_left &&
        entry.clip_bottom > entry.clip_top) {
      built.entries.push_back(std::move(entry));
    }
    return true;
  };
  const auto append_mutable_cpu_layer = [&](const Layer& layer) -> bool {
    // Hidden message surfaces do not contribute pixels. Artemis keeps old
    // layered choice/message surfaces alive after switching the active
    // message target, so treating one as an unsupported drawable would make
    // the complete GPU E-mote plan fall back to the CPU path.
    if (!layer.visible || layer.alpha == 0) return true;
    if (!layer.image || !layer.image->valid() ||
        layer.intermediate_render != 0 || layer.mask ||
        !layer.shader.empty() || layer.negative || layer.grayscale ||
        layer.color_multiply != 0xffffffffu ||
        layer.blend != BlendMode::kNormal) {
      return false;
    }
    Matrix world;
    double inherited_alpha = 1.0;
    bool inherited_visible = true;
    if (!ImageWorldTransform(layer, &world, &inherited_alpha,
                             &inherited_visible)) {
      return false;
    }
    if (!inherited_visible || inherited_alpha <= 0.0) return true;

    const RgbaImage& image = *layer.image;
    const uint32_t canvas_width = image.canvas_width != 0u
        ? image.canvas_width : image.width;
    const uint32_t canvas_height = image.canvas_height != 0u
        ? image.canvas_height : image.height;
    const double source_left = layer.has_clip ? layer.clip_left : 0.0;
    const double source_top = layer.has_clip ? layer.clip_top : 0.0;
    const double visible_width = layer.has_clip
        ? layer.clip_width : static_cast<double>(canvas_width);
    const double visible_height = layer.has_clip
        ? layer.clip_height : static_cast<double>(canvas_height);
    const double available_left = std::max(
        source_left, static_cast<double>(image.origin_x));
    const double available_top = std::max(
        source_top, static_cast<double>(image.origin_y));
    const double available_right = std::min(
        source_left + visible_width,
        static_cast<double>(image.origin_x + image.width));
    const double available_bottom = std::min(
        source_top + visible_height,
        static_cast<double>(image.origin_y + image.height));
    if (available_right <= available_left ||
        available_bottom <= available_top) {
      return true;
    }

    const double local_left = available_left - source_left;
    const double local_top = available_top - source_top;
    const double local_right = available_right - source_left;
    const double local_bottom = available_bottom - source_top;
    const auto top_left = TransformPoint(world, local_left, local_top);
    const auto top_right = TransformPoint(world, local_right, local_top);
    const auto bottom_left = TransformPoint(world, local_left, local_bottom);
    const auto bottom_right = TransformPoint(world, local_right, local_bottom);

    ArtemisGpuCompositionEntry entry;
    entry.source_layer_id = layer.id;
    entry.cpu_image = layer.image;
    entry.cpu_cache_key = LayerCompositionFingerprint(layer);
    uint64_t texture_key = 1469598103934665603ull;
    for (const unsigned char byte : layer.id) {
      texture_key ^= byte;
      texture_key *= 1099511628211ull;
    }
    // Reserve the high-bit namespace for mutable layer identities so it can
    // never collide with an ordinary content-addressed CPU segment.
    entry.cpu_texture_key = texture_key | (uint64_t{1} << 63u);
    const uintptr_t image_pointer =
        reinterpret_cast<uintptr_t>(layer.image.get());
    const auto revision = image_revisions_.find(layer.image.get());
    const uint64_t image_revision = revision == image_revisions_.end()
        ? 0u : revision->second;
    entry.cpu_texture_revision =
        static_cast<uint64_t>(image_pointer) ^
        (image_revision + 0x9e3779b97f4a7c15ull +
         (static_cast<uint64_t>(image_pointer) << 6u) +
         (static_cast<uint64_t>(image_pointer) >> 2u));
    entry.destination = {{{top_left.first, top_left.second},
                          {top_right.first, top_right.second},
                          {bottom_left.first, bottom_left.second},
                          {top_right.first, top_right.second},
                          {bottom_left.first, bottom_left.second},
                          {bottom_right.first, bottom_right.second}}};
    const double texture_left =
        available_left - static_cast<double>(image.origin_x);
    const double texture_top =
        available_top - static_cast<double>(image.origin_y);
    const double texture_right =
        available_right - static_cast<double>(image.origin_x);
    const double texture_bottom =
        available_bottom - static_cast<double>(image.origin_y);
    entry.source = {{{texture_left, texture_top},
                     {texture_right, texture_top},
                     {texture_left, texture_bottom},
                     {texture_right, texture_top},
                     {texture_left, texture_bottom},
                     {texture_right, texture_bottom}}};
    const double minimum_x = std::min(
        std::min(top_left.first, top_right.first),
        std::min(bottom_left.first, bottom_right.first));
    const double minimum_y = std::min(
        std::min(top_left.second, top_right.second),
        std::min(bottom_left.second, bottom_right.second));
    const double maximum_x = std::max(
        std::max(top_left.first, top_right.first),
        std::max(bottom_left.first, bottom_right.first));
    const double maximum_y = std::max(
        std::max(top_left.second, top_right.second),
        std::max(bottom_left.second, bottom_right.second));
    entry.clip_left = std::max(0, static_cast<int>(std::floor(minimum_x)));
    entry.clip_top = std::max(0, static_cast<int>(std::floor(minimum_y)));
    entry.clip_right = std::min(
        static_cast<int>(width_), static_cast<int>(std::ceil(maximum_x)));
    entry.clip_bottom = std::min(
        static_cast<int>(height_), static_cast<int>(std::ceil(maximum_y)));
    entry.base_opacity = static_cast<float>(
        std::clamp(inherited_alpha, 0.0, 1.0));
    entry.opacity = entry.base_opacity;
    if (entry.clip_right > entry.clip_left &&
        entry.clip_bottom > entry.clip_top) {
      built.entries.push_back(std::move(entry));
    }
    return true;
  };

  std::string intermediate_subtree;
  for (const Layer* layer : ordered) {
    if (layer->source == "__artemis_message__" &&
        text_renderer_->IsSurfaceLayered(layer->id) &&
        layer->intermediate_render == 0 && !layer->mask &&
        layer->shader.empty() && !layer->negative && !layer->grayscale &&
        layer->color_multiply == 0xffffffffu &&
        layer->blend == BlendMode::kNormal) {
      // Surface-layered message glyphs still change every reveal frame, but
      // they do not need to invalidate and rebuild the static scene segment.
      // Keep their authored z-order and upload only this small mutable layer.
      flush_cpu_segment();
      if (!append_mutable_cpu_layer(*layer)) {
        gpu_plan_reject_reason_ = "layered_message:" + layer->id;
        return false;
      }
      continue;
    }
    if (layer->source == "__artemis_message__" &&
        !text_renderer_->IsSurfaceLayered(layer->id)) {
      continue;
    }
    if (!intermediate_subtree.empty()) {
      if (IsDescendant(layer->id, intermediate_subtree)) continue;
      intermediate_subtree.clear();
    }
    if (layer->gpu_frame.valid()) {
      flush_cpu_segment();
      const double linear_crossfade_progress =
          layer->gpu_previous_frame.valid() &&
                  layer->gpu_crossfade_duration_ms != 0
              ? std::clamp(
                    static_cast<double>(layer->gpu_crossfade_elapsed_ms) /
                        layer->gpu_crossfade_duration_ms,
                    0.0, 1.0)
              : 1.0;
      const double crossfade_progress =
          linear_crossfade_progress * linear_crossfade_progress *
          (3.0 - 2.0 * linear_crossfade_progress);
      // Draw the incoming pose fully underneath and dissolve the outgoing
      // pose above it. Unlike two source-over layers weighted to sum to one,
      // this keeps the character opaque at mid-fade instead of briefly
      // revealing the background through the model.
      if (!append_gpu_layer(*layer, layer->gpu_frame,
                            1.0, false)) {
        gpu_plan_reject_reason_ = "gpu_layer:" + layer->id;
        return false;
      }
      if (layer->gpu_previous_frame.valid() &&
          !append_gpu_layer(*layer, layer->gpu_previous_frame,
                            1.0 - crossfade_progress, true)) {
        gpu_plan_reject_reason_ = "gpu_crossfade:" + layer->id;
        return false;
      }
      continue;
    }
    if (layer->intermediate_render != 0) {
      bool has_gpu_descendant = false;
      for (const Layer* candidate : ordered) {
        if (candidate->gpu_frame.valid() &&
            IsDescendant(candidate->id, layer->id)) {
          has_gpu_descendant = true;
          break;
        }
      }
      if (has_gpu_descendant && CanFlattenGpuIntermediate(*layer)) {
        // Descendants are replayed individually below. WorldTransform already
        // includes this group's position/scale/rotation and full opacity, so
        // no intermediate texture or CPU readback is required.
        continue;
      }
      if (has_gpu_descendant) {
        gpu_plan_reject_reason_ = "gpu_intermediate:" + layer->id;
        return false;
      }
      const RenderTarget fingerprint_target{
          nullptr, 0, 0, width_, height_};
      mix_cpu_key(IntermediateFingerprint(
          *layer, ordered, fingerprint_target, 1.0));
      cpu_segment_layers.push_back(layer);
      intermediate_subtree = layer->id;
      cpu_has_content = true;
    } else if (layer->image && layer->image->valid()) {
      mix_cpu_key(LayerCompositionFingerprint(*layer));
      cpu_segment_layers.push_back(layer);
      cpu_has_content = true;
    }
  }
  // Non-surface-layered messages are replayed after the scene. Keep them out
  // of the preceding static UI segment: glyph reveal changes the message
  // image every frame, and combining it with a full-stage panel would force
  // an otherwise unchanged 1920x1080 texture to be recreated and uploaded.
  flush_cpu_segment();
  for (const Layer* layer : ordered) {
    if (layer->source == "__artemis_message__" &&
        !text_renderer_->IsSurfaceLayered(layer->id) && layer->image &&
        layer->image->valid()) {
      if (!append_mutable_cpu_layer(*layer)) {
        gpu_plan_reject_reason_ = "unlayered_message:" + layer->id;
        return false;
      }
    }
  }
  if (gpu_cpu_segment_cache_.size() > 16u) {
    while (gpu_cpu_segment_cache_.size() > 12u) {
      auto oldest = gpu_cpu_segment_cache_.end();
      for (auto iterator = gpu_cpu_segment_cache_.begin();
           iterator != gpu_cpu_segment_cache_.end(); ++iterator) {
        if (oldest == gpu_cpu_segment_cache_.end() ||
            iterator->second.last_used < oldest->second.last_used) {
          oldest = iterator;
        }
      }
      if (oldest == gpu_cpu_segment_cache_.end()) break;
      gpu_cpu_segment_cache_.erase(oldest);
    }
  }
  if (built.entries.empty()) {
    gpu_plan_reject_reason_ = "empty_plan";
    return false;
  }
  gpu_plan_cache_ = built;
  gpu_plan_cache_revision_ = gpu_plan_structure_revision_;
  *plan = std::move(built);
  return true;
}

void ArtemisRenderer::EnsureEmoteLayer(const std::string& id) {
  if (id.empty()) return;
  const auto found = layers_.find(id);
  if (found != layers_.end() &&
      found->second.source != "__artemis_emote__") {
    DeleteLayerTree(id);
  }
  EnsureLayerAncestors(id);
  const bool inserted = layers_.find(id) == layers_.end();
  Layer& layer = layers_[id];
  layer.id = id;
  layer.source = "__artemis_emote__";
  if (inserted) {
    layer.left = 0;
    layer.top = 0;
    layer.visible = true;
  }
  MarkFrameDirty();
}

bool ArtemisRenderer::HasEmoteLayer(const std::string& id) const {
  const auto found = layers_.find(id);
  return found != layers_.end() &&
         found->second.source == "__artemis_emote__";
}

void ArtemisRenderer::DeleteEmoteFrame(const std::string& id) {
  const auto found = layers_.find(id);
  if (found != layers_.end() &&
      found->second.source == "__artemis_emote__") {
    DeleteLayerTree(id);
  }
}

std::vector<ArtemisTweenCompletion>
ArtemisRenderer::DrainTweenCompletions() {
  std::vector<ArtemisTweenCompletion> result;
  result.swap(tween_completions_);
  return result;
}

bool ArtemisRenderer::EditLayer(const RuntimeTag& tag, std::string* error) {
  const std::string id = StringAttribute(tag, "id");
  const auto found = layers_.find(id);
  if (found == layers_.end() || !found->second.image ||
      !found->second.image->valid()) {
    if (error != nullptr) *error = "Artemis layer was not found: " + id;
    return false;
  }
  auto edited = std::make_shared<RgbaImage>(*found->second.image);
  const std::string mode = Lower(StringAttribute(tag, "mode"));
  if (mode == "negative") {
    for (size_t offset = 0; offset < edited->pixels.size(); offset += 4u) {
      edited->pixels[offset] = 255u - edited->pixels[offset];
      edited->pixels[offset + 1u] = 255u - edited->pixels[offset + 1u];
      edited->pixels[offset + 2u] = 255u - edited->pixels[offset + 2u];
    }
  } else if (mode == "gray" || mode == "sepia") {
    for (size_t offset = 0; offset < edited->pixels.size(); offset += 4u) {
      const int gray = static_cast<int>(
          edited->pixels[offset] * 0.29891f +
          edited->pixels[offset + 1u] * 0.58661f +
          edited->pixels[offset + 2u] * 0.11448f);
      if (mode == "gray") {
        edited->pixels[offset] = static_cast<uint8_t>(gray);
        edited->pixels[offset + 1u] = static_cast<uint8_t>(gray);
        edited->pixels[offset + 2u] = static_cast<uint8_t>(gray);
      } else {
        edited->pixels[offset] = static_cast<uint8_t>((gray * 240) >> 8);
        edited->pixels[offset + 1u] =
            static_cast<uint8_t>((gray * 200) >> 8);
        edited->pixels[offset + 2u] =
            static_cast<uint8_t>((gray * 145) >> 8);
      }
    }
  } else if (mode == "add" || mode == "multiply") {
    const uint32_t color = ParseColor(StringAttribute(tag, "color"), 0u);
    const std::array<uint8_t, 4> channels = {
        static_cast<uint8_t>(color >> 16u),
        static_cast<uint8_t>(color >> 8u),
        static_cast<uint8_t>(color),
        static_cast<uint8_t>(color >> 24u),
    };
    for (size_t offset = 0; offset < edited->pixels.size(); offset += 4u) {
      if (mode == "add") {
        for (size_t channel = 0; channel < 4u; ++channel) {
          edited->pixels[offset + channel] = static_cast<uint8_t>(
              std::min<unsigned>(255u, edited->pixels[offset + channel] +
                                           channels[channel]));
        }
      } else {
        for (size_t channel = 0; channel < 3u; ++channel) {
          edited->pixels[offset + channel] = static_cast<uint8_t>(
              static_cast<unsigned>(edited->pixels[offset + channel]) *
              channels[channel] >> 8u);
        }
      }
    }
  } else if (mode == "blend") {
    const std::string file = StringAttribute(tag, "file");
    std::string resolved;
    auto overlay = LoadSurface(file, &resolved, error);
    if (!overlay) return false;
    const int left = static_cast<int>(NumberAttribute(tag, "left"));
    const int top = static_cast<int>(NumberAttribute(tag, "top"));
    const int begin_x = std::max(0, left);
    const int begin_y = std::max(0, top);
    const int end_x = std::min<int>(edited->width,
                                    left + static_cast<int>(overlay->width));
    const int end_y = std::min<int>(edited->height,
                                    top + static_cast<int>(overlay->height));
    for (int y = begin_y; y < end_y; ++y) {
      for (int x = begin_x; x < end_x; ++x) {
        uint8_t* destination = edited->pixels.data() +
            (static_cast<size_t>(y) * edited->width +
             static_cast<size_t>(x)) * 4u;
        const uint8_t* source = overlay->pixels.data() +
            (static_cast<size_t>(y - top) * overlay->width +
             static_cast<size_t>(x - left)) * 4u;
        const float source_alpha = static_cast<float>(source[3]);
        const float destination_alpha = static_cast<float>(destination[3]);
        const float inverse_source =
            static_cast<float>(255u - source[3]) / 255.0f;
        const float output_alpha =
            source_alpha + destination_alpha * inverse_source;
        if (output_alpha < 0.5f) continue;
        const float source_weight = source_alpha / 255.0f;
        const float destination_weight =
            (destination_alpha / 255.0f) * inverse_source;
        const float normalization = output_alpha / 255.0f;
        for (size_t channel = 0; channel < 3u; ++channel) {
          destination[channel] = static_cast<uint8_t>(
              (source[channel] * source_weight +
               destination[channel] * destination_weight) /
              normalization);
        }
        destination[3] = static_cast<uint8_t>(output_alpha);
      }
    }
    found->second.source += "|" + resolved;
  } else {
    return true;
  }
  edited->AnalyzeAlpha();
  found->second.image = std::move(edited);
  MarkFrameDirty();
  return true;
}

void ArtemisRenderer::BlendPixel(std::vector<uint8_t>* destination,
                                 size_t offset, uint8_t red, uint8_t green,
                                 uint8_t blue, double source_alpha,
                                 BlendMode blend) const {
  if (destination == nullptr || offset + 3u >= destination->size()) return;
  source_alpha = std::clamp(source_alpha, 0.0, 1.0);
  if (source_alpha <= 0.0) return;
  uint8_t* pixel = destination->data() + offset;
  // The normal source-over cases below cover nearly every pixel in an
  // ordinary Artemis stage.  Keep them mathematically identical to the
  // general blend equation, but avoid its blend-mode branches and alpha
  // division.  This matters for the CPU compositor: a 1080p background plus
  // character surfaces otherwise enters the general path millions of times
  // per frame.
  if (blend == BlendMode::kNormal) {
    if (source_alpha >= 1.0) {
      pixel[0] = red;
      pixel[1] = green;
      pixel[2] = blue;
      pixel[3] = 255u;
      return;
    }
    if (pixel[3] == 0u) {
      pixel[0] = red;
      pixel[1] = green;
      pixel[2] = blue;
      pixel[3] = ClampByte(255.0 * source_alpha);
      return;
    }
    if (pixel[3] == 255u) {
      const double inverse_alpha = 1.0 - source_alpha;
      pixel[0] = ClampByte(red * source_alpha + pixel[0] * inverse_alpha);
      pixel[1] = ClampByte(green * source_alpha + pixel[1] * inverse_alpha);
      pixel[2] = ClampByte(blue * source_alpha + pixel[2] * inverse_alpha);
      return;
    }
  }
  const double destination_alpha = static_cast<double>(pixel[3]) / 255.0;
  const double output_alpha =
      source_alpha + destination_alpha * (1.0 - source_alpha);
  auto channel = [&](uint8_t source, uint8_t backdrop) {
    double blended = source;
    if (blend == BlendMode::kAdd) {
      blended = std::min(255.0, static_cast<double>(source) + backdrop);
    } else if (blend == BlendMode::kMultiply) {
      blended = static_cast<double>(source) * backdrop / 255.0;
    } else if (blend == BlendMode::kScreen) {
      blended = 255.0 -
          (255.0 - source) * (255.0 - backdrop) / 255.0;
    }
    if (output_alpha <= 0.0) return uint8_t{0};
    return ClampByte((blended * source_alpha +
                      backdrop * destination_alpha *
                          (1.0 - source_alpha)) /
                     output_alpha);
  };
  pixel[0] = channel(red, pixel[0]);
  pixel[1] = channel(green, pixel[1]);
  pixel[2] = channel(blue, pixel[2]);
  pixel[3] = ClampByte(255.0 * output_alpha);
}

void ArtemisRenderer::CompositeLayer(const Layer& layer,
                                     const RenderTarget& destination,
                                     double alpha_scale) {
  if (destination.pixels == nullptr || destination.width == 0u ||
      destination.height == 0u ||
      destination.pixels->size() !=
          static_cast<size_t>(destination.width) * destination.height * 4u ||
      !layer.visible || layer.alpha == 0 || !layer.image ||
      !layer.image->valid()) {
    return;
  }
  const RgbaImage& original_image = *layer.image;
  Matrix world;
  Matrix inverse;
  double inherited_alpha = 1.0;
  bool inherited_visible = true;
  if (!ImageWorldTransform(layer, &world, &inherited_alpha,
                           &inherited_visible) ||
      !inherited_visible || inherited_alpha <= 0 || !Invert(world, &inverse)) {
    return;
  }
  RgbaImage shader_image;
  RgbaImage straight_shader_foreground;
  const RgbaImage* cached_shader_image = nullptr;
  bool custom_shader_applied = false;
  if (!layer.shader.empty()) {
    const auto source = shaders_.find(layer.shader);
    ArtemisFragmentShaderExecutor* executor = fragment_shader_executor_;
    if (executor == nullptr) {
      executor =
          g_fragment_shader_executor.load(std::memory_order_acquire);
    }
    if (source != shaders_.end() && executor != nullptr) {
      const double shader_alpha = inherited_alpha * alpha_scale;
      const uint64_t shader_fingerprint =
          ShaderFingerprint(layer, shader_alpha);
      if (layer.shader_cache_valid &&
          layer.shader_cache_fingerprint == shader_fingerprint) {
        cached_shader_image = &layer.shader_cache_image;
        custom_shader_applied = true;
      }
      ArtemisFragmentShaderRequest request;
      request.id = layer.shader;
      request.source = source->second;
      const RgbaImage* shader_foreground = &original_image;
      if (original_image.alpha_premultiplied) {
        straight_shader_foreground = original_image;
        ConvertToStraightAlpha(&straight_shader_foreground);
        shader_foreground = &straight_shader_foreground;
      }
      request.foreground = shader_foreground;
      request.mask = layer.mask.get();
      request.mask_uses_alpha = layer.mask_uses_alpha;
      request.alpha = shader_alpha;
      request.color_multiply = layer.color_multiply;
      request.constants = &layer.shader_constants;
      request.textures = &layer.shader_textures;
      if (!custom_shader_applied) {
        std::string ignored_error;
        custom_shader_applied =
            executor->Execute(request, &shader_image, &ignored_error) &&
            shader_image.valid() &&
            shader_image.width == original_image.width &&
            shader_image.height == original_image.height;
        if (custom_shader_applied) {
          shader_image.canvas_width = original_image.canvas_width;
          shader_image.canvas_height = original_image.canvas_height;
          shader_image.origin_x = original_image.origin_x;
          shader_image.origin_y = original_image.origin_y;
          layer.shader_cache_fingerprint = shader_fingerprint;
          layer.shader_cache_image = std::move(shader_image);
          layer.shader_cache_valid = true;
          cached_shader_image = &layer.shader_cache_image;
        }
      }
    }
  }
  const RgbaImage& image =
      custom_shader_applied ? *cached_shader_image : original_image;
  const bool source_premultiplied =
      !custom_shader_applied && image.alpha_premultiplied;
  const double image_origin_x = static_cast<double>(image.origin_x);
  const double image_origin_y = static_cast<double>(image.origin_y);
  const uint32_t image_canvas_width =
      image.canvas_width != 0u ? image.canvas_width : image.width;
  const uint32_t image_canvas_height =
      image.canvas_height != 0u ? image.canvas_height : image.height;
  const double source_left = layer.has_clip ? layer.clip_left : 0.0;
  const double source_top = layer.has_clip ? layer.clip_top : 0.0;
  const double visible_width =
      layer.has_clip ? layer.clip_width
                     : static_cast<double>(image_canvas_width);
  const double visible_height =
      layer.has_clip ? layer.clip_height
                     : static_cast<double>(image_canvas_height);
  if (visible_width <= 0.0 || visible_height <= 0.0) return;
  const double available_left =
      std::max(source_left, image_origin_x);
  const double available_top =
      std::max(source_top, image_origin_y);
  const double available_right =
      std::min(source_left + visible_width,
               image_origin_x + static_cast<double>(image.width));
  const double available_bottom =
      std::min(source_top + visible_height,
               image_origin_y + static_cast<double>(image.height));
  if (available_right <= available_left ||
      available_bottom <= available_top) {
    return;
  }
  double content_left = available_left - source_left;
  double content_top = available_top - source_top;
  double content_right = available_right - source_left;
  double content_bottom = available_bottom - source_top;
  if (!custom_shader_applied && image.alpha_bounds_known) {
    if (image.alpha_right <= image.alpha_left ||
        image.alpha_bottom <= image.alpha_top) {
      return;
    }
    content_left = std::max(
        content_left,
        image_origin_x + static_cast<double>(image.alpha_left) - source_left);
    content_top = std::max(
        content_top,
        image_origin_y + static_cast<double>(image.alpha_top) - source_top);
    content_right = std::min(
        content_right,
        image_origin_x + static_cast<double>(image.alpha_right) - source_left);
    content_bottom = std::min(
        content_bottom,
        image_origin_y + static_cast<double>(image.alpha_bottom) - source_top);
    if (content_right <= content_left || content_bottom <= content_top) return;
  }
  const std::array<std::pair<double, double>, 4> corners = {{
      {content_left, content_top},
      {content_right, content_top},
      {content_left, content_bottom},
      {content_right, content_bottom},
  }};
  double minimum_x = std::numeric_limits<double>::max();
  double minimum_y = std::numeric_limits<double>::max();
  double maximum_x = std::numeric_limits<double>::lowest();
  double maximum_y = std::numeric_limits<double>::lowest();
  for (const auto& corner : corners) {
    const auto point = TransformPoint(world, corner.first, corner.second);
    minimum_x = std::min(minimum_x, point.first);
    minimum_y = std::min(minimum_y, point.second);
    maximum_x = std::max(maximum_x, point.first);
    maximum_y = std::max(maximum_y, point.second);
  }
  const int target_right =
      destination.left + static_cast<int>(destination.width);
  const int target_bottom =
      destination.top + static_cast<int>(destination.height);
  const int begin_x = std::max(
      destination.left, static_cast<int>(std::floor(minimum_x)));
  const int begin_y = std::max(
      destination.top, static_cast<int>(std::floor(minimum_y)));
  const int end_x = std::min(
      target_right, static_cast<int>(std::ceil(maximum_x)));
  const int end_y = std::min(
      target_bottom, static_cast<int>(std::ceil(maximum_y)));
  if (begin_x >= end_x || begin_y >= end_y) return;
  const uint8_t multiply_r = static_cast<uint8_t>(layer.color_multiply >> 16u);
  const uint8_t multiply_g = static_cast<uint8_t>(layer.color_multiply >> 8u);
  const uint8_t multiply_b = static_cast<uint8_t>(layer.color_multiply);
  const bool has_color_multiply =
      multiply_r != 255u || multiply_g != 255u || multiply_b != 255u;
  // Native Artemis content overwhelmingly uses unscaled, unrotated surfaces
  // at integer coordinates.  The generic inverse-transform sampler is still
  // required for arbitrary transforms, but doing two matrix multiplies and
  // two floor operations for every pixel of these ordinary layers is wasted
  // work.  Select the same source texel directly when the world transform is
  // an integer translation; the half-pixel clip tests intentionally match the
  // generic sampler below.
  constexpr double kTransformEpsilon = 1e-9;
  const double rounded_tx = std::round(world.tx);
  const double rounded_ty = std::round(world.ty);
  const bool integer_translation =
      std::abs(world.a - 1.0) <= kTransformEpsilon &&
      std::abs(world.b) <= kTransformEpsilon &&
      std::abs(world.c) <= kTransformEpsilon &&
      std::abs(world.d - 1.0) <= kTransformEpsilon &&
      std::abs(world.tx - rounded_tx) <= kTransformEpsilon &&
      std::abs(world.ty - rounded_ty) <= kTransformEpsilon;
  if (integer_translation) {
    const int translation_x = static_cast<int>(rounded_tx);
    const int translation_y = static_cast<int>(rounded_ty);
    const bool has_mask =
        !custom_shader_applied && layer.mask && layer.mask->valid();
    const double layer_alpha =
        custom_shader_applied ? 1.0 : inherited_alpha * alpha_scale;
    uint8_t* destination_data = destination.pixels->data();
    const double rounded_source_left = std::round(source_left);
    const double rounded_source_top = std::round(source_top);
    const bool integer_clip =
        !layer.has_clip ||
        (std::abs(source_left - rounded_source_left) <= kTransformEpsilon &&
         std::abs(source_top - rounded_source_top) <= kTransformEpsilon &&
         std::abs(visible_width - std::round(visible_width)) <=
             kTransformEpsilon &&
         std::abs(visible_height - std::round(visible_height)) <=
             kTransformEpsilon);
    const bool direct_opaque_copy =
        !custom_shader_applied && integer_clip && !has_mask &&
        image.alpha_opaque && layer_alpha >= 1.0 &&
        !layer.negative && !layer.grayscale && !has_color_multiply &&
        layer.blend == BlendMode::kNormal;
    if (direct_opaque_copy) {
      const int source_offset_x = static_cast<int>(
          rounded_source_left - static_cast<double>(image.origin_x));
      const int source_offset_y = static_cast<int>(
          rounded_source_top - static_cast<double>(image.origin_y));
      const size_t copy_bytes =
          static_cast<size_t>(std::max(0, end_x - begin_x)) * 4u;
      ParallelForLargeRowRange(begin_y, end_y, end_x - begin_x, [&](int y) {
        const int sy = y - translation_y + source_offset_y;
        const int sx = begin_x - translation_x + source_offset_x;
        if (sy < 0 || sy >= static_cast<int>(image.height) ||
            sx < 0 || sx + (end_x - begin_x) >
                          static_cast<int>(image.width)) {
          return;
        }
        uint8_t* destination_row =
            destination_data +
            (static_cast<size_t>(y - destination.top) * destination.width +
             static_cast<size_t>(begin_x - destination.left)) * 4u;
        const uint8_t* source_row =
            image.pixels.data() +
            (static_cast<size_t>(sy) * image.width +
             static_cast<size_t>(sx)) * 4u;
        std::memcpy(destination_row, source_row, copy_bytes);
      });
      return;
    }
    const bool direct_normal_composite =
        !custom_shader_applied && integer_clip && !has_mask &&
        layer_alpha >= 1.0 && !layer.negative && !layer.grayscale &&
        !has_color_multiply && layer.blend == BlendMode::kNormal;
    if (direct_normal_composite) {
      const int source_offset_x = static_cast<int>(
          rounded_source_left - static_cast<double>(image.origin_x));
      const int source_offset_y = static_cast<int>(
          rounded_source_top - static_cast<double>(image.origin_y));
      ParallelForLargeRowRange(begin_y, end_y, end_x - begin_x, [&](int y) {
        const int sy = y - translation_y + source_offset_y;
        const int sx = begin_x - translation_x + source_offset_x;
        if (sy < 0 || sy >= static_cast<int>(image.height) || sx < 0 ||
            sx + (end_x - begin_x) > static_cast<int>(image.width)) {
          return;
        }
        uint8_t* destination_pixel =
            destination_data +
            (static_cast<size_t>(y - destination.top) * destination.width +
             static_cast<size_t>(begin_x - destination.left)) * 4u;
        const uint8_t* source_pixel =
            image.pixels.data() +
            (static_cast<size_t>(sy) * image.width +
             static_cast<size_t>(sx)) * 4u;
        int x = begin_x;
#if defined(__ARM_NEON)
        // Once the opaque background has been drawn, ordinary E-mote layers
        // all use the destination-alpha=255 source-over branch. Process eight
        // RGBA pixels together on Apple Silicon. Official SDK surfaces are
        // premultiplied; handle them directly instead of falling through to
        // one scalar BlendPremultipliedNormalPixel call per character pixel.
        for (; x + 8 <= end_x; x += 8) {
          const uint8x8x4_t destination_channels =
              vld4_u8(destination_pixel);
          if (vminv_u8(destination_channels.val[3]) != 255u) break;
          const uint8x8x4_t source_channels = vld4_u8(source_pixel);
          const uint8x8_t source_alpha = source_channels.val[3];
          const uint8x8_t inverse_alpha = vmvn_u8(source_alpha);
          uint8x8x4_t output = destination_channels;
          for (size_t channel = 0; channel < 3u; ++channel) {
            uint16x8_t sum = vmull_u8(destination_channels.val[channel],
                                     inverse_alpha);
            if (!source_premultiplied) {
              sum = vmlal_u8(sum, source_channels.val[channel],
                             source_alpha);
            }
            const uint16x8_t rounded = vaddq_u16(
                sum, vdupq_n_u16(127u));
            const uint16x8_t quotient = vaddq_u16(
                vaddq_u16(rounded, vdupq_n_u16(1u)),
                vshrq_n_u16(rounded, 8));
            const uint8x8_t backdrop = vshrn_n_u16(quotient, 8);
            output.val[channel] = source_premultiplied
                ? vqadd_u8(source_channels.val[channel], backdrop)
                : backdrop;
          }
          vst4_u8(destination_pixel, output);
          source_pixel += 32u;
          destination_pixel += 32u;
        }
#endif
        for (; x < end_x;
             ++x, source_pixel += 4u, destination_pixel += 4u) {
          const unsigned source_alpha = source_pixel[3];
          if (source_alpha == 0u) continue;
          if (source_premultiplied) {
            BlendPremultipliedNormalPixel(
                destination_pixel, source_pixel[0], source_pixel[1],
                source_pixel[2], static_cast<uint8_t>(source_alpha));
            continue;
          }
          if (source_alpha == 255u) {
            std::copy_n(source_pixel, 4u, destination_pixel);
            continue;
          }
          if (destination_pixel[3] == 0u) {
            std::copy_n(source_pixel, 4u, destination_pixel);
            continue;
          }
          if (destination_pixel[3] == 255u) {
            const unsigned inverse_alpha = 255u - source_alpha;
            for (size_t channel = 0; channel < 3u; ++channel) {
              destination_pixel[channel] = static_cast<uint8_t>(
                  (static_cast<unsigned>(source_pixel[channel]) *
                       source_alpha +
                   static_cast<unsigned>(destination_pixel[channel]) *
                       inverse_alpha +
                   127u) /
                  255u);
            }
            continue;
          }
          BlendPixel(destination.pixels,
                     static_cast<size_t>(destination_pixel -
                                         destination_data),
                     source_pixel[0], source_pixel[1], source_pixel[2],
                     static_cast<double>(source_alpha) / 255.0,
                     BlendMode::kNormal);
        }
      });
      return;
    }
    ParallelForLargeRowRange(begin_y, end_y, end_x - begin_x, [&](int y) {
      const int local_y = y - translation_y;
      const double local_sample_y = static_cast<double>(local_y) + 0.5;
      if (local_sample_y < 0.0 || local_sample_y >= visible_height) {
        return;
      }
      const int sy = static_cast<int>(std::floor(
          local_sample_y + source_top - image_origin_y));
      if (sy < 0 || sy >= static_cast<int>(image.height)) return;
      size_t destination_offset =
          (static_cast<size_t>(y - destination.top) * destination.width +
           static_cast<size_t>(begin_x - destination.left)) * 4u;
      for (int x = begin_x; x < end_x;
           ++x, destination_offset += 4u) {
        const int local_x = x - translation_x;
        const double local_sample_x = static_cast<double>(local_x) + 0.5;
        if (local_sample_x < 0.0 || local_sample_x >= visible_width) {
          continue;
        }
        const int sx = static_cast<int>(std::floor(
            local_sample_x + source_left - image_origin_x));
        if (sx < 0 || sx >= static_cast<int>(image.width)) continue;
        const uint8_t* source =
            image.pixels.data() +
            (static_cast<size_t>(sy) * image.width +
             static_cast<size_t>(sx)) * 4u;
        const uint8_t stored_alpha = source[3];
        uint8_t red = source[0];
        uint8_t green = source[1];
        uint8_t blue = source[2];
        if (!custom_shader_applied && layer.negative) {
          if (source_premultiplied) {
            red = red >= stored_alpha ? 0u : stored_alpha - red;
            green = green >= stored_alpha ? 0u : stored_alpha - green;
            blue = blue >= stored_alpha ? 0u : stored_alpha - blue;
          } else {
            red = 255u - red;
            green = 255u - green;
            blue = 255u - blue;
          }
        }
        if (!custom_shader_applied && layer.grayscale) {
          const uint8_t gray =
              ClampByte(red * 0.298912 + green * 0.586611 +
                        blue * 0.114478);
          red = green = blue = gray;
        }
        if (!custom_shader_applied && has_color_multiply) {
          red = static_cast<uint8_t>(
              static_cast<unsigned>(red) * multiply_r / 255u);
          green = static_cast<uint8_t>(
              static_cast<unsigned>(green) * multiply_g / 255u);
          blue = static_cast<uint8_t>(
              static_cast<unsigned>(blue) * multiply_b / 255u);
        }
        // With an unmasked, fully opaque layer transform, source-over onto a
        // transparent or opaque destination has an exact 8-bit form. Avoid
        // converting alpha to double and calling lround for all three colour
        // channels on the large alpha-bearing CG and character surfaces.
        if (!has_mask && layer_alpha >= 1.0 &&
            layer.blend == BlendMode::kNormal) {
          const unsigned source_alpha = stored_alpha;
          if (source_alpha == 0u) continue;
          uint8_t* pixel = destination_data + destination_offset;
          if (source_premultiplied) {
            BlendPremultipliedNormalPixel(
                pixel, red, green, blue,
                static_cast<uint8_t>(source_alpha));
            continue;
          }
          if (source_alpha == 255u) {
            pixel[0] = red;
            pixel[1] = green;
            pixel[2] = blue;
            pixel[3] = 255u;
            continue;
          }
          if (pixel[3] == 0u) {
            pixel[0] = red;
            pixel[1] = green;
            pixel[2] = blue;
            pixel[3] = static_cast<uint8_t>(source_alpha);
            continue;
          }
          if (pixel[3] == 255u) {
            const unsigned inverse_alpha = 255u - source_alpha;
            pixel[0] = static_cast<uint8_t>(
                (static_cast<unsigned>(red) * source_alpha +
                 static_cast<unsigned>(pixel[0]) * inverse_alpha + 127u) /
                255u);
            pixel[1] = static_cast<uint8_t>(
                (static_cast<unsigned>(green) * source_alpha +
                 static_cast<unsigned>(pixel[1]) * inverse_alpha + 127u) /
                255u);
            pixel[2] = static_cast<uint8_t>(
                (static_cast<unsigned>(blue) * source_alpha +
                 static_cast<unsigned>(pixel[2]) * inverse_alpha + 127u) /
                255u);
            continue;
          }
        }
        double mask_alpha = 1.0;
        if (has_mask) {
          const uint32_t mask_x = std::min<uint32_t>(
              layer.mask->width - 1u,
              static_cast<uint32_t>(
                  ((static_cast<uint64_t>(sx) + image.origin_x) *
                   layer.mask->width) /
                  image_canvas_width));
          const uint32_t mask_y = std::min<uint32_t>(
              layer.mask->height - 1u,
              static_cast<uint32_t>(
                  ((static_cast<uint64_t>(sy) + image.origin_y) *
                   layer.mask->height) /
                  image_canvas_height));
          mask_alpha = MaskAlpha(*layer.mask, layer.mask_uses_alpha, mask_x,
                                 mask_y);
        }
        const double source_opacity = mask_alpha * layer_alpha;
        const double source_alpha =
            static_cast<double>(stored_alpha) / 255.0 * source_opacity;
        if (source_alpha <= 0.0) continue;
        // Bypass the vector bounds check and general blend function for the
        // opaque normal case.  It is exactly source-over with alpha one.
        if (layer.blend == BlendMode::kNormal) {
          uint8_t* pixel = destination_data + destination_offset;
          if (source_premultiplied) {
            BlendPremultipliedNormalPixel(pixel, red, green, blue,
                                          stored_alpha, source_opacity);
            continue;
          }
          if (source_alpha >= 1.0) {
            pixel[0] = red;
            pixel[1] = green;
            pixel[2] = blue;
            pixel[3] = 255u;
            continue;
          }
          if (pixel[3] == 0u) {
            pixel[0] = red;
            pixel[1] = green;
            pixel[2] = blue;
            pixel[3] = ClampByte(255.0 * source_alpha);
            continue;
          }
          if (pixel[3] == 255u) {
            const double inverse_alpha = 1.0 - source_alpha;
            pixel[0] =
                ClampByte(red * source_alpha + pixel[0] * inverse_alpha);
            pixel[1] =
                ClampByte(green * source_alpha + pixel[1] * inverse_alpha);
            pixel[2] =
                ClampByte(blue * source_alpha + pixel[2] * inverse_alpha);
            continue;
          }
        }
        if (source_premultiplied) {
          red = UnpremultiplyChannel(red, stored_alpha);
          green = UnpremultiplyChannel(green, stored_alpha);
          blue = UnpremultiplyChannel(blue, stored_alpha);
        }
        BlendPixel(destination.pixels, destination_offset, red, green, blue,
                   source_alpha, layer.blend);
      }
    });
    return;
  }
  // A scaled, unrotated portrait uses the same source columns on every row.
  // Sample at the same pixel centers as the general transform, including
  // clipped and mirrored layers, without repeating the inverse per pixel.
  if (inverse.b == 0.0 && inverse.c == 0.0 && !custom_shader_applied &&
      (source_premultiplied || image.alpha_opaque) &&
      (!layer.mask || !layer.mask->valid()) && !layer.negative &&
      !layer.grayscale && !has_color_multiply &&
      inherited_alpha * alpha_scale >= 1.0 && layer.blend == BlendMode::kNormal) {
    const auto source_index = [](double sample, double extent, double start,
                                 double origin, uint32_t length) -> int {
      if (sample < 0.0 || sample >= extent) return -1;
      const int index = static_cast<int>(std::floor(sample + start - origin));
      return index >= 0 && static_cast<uint32_t>(index) < length ? index : -1;
    };
    std::vector<int> columns(end_x - begin_x);
    for (int x = begin_x; x < end_x; ++x) {
      columns[x - begin_x] = source_index(
          TransformPoint(inverse, x + 0.5, 0.0).first, visible_width,
          source_left, image_origin_x, image.width);
    }
    ParallelForLargeRowRange(begin_y, end_y, end_x - begin_x, [&](int y) {
      const int sy = source_index(TransformPoint(inverse, 0.0, y + 0.5).second,
                                  visible_height, source_top, image_origin_y,
                                  image.height);
      if (sy < 0) return;
      const uint8_t* row = image.pixels.data() +
                           static_cast<size_t>(sy) * image.width * 4u;
      uint8_t* output = destination.pixels->data() +
          (static_cast<size_t>(y - destination.top) * destination.width +
           static_cast<size_t>(begin_x - destination.left)) * 4u;
      for (const int sx : columns) {
        if (sx >= 0) {
          const uint8_t* pixel = row + static_cast<size_t>(sx) * 4u;
          if (pixel[3] == 255u) {
            std::memcpy(output, pixel, 4u);
          } else if (pixel[3] != 0u) {
            BlendPremultipliedNormalPixel(output, pixel[0], pixel[1], pixel[2],
                                          pixel[3]);
          }
        }
        output += 4u;
      }
    });
    return;
  }
  ParallelForLargeRowRange(begin_y, end_y, end_x - begin_x, [&](int y) {
    for (int x = begin_x; x < end_x; ++x) {
      const auto source_point = TransformPoint(
          inverse, static_cast<double>(x) + 0.5,
          static_cast<double>(y) + 0.5);
      if (source_point.first < 0.0 || source_point.second < 0.0 ||
          source_point.first >= visible_width ||
          source_point.second >= visible_height) {
        continue;
      }
      const int sx = static_cast<int>(std::floor(
          source_point.first + source_left - image_origin_x));
      const int sy = static_cast<int>(std::floor(
          source_point.second + source_top - image_origin_y));
      if (sx < 0 || sy < 0 || sx >= static_cast<int>(image.width) ||
          sy >= static_cast<int>(image.height)) {
        continue;
      }
      const uint8_t* source = image.pixels.data() +
                              (static_cast<size_t>(sy) * image.width + sx) * 4u;
      const uint8_t stored_alpha = source[3];
      uint8_t red = source[0];
      uint8_t green = source[1];
      uint8_t blue = source[2];
      if (!custom_shader_applied && layer.negative) {
        if (source_premultiplied) {
          red = red >= stored_alpha ? 0u : stored_alpha - red;
          green = green >= stored_alpha ? 0u : stored_alpha - green;
          blue = blue >= stored_alpha ? 0u : stored_alpha - blue;
        } else {
          red = 255u - red;
          green = 255u - green;
          blue = 255u - blue;
        }
      }
      if (!custom_shader_applied && layer.grayscale) {
        // Exact coefficients embedded in the three native fragment shader
        // tables (rather than the usual rounded Rec.601 integer shortcut).
        const uint8_t gray = ClampByte(red * 0.298912 + green * 0.586611 +
                                       blue * 0.114478);
        red = green = blue = gray;
      }
      if (!custom_shader_applied && has_color_multiply) {
        red = static_cast<uint8_t>(
            static_cast<unsigned>(red) * multiply_r / 255u);
        green = static_cast<uint8_t>(
            static_cast<unsigned>(green) * multiply_g / 255u);
        blue = static_cast<uint8_t>(
            static_cast<unsigned>(blue) * multiply_b / 255u);
      }
      double mask_alpha = 1.0;
      if (!custom_shader_applied && layer.mask && layer.mask->valid()) {
        // resultCoord1 is shared by textureFore and textureMask in the native
        // GLSL, so masks of a different size are normalized/scaled rather
        // than cropped. Grayscale JPEG masks are uploaded as alpha surfaces;
        // ordinary RGBA masks retain their alpha channel.
        const uint32_t mask_x = std::min<uint32_t>(
            layer.mask->width - 1u,
            static_cast<uint32_t>(
                ((static_cast<uint64_t>(sx) + image.origin_x) *
                 layer.mask->width) /
                image_canvas_width));
        const uint32_t mask_y = std::min<uint32_t>(
            layer.mask->height - 1u,
            static_cast<uint32_t>(
                ((static_cast<uint64_t>(sy) + image.origin_y) *
                 layer.mask->height) /
                image_canvas_height));
        mask_alpha = MaskAlpha(*layer.mask, layer.mask_uses_alpha, mask_x,
                               mask_y);
      }
      const double source_opacity =
          mask_alpha *
          (custom_shader_applied ? 1.0 : inherited_alpha * alpha_scale);
      const double source_alpha =
          static_cast<double>(stored_alpha) / 255.0 * source_opacity;
      if (source_alpha <= 0) continue;
      const size_t offset =
          (static_cast<size_t>(y - destination.top) * destination.width +
           static_cast<size_t>(x - destination.left)) * 4u;
      if (source_premultiplied && layer.blend == BlendMode::kNormal) {
        BlendPremultipliedNormalPixel(
            destination.pixels->data() + offset, red, green, blue,
            stored_alpha, source_opacity);
        continue;
      }
      if (source_premultiplied) {
        red = UnpremultiplyChannel(red, stored_alpha);
        green = UnpremultiplyChannel(green, stored_alpha);
        blue = UnpremultiplyChannel(blue, stored_alpha);
      }
      BlendPixel(destination.pixels, offset, red, green, blue, source_alpha,
                 layer.blend);
    }
  });
}

uint64_t ArtemisRenderer::ShaderFingerprint(const Layer& layer,
                                            double alpha) const {
  uint64_t hash = 1469598103934665603ull;
  const auto mix_bytes = [&](const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t index = 0; index < size; ++index) {
      hash ^= bytes[index];
      hash *= 1099511628211ull;
    }
  };
  const auto mix_value = [&](const auto& value) {
    mix_bytes(&value, sizeof(value));
  };
  const auto mix_string = [&](const std::string& value) {
    mix_value(value.size());
    mix_bytes(value.data(), value.size());
  };
  const auto mix_image = [&](const std::shared_ptr<RgbaImage>& image) {
    const uintptr_t pointer = reinterpret_cast<uintptr_t>(image.get());
    mix_value(pointer);
    if (!image) return;
    mix_value(image->width);
    mix_value(image->height);
    mix_value(image->canvas_width);
    mix_value(image->canvas_height);
    mix_value(image->origin_x);
    mix_value(image->origin_y);
    mix_value(image->alpha_premultiplied);
    const auto revision = image_revisions_.find(image.get());
    const uint64_t value =
        revision == image_revisions_.end() ? 0 : revision->second;
    mix_value(value);
  };

  mix_string(layer.shader);
  const auto source = shaders_.find(layer.shader);
  if (source != shaders_.end()) mix_string(source->second);
  mix_image(layer.image);
  mix_image(layer.mask);
  mix_value(layer.mask_uses_alpha);
  mix_value(alpha);
  mix_value(layer.color_multiply);

  std::vector<std::string> names;
  names.reserve(layer.shader_constants.size());
  for (const auto& item : layer.shader_constants) names.push_back(item.first);
  std::sort(names.begin(), names.end());
  for (const std::string& name : names) {
    mix_string(name);
    const auto& values = layer.shader_constants.at(name);
    mix_value(values.size());
    if (!values.empty()) {
      mix_bytes(values.data(), values.size() * sizeof(float));
    }
  }
  names.clear();
  names.reserve(layer.shader_textures.size());
  for (const auto& item : layer.shader_textures) names.push_back(item.first);
  std::sort(names.begin(), names.end());
  for (const std::string& name : names) {
    mix_string(name);
    mix_image(layer.shader_textures.at(name));
  }
  return hash;
}

uint64_t ArtemisRenderer::LayerCompositionFingerprint(
    const Layer& layer) const {
  uint64_t hash = ShaderFingerprint(layer, layer.alpha);
  const auto mix_bytes = [&](const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t index = 0; index < size; ++index) {
      hash ^= bytes[index];
      hash *= 1099511628211ull;
    }
  };
  const auto mix_value = [&](const auto& value) {
    mix_bytes(&value, sizeof(value));
  };
  const auto mix_string = [&](const std::string& value) {
    mix_value(value.size());
    mix_bytes(value.data(), value.size());
  };
  const auto mix_image = [&](const std::shared_ptr<RgbaImage>& image) {
    const uintptr_t pointer = reinterpret_cast<uintptr_t>(image.get());
    mix_value(pointer);
    if (!image) return;
    mix_value(image->width);
    mix_value(image->height);
    mix_value(image->canvas_width);
    mix_value(image->canvas_height);
    mix_value(image->origin_x);
    mix_value(image->origin_y);
    mix_value(image->alpha_premultiplied);
    const auto revision = image_revisions_.find(image.get());
    const uint64_t value =
        revision == image_revisions_.end() ? 0 : revision->second;
    mix_value(value);
  };

  mix_string(layer.id);
  Matrix world;
  double inherited_alpha = 1.0;
  bool inherited_visible = true;
  if (WorldTransform(layer, &world, &inherited_alpha, &inherited_visible)) {
    mix_value(world.a);
    mix_value(world.b);
    mix_value(world.c);
    mix_value(world.d);
    mix_value(world.tx);
    mix_value(world.ty);
  }
  mix_value(inherited_alpha);
  mix_value(inherited_visible);
  mix_value(layer.anchor_x);
  mix_value(layer.anchor_y);
  mix_value(layer.reverse_x);
  mix_value(layer.reverse_y);
  mix_value(layer.has_clip);
  mix_value(layer.clip_left);
  mix_value(layer.clip_top);
  mix_value(layer.clip_width);
  mix_value(layer.clip_height);
  mix_value(layer.negative);
  mix_value(layer.grayscale);
  mix_value(layer.color_multiply);
  mix_value(layer.blend);
  mix_image(layer.intermediate_render_mask);
  mix_value(layer.intermediate_render_mask_uses_alpha);
  return hash;
}

uint64_t ArtemisRenderer::GpuPlanStructureFingerprint() const {
  uint64_t hash = 1469598103934665603ull;
  const auto mix_bytes = [&](const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t index = 0; index < size; ++index) {
      hash ^= bytes[index];
      hash *= 1099511628211ull;
    }
  };
  const auto mix_value = [&](const auto& value) {
    mix_bytes(&value, sizeof(value));
  };
  const auto mix_string = [&](const std::string& value) {
    mix_value(value.size());
    mix_bytes(value.data(), value.size());
  };

  mix_value(width_);
  mix_value(height_);
  std::vector<const Layer*> ordered;
  ordered.reserve(layers_.size());
  for (const auto& item : layers_) {
    ordered.push_back(&item.second);
  }
  std::sort(ordered.begin(), ordered.end(),
            [this](const Layer* left, const Layer* right) {
              return LayerStackLess(left, right);
            });
  mix_value(ordered.size());
  for (const Layer* layer : ordered) {
    if (layer->source != "__artemis_message__") {
      const uint64_t layer_fingerprint = LayerCompositionFingerprint(*layer);
      mix_value(layer_fingerprint);
      if (layer->gpu_frame.valid()) {
        const ArtemisEmoteFrameMetadata& metadata = layer->gpu_frame.metadata;
        mix_value(metadata.canvas_width);
        mix_value(metadata.canvas_height);
        mix_value(metadata.frame_left);
        mix_value(metadata.frame_top);
        mix_value(metadata.frame_width);
        mix_value(metadata.frame_height);
        mix_value(metadata.texture_width);
        mix_value(metadata.texture_height);
        mix_value(layer->gpu_frame.flipped_y);
        const bool has_previous = layer->gpu_previous_frame.valid();
        mix_value(has_previous);
      }
      continue;
    }

    // Message image pixels and their revision change as each glyph is
    // revealed. Hash only placement/effect structure so the cached plan can
    // refresh the small mutable message texture without rebuilding the scene.
    mix_string(layer->id);
    const bool layered = text_renderer_->IsSurfaceLayered(layer->id);
    mix_value(layered);
    const bool has_image = layer->image != nullptr;
    mix_value(has_image);
    if (layer->image) {
      mix_value(layer->image->width);
      mix_value(layer->image->height);
      mix_value(layer->image->canvas_width);
      mix_value(layer->image->canvas_height);
      mix_value(layer->image->origin_x);
      mix_value(layer->image->origin_y);
    }
    mix_value(layer->left);
    mix_value(layer->top);
    mix_value(layer->anchor_x);
    mix_value(layer->anchor_y);
    mix_value(layer->scale_x);
    mix_value(layer->scale_y);
    mix_value(layer->rotation);
    mix_value(layer->alpha);
    mix_value(layer->visible);
    mix_value(layer->reverse_x);
    mix_value(layer->reverse_y);
    mix_value(layer->has_clip);
    mix_value(layer->clip_left);
    mix_value(layer->clip_top);
    mix_value(layer->clip_width);
    mix_value(layer->clip_height);
    mix_value(layer->blend);
    mix_value(layer->intermediate_render);
    mix_value(layer->negative);
    mix_value(layer->grayscale);
    mix_value(layer->color_multiply);
    const bool has_mask = layer->mask != nullptr;
    mix_value(has_mask);
    mix_string(layer->shader);
  }
  return hash;
}

uint64_t ArtemisRenderer::IntermediateFingerprint(
    const Layer& root, const std::vector<const Layer*>& ordered,
    const RenderTarget& destination, double excluded_alpha) const {
  // The CPU backend flattens an intermediate CLayerSet just like the native
  // render target path. Text tweens above that set must not make its unchanged
  // descendants run through the sampler again, so retain the flattened pixels
  // behind an exact render-state fingerprint.
  uint64_t hash = 1469598103934665603ull;
  const auto mix_bytes = [&](const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t index = 0; index < size; ++index) {
      hash ^= bytes[index];
      hash *= 1099511628211ull;
    }
  };
  const auto mix_value = [&](const auto& value) {
    mix_bytes(&value, sizeof(value));
  };
  const auto mix_string = [&](const std::string& value) {
    mix_value(value.size());
    mix_bytes(value.data(), value.size());
  };
  const auto mix_image = [&](const std::shared_ptr<RgbaImage>& image) {
    const uintptr_t pointer =
        reinterpret_cast<uintptr_t>(image.get());
    mix_value(pointer);
    if (!image) return;
    mix_value(image->width);
    mix_value(image->height);
    mix_value(image->alpha_bounds_known);
    mix_value(image->alpha_opaque);
    mix_value(image->alpha_premultiplied);
    const auto revision = image_revisions_.find(image.get());
    const uint64_t value =
        revision == image_revisions_.end() ? 0 : revision->second;
    mix_value(value);
  };

  mix_value(destination.left);
  mix_value(destination.top);
  mix_value(destination.width);
  mix_value(destination.height);
  mix_value(excluded_alpha);
  Matrix root_world;
  double root_alpha = 1.0;
  bool root_visible = true;
  if (WorldTransform(root, &root_world, &root_alpha, &root_visible)) {
    mix_value(root_world.a);
    mix_value(root_world.b);
    mix_value(root_world.c);
    mix_value(root_world.d);
    mix_value(root_world.tx);
    mix_value(root_world.ty);
    mix_value(root_alpha);
    mix_value(root_visible);
  }

  for (const Layer* layer : ordered) {
    if (layer == nullptr || !IsDescendant(layer->id, root.id)) continue;
    mix_string(layer->id);
    mix_image(layer->image);
    mix_image(layer->mask);
    mix_image(layer->intermediate_render_mask);
    mix_value(layer->mask_uses_alpha);
    mix_value(layer->left);
    mix_value(layer->top);
    mix_value(layer->anchor_x);
    mix_value(layer->anchor_y);
    mix_value(layer->scale_x);
    mix_value(layer->scale_y);
    mix_value(layer->rotation);
    mix_value(layer->alpha);
    mix_value(layer->visible);
    mix_value(layer->reverse_x);
    mix_value(layer->reverse_y);
    mix_value(layer->has_clip);
    mix_value(layer->clip_left);
    mix_value(layer->clip_top);
    mix_value(layer->clip_width);
    mix_value(layer->clip_height);
    mix_value(layer->intermediate_render);
    mix_value(layer->intermediate_render_mask_uses_alpha);
    mix_value(layer->negative);
    mix_value(layer->grayscale);
    mix_value(layer->color_multiply);
    mix_value(layer->blend);
    mix_string(layer->shader);

    std::vector<std::string> constant_names;
    constant_names.reserve(layer->shader_constants.size());
    for (const auto& item : layer->shader_constants) {
      constant_names.push_back(item.first);
    }
    std::sort(constant_names.begin(), constant_names.end());
    mix_value(constant_names.size());
    for (const std::string& name : constant_names) {
      mix_string(name);
      const auto& constants = layer->shader_constants.at(name);
      mix_value(constants.size());
      if (!constants.empty()) {
        mix_bytes(constants.data(), constants.size() * sizeof(float));
      }
    }

    std::vector<std::string> texture_names;
    texture_names.reserve(layer->shader_textures.size());
    for (const auto& item : layer->shader_textures) {
      texture_names.push_back(item.first);
    }
    std::sort(texture_names.begin(), texture_names.end());
    mix_value(texture_names.size());
    for (const std::string& name : texture_names) {
      mix_string(name);
      mix_image(layer->shader_textures.at(name));
    }
  }
  return hash;
}

void ArtemisRenderer::InvalidateIntermediateCacheForLayer(
    const std::string& id) {
  for (auto iterator = intermediate_cache_.begin();
       iterator != intermediate_cache_.end();) {
    if (IsDescendant(iterator->first, id) ||
        IsDescendant(id, iterator->first)) {
      intermediate_cache_bytes_ -= std::min(
          intermediate_cache_bytes_, iterator->second.pixels.size());
      iterator = intermediate_cache_.erase(iterator);
    } else {
      ++iterator;
    }
  }
}

void ArtemisRenderer::StoreIntermediateCache(const std::string& id,
                                             IntermediateCache cache) {
  const auto previous = intermediate_cache_.find(id);
  if (previous != intermediate_cache_.end()) {
    intermediate_cache_bytes_ -= std::min(
        intermediate_cache_bytes_, previous->second.pixels.size());
  }
  cache.last_used = ++intermediate_cache_clock_;
  intermediate_cache_bytes_ += cache.pixels.size();
  intermediate_cache_.insert_or_assign(id, std::move(cache));

  while (intermediate_cache_bytes_ > kIntermediateCacheLimitBytes &&
         intermediate_cache_.size() > 1u) {
    auto oldest = intermediate_cache_.end();
    for (auto iterator = intermediate_cache_.begin();
         iterator != intermediate_cache_.end(); ++iterator) {
      if (iterator->first == id) continue;
      if (oldest == intermediate_cache_.end() ||
          iterator->second.last_used < oldest->second.last_used) {
        oldest = iterator;
      }
    }
    if (oldest == intermediate_cache_.end()) break;
    intermediate_cache_bytes_ -= std::min(
        intermediate_cache_bytes_, oldest->second.pixels.size());
    intermediate_cache_.erase(oldest);
  }
}

void ArtemisRenderer::CompositeIntermediate(
    const Layer& root, const std::vector<const Layer*>& ordered,
    const RenderTarget& destination, double excluded_alpha) {
  if (destination.pixels == nullptr || destination.width == 0u ||
      destination.height == 0u ||
      destination.pixels->size() !=
          static_cast<size_t>(destination.width) * destination.height * 4u ||
      root.intermediate_render == 0 || excluded_alpha <= 0.0) {
    return;
  }
  Matrix root_world;
  double root_world_alpha = 1.0;
  bool root_world_visible = true;
  if (!WorldTransform(root, &root_world, &root_world_alpha,
                      &root_world_visible) ||
      !root_world_visible || root_world_alpha <= 0.0) {
    return;
  }

  const bool has_mask = root.intermediate_render_mask &&
                        root.intermediate_render_mask->valid();
  const uint64_t fingerprint =
      IntermediateFingerprint(root, ordered, destination, excluded_alpha);
  auto cached = intermediate_cache_.find(root.id);
  if (cached != intermediate_cache_.end() &&
      cached->second.fingerprint == fingerprint) {
    cached->second.last_used = ++intermediate_cache_clock_;
    ++intermediate_cache_hits_;
  } else {
    ++intermediate_cache_misses_;
    double minimum_x = std::numeric_limits<double>::max();
    double minimum_y = std::numeric_limits<double>::max();
    double maximum_x = std::numeric_limits<double>::lowest();
    double maximum_y = std::numeric_limits<double>::lowest();
    bool has_bounds = false;
    if (has_mask) {
      const std::array<std::pair<double, double>, 4> corners = {{
          {0.0, 0.0},
          {static_cast<double>(root.intermediate_render_mask->width), 0.0},
          {0.0, static_cast<double>(root.intermediate_render_mask->height)},
          {static_cast<double>(root.intermediate_render_mask->width),
           static_cast<double>(root.intermediate_render_mask->height)},
      }};
      for (const auto& corner : corners) {
        const auto point = TransformPoint(root_world, corner.first,
                                          corner.second);
        minimum_x = std::min(minimum_x, point.first);
        minimum_y = std::min(minimum_y, point.second);
        maximum_x = std::max(maximum_x, point.first);
        maximum_y = std::max(maximum_y, point.second);
      }
      has_bounds = true;
    } else {
      for (const Layer* item : ordered) {
        if (!IsDescendant(item->id, root.id) || !item->visible ||
            !item->image || !item->image->valid()) {
          continue;
        }
        double left = 0.0;
        double top = 0.0;
        double width = 0.0;
        double height = 0.0;
        if (!GetLayerBounds(item->id, &left, &top, &width, &height)) continue;
        minimum_x = std::min(minimum_x, left);
        minimum_y = std::min(minimum_y, top);
        maximum_x = std::max(maximum_x, left + width);
        maximum_y = std::max(maximum_y, top + height);
        has_bounds = true;
      }
    }
    if (!has_bounds) return;
    const int destination_right =
        destination.left + static_cast<int>(destination.width);
    const int destination_bottom =
        destination.top + static_cast<int>(destination.height);
    const int render_left = std::max(
        destination.left, static_cast<int>(std::floor(minimum_x)));
    const int render_top = std::max(
        destination.top, static_cast<int>(std::floor(minimum_y)));
    const int render_right = std::min(
        destination_right, static_cast<int>(std::ceil(maximum_x)));
    const int render_bottom = std::min(
        destination_bottom, static_cast<int>(std::ceil(maximum_y)));
    if (render_right <= render_left || render_bottom <= render_top) return;

    // CLayerSet::DisplayChildren allocates its target from the descendant
    // envelope (or the mask dimensions), not from the whole stage.
    IntermediateCache rebuilt;
    rebuilt.fingerprint = fingerprint;
    rebuilt.left = render_left;
    rebuilt.top = render_top;
    rebuilt.width = static_cast<uint32_t>(render_right - render_left);
    rebuilt.height = static_cast<uint32_t>(render_bottom - render_top);
    rebuilt.pixels.assign(
        static_cast<size_t>(rebuilt.width) * rebuilt.height * 4u, 0u);
    RenderTarget intermediate_target{
        &rebuilt.pixels, rebuilt.left, rebuilt.top,
        rebuilt.width, rebuilt.height};
    std::string nested_subtree;
    for (const Layer* item : ordered) {
      if (!IsDescendant(item->id, root.id)) continue;
      if (!nested_subtree.empty()) {
        if (IsDescendant(item->id, nested_subtree)) continue;
        nested_subtree.clear();
      }
      if (item != &root && item->intermediate_render != 0) {
        CompositeIntermediate(*item, ordered, intermediate_target,
                              root_world_alpha);
        nested_subtree = item->id;
        continue;
      }
      CompositeLayer(*item, intermediate_target, 1.0 / root_world_alpha);
    }
    rebuilt.alpha_opaque = true;
    for (size_t offset = 3; offset < rebuilt.pixels.size(); offset += 4u) {
      if (rebuilt.pixels[offset] != 255u) {
        rebuilt.alpha_opaque = false;
        break;
      }
    }
    StoreIntermediateCache(root.id, std::move(rebuilt));
    cached = intermediate_cache_.find(root.id);
    if (cached == intermediate_cache_.end()) return;
  }

  const IntermediateCache& intermediate = cached->second;

  Matrix root_inverse;
  if (has_mask && !Invert(root_world, &root_inverse)) return;
  const double group_alpha =
      std::clamp(root_world_alpha / excluded_alpha, 0.0, 1.0);
  if (!has_mask && group_alpha >= 1.0 && intermediate.alpha_opaque) {
    const size_t row_bytes = static_cast<size_t>(intermediate.width) * 4u;
    for (uint32_t local_y = 0; local_y < intermediate.height; ++local_y) {
      const int y = intermediate.top + static_cast<int>(local_y);
      const size_t destination_offset =
          (static_cast<size_t>(y - destination.top) * destination.width +
           static_cast<size_t>(intermediate.left - destination.left)) * 4u;
      const size_t source_offset =
          static_cast<size_t>(local_y) * intermediate.width * 4u;
      std::memcpy(destination.pixels->data() + destination_offset,
                  intermediate.pixels.data() + source_offset, row_bytes);
    }
    return;
  }
  for (uint32_t local_y = 0; local_y < intermediate.height;
       ++local_y) {
    const int y = intermediate.top + static_cast<int>(local_y);
    for (uint32_t local_x = 0; local_x < intermediate.width;
         ++local_x) {
      const int x = intermediate.left + static_cast<int>(local_x);
      const size_t source_offset =
          (static_cast<size_t>(local_y) * intermediate.width +
           local_x) * 4u;
      const uint8_t* source = intermediate.pixels.data() + source_offset;
      if (source[3] == 0u) continue;
      double mask_alpha = 1.0;
      if (has_mask) {
        // With an intermediate mask the native renderer sizes the offscreen
        // surface to the mask and renders children at local (0,0). It does
        // not stretch the mask to the child envelope.
        const auto local = TransformPoint(
            root_inverse, static_cast<double>(x) + 0.5,
            static_cast<double>(y) + 0.5);
        if (local.first < 0.0 || local.second < 0.0 ||
            local.first >= root.intermediate_render_mask->width ||
            local.second >= root.intermediate_render_mask->height) {
          continue;
        }
        mask_alpha = MaskAlpha(
            *root.intermediate_render_mask,
            root.intermediate_render_mask_uses_alpha,
            static_cast<uint32_t>(std::floor(local.first)),
            static_cast<uint32_t>(std::floor(local.second)));
      }
      const size_t destination_offset =
          (static_cast<size_t>(y - destination.top) * destination.width +
           static_cast<size_t>(x - destination.left)) * 4u;
      BlendPixel(destination.pixels, destination_offset, source[0], source[1],
                 source[2],
                 static_cast<double>(source[3]) / 255.0 * group_alpha *
                     mask_alpha,
                 BlendMode::kNormal);
    }
  }
}

void ArtemisRenderer::Composite() {
  if (frame_.empty()) return;
  const auto composite_started = std::chrono::steady_clock::now();
  const auto record_composite_cost = [&]() {
    const double sample_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - composite_started).count();
    composite_cost_ms_ = composite_cost_ms_ == 0.0
        ? sample_ms
        : composite_cost_ms_ * 0.875 + sample_ms * 0.125;
  };
  if (avoid_surface_ != nullptr && avoid_surface_->valid()) {
    if (avoid_surface_->width == width_ && avoid_surface_->height == height_) {
      frame_ = avoid_surface_->pixels;
    } else {
      frame_ = Resample(*avoid_surface_, width_, height_).pixels;
    }
    ++frame_serial_;
    dirty_ = false;
    dirty_region_ = DirtyRegion{};
    dirty_region_valid_ = false;
    RefreshEmoteBounds();
    record_composite_cost();
    return;
  }

  const bool use_dirty_region =
      dirty_region_valid_ && dirty_region_.valid() &&
      !transition_.active && !surface_barrier_stage_active_ &&
      !native_dialog_.active;
  DirtyRegion target_region = use_dirty_region
                                  ? dirty_region_
                                  : DirtyRegion{0, 0,
                                                static_cast<int>(width_),
                                                static_cast<int>(height_)};
  const uint32_t target_width =
      static_cast<uint32_t>(target_region.right - target_region.left);
  const uint32_t target_height =
      static_cast<uint32_t>(target_region.bottom - target_region.top);
  std::vector<uint8_t> region_frame;
  std::vector<uint8_t>* target_pixels = &frame_;
  if (use_dirty_region) {
    region_frame.assign(
        static_cast<size_t>(target_width) * target_height * 4u, 0u);
    target_pixels = &region_frame;
  } else {
    std::fill(frame_.begin(), frame_.end(), 0);
  }
  std::vector<const Layer*> ordered;
  ordered.reserve(layers_.size());
  for (const auto& item : layers_) ordered.push_back(&item.second);
  std::sort(ordered.begin(), ordered.end(), [this](const Layer* left,
                                                   const Layer* right) {
    return LayerStackLess(left, right);
  });
  RenderTarget frame_target{target_pixels, target_region.left,
                            target_region.top, target_width, target_height};
  std::string intermediate_subtree;
  for (const Layer* layer : ordered) {
    // CStage::Display draws ordinary/layered stage nodes first, followed by
    // every unlayered CArtemisTextLayer in its dedicated text-layer pass.
    // Unlayered text is persistent and is not limited to the currently
    // selected chgmsg target.
    if (layer->source == "__artemis_message__" &&
        !text_renderer_->IsSurfaceLayered(layer->id)) {
      continue;
    }
    if (!intermediate_subtree.empty()) {
      if (IsDescendant(layer->id, intermediate_subtree)) continue;
      intermediate_subtree.clear();
    }
    if (layer->intermediate_render != 0) {
      CompositeIntermediate(*layer, ordered, frame_target, 1.0);
      intermediate_subtree = layer->id;
    } else {
      CompositeLayer(*layer, frame_target);
    }
  }
  for (const Layer* layer : ordered) {
    if (layer->source == "__artemis_message__" &&
        !text_renderer_->IsSurfaceLayered(layer->id)) {
      CompositeLayer(*layer, frame_target);
    }
  }
  if (use_dirty_region) {
    const size_t row_bytes = static_cast<size_t>(target_width) * 4u;
    for (uint32_t row = 0; row < target_height; ++row) {
      uint8_t* destination = frame_.data() +
          (static_cast<size_t>(target_region.top + static_cast<int>(row)) *
               width_ +
           static_cast<size_t>(target_region.left)) * 4u;
      const uint8_t* source =
          region_frame.data() + static_cast<size_t>(row) * row_bytes;
      std::memcpy(destination, source, row_bytes);
    }
  } else {
    CompositeNativeDialog();
    RefreshEmoteBounds();
  }
  ++frame_serial_;
  dirty_ = false;
  dirty_region_ = DirtyRegion{};
  dirty_region_valid_ = false;
  record_composite_cost();
}

}  // namespace aetherinternal::artemis::runtime
