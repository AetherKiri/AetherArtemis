#include "ArtemisStateCodec.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>

#include "zlib.h"

#include "Sha1.h"

namespace aetherinternal::artemis::runtime {
namespace {

constexpr std::array<uint8_t, 8> kMagic = {'A', 'E', 'T', 'H', 'S', 'A', 'V', 'E'};
// Version 4 records tween-driven layer deletion. Earlier Aether journals can
// retain completed delete tweens and resurrect their layers on load.
constexpr uint32_t kVersion = 4;
constexpr size_t kHeaderSize = 8u + 4u + 8u + 20u;
constexpr std::array<uint8_t, 3> kNativeMagic = {'B', 'O', 'W'};
constexpr uint8_t kNativeSaveType = 'S';
constexpr uint32_t kNativeSaveVersion = 1003;
constexpr size_t kNativeHeaderSize = 3u + 1u + 4u + 4u;
constexpr size_t kLegacyNativeHeaderSize = 3u + 1u + 4u;
// Native field IDs currently occupy the small integer range. CSerializer
// deliberately ignores directory entries which the receiving object does not
// request, so this extension remains forwards-compatible with the original
// runtime while retaining its extension state.
constexpr uint32_t kAetherNativeExtensionField = 0x48544541u;  // "AETH"
constexpr uint64_t kMaximumPayloadSize = 256u * 1024u * 1024u;
// Native CSaveData trusts its 32-bit serializer length. Keep a defensive cap,
// but allow valid content-heavy BOWS saves that exceed Aether's own payload
// limit (Winter Kiss produces a 272,180,052-byte serializer).
constexpr uint64_t kMaximumNativeSerializerSize = 512u * 1024u * 1024u;
constexpr uint32_t kMaximumCollectionSize = 2u * 1024u * 1024u;
constexpr uint32_t kMaximumStringSize = 32u * 1024u * 1024u;

void SetError(std::string* error, std::string message) {
  if (error != nullptr) *error = std::move(message);
}

std::string Lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char character) {
                   return static_cast<char>(std::tolower(character));
                 });
  return value;
}

std::vector<std::string> SplitNativeStringList(const std::string& value) {
  std::vector<std::string> result;
  size_t begin = 0;
  while (begin <= value.size()) {
    const size_t end = value.find(',', begin);
    std::string item =
        value.substr(begin, end == std::string::npos
                                ? std::string::npos
                                : end - begin);
    if (!item.empty()) result.push_back(std::move(item));
    if (end == std::string::npos) break;
    begin = end + 1u;
  }
  return result;
}

std::string JoinNativeStringList(const std::vector<std::string>& values) {
  std::string result;
  for (const std::string& value : values) {
    if (!result.empty()) result.push_back(',');
    result += value;
  }
  return result;
}

struct NativeFontProperty {
  std::string face;
  std::string ruby_face;
  float left = 50;
  float top = 50;
  float width = 700;
  float height = 500;
  float entire_anchor_x = 0;
  float entire_anchor_y = 0;
  uint8_t anchor_center = 1;
  float entire_alpha = 255;
  float entire_x_scale = 100;
  float entire_y_scale = 100;
  float entire_rotate = 0;
  uint32_t layer_mode = 0;
  uint8_t visible = 1;
  float alpha = 255;
  float x_scale = 100;
  float y_scale = 100;
  float rotate = 0;
  uint32_t size = 24;
  uint32_t shadow = 0;
  uint32_t outline = 0;
  uint32_t ruby_size = 12;
  uint32_t ruby_shadow = 0;
  uint32_t ruby_outline = 0;
  float space_top = 0;
  float space_middle = 0;
  float space_bottom = 0;
  float kerning = 0;
  float ruby_kerning = 0;
  uint32_t color = 0xff000000u;
  uint32_t shadow_color = 0xff000000u;
  uint32_t outline_color = 0xff000000u;
  uint32_t align = 0;
  uint32_t style = 1;
  uint8_t vertical = 0;
  uint8_t hung = 1;
  uint32_t overflow = 0;
};

struct NativeTextTweenInfo {
  uint32_t property = 0;
  uint8_t entire = 0;
  uint32_t easing = 31;
  float difference = 0;
  uint32_t duration_ms = 0;
  uint32_t delay_ms = 0;
  uint8_t random_delay = 0;
  uint32_t assignment_cursor = 0;
  uint8_t outgoing = 0;
};

struct NativeGlyphInfo {
  uint8_t homing = 0;
  uint8_t normal_enabled = 0;
  uint8_t page_break_enabled = 0;
  std::string normal_layer;
  std::string page_break_layer;
  int32_t normal_left = 0;
  int32_t normal_top = 0;
  int32_t page_break_left = 0;
  int32_t page_break_top = 0;
};

struct NativeIconInfo {
  uint8_t enabled = 0;
  std::string layer;
};

using NativeKeyConfig = std::map<int32_t, std::set<int32_t>>;

const NativeKeyConfig& NativeDefaultKeyConfig() {
  // CArtemisKeyConfig's constructors in main, compatible and compatible-v2
  // build the same 17 role entries.
  static const NativeKeyConfig roles = {
      {0, {1}},
      {1, {27, 139}},
      {2, {8, 27, 139}},
      {3, {8, 154}},
      {4, {1, 8, 27, 139, 140, 143, 151, 152, 153, 154}},
      {5, {151}},
      {6, {8, 27, 139}},
      {7, {151}},
      {8, {153}},
      {9, {143}},
      {10, {1, 8, 27, 139, 140, 143, 151, 152, 153, 154}},
      {11, {8, 27, 139, 140, 143, 151, 152, 153, 154}},
      {12, {152}},
      {13, {1, 8, 27, 139, 140, 143, 151, 152, 153, 154}},
      {14, {140}},
      {15, {}},
      {16, {}}};
  return roles;
}

const script::Value* NativeAttribute(const script::RuntimeTag& tag,
                                     const char* name) {
  const auto found = tag.attributes.find(name);
  return found == tag.attributes.end() ? nullptr : &found->second;
}

uint32_t NativeUnsignedAttribute(const script::RuntimeTag& tag,
                                 const char* name, uint32_t fallback) {
  const script::Value* value = NativeAttribute(tag, name);
  if (value == nullptr) return fallback;
  return static_cast<uint32_t>(std::clamp<double>(
      std::round(value->ToNumber()), 0,
      std::numeric_limits<uint32_t>::max()));
}

std::string NativeRootLayerId(const std::string& id) {
  const size_t separator = id.find('.');
  return id.substr(0, separator);
}

void EraseNativeRoot(std::vector<std::string>* roots,
                     const std::string& root) {
  if (roots == nullptr) return;
  roots->erase(std::remove(roots->begin(), roots->end(), root), roots->end());
}

std::vector<std::string> NativeRootLayerOrder(
    const std::vector<script::RuntimeTag>& journal) {
  std::vector<std::string> roots;
  const auto contains = [&](const std::string& root) {
    return std::find(roots.begin(), roots.end(), root) != roots.end();
  };
  const auto insert_if_missing = [&](const std::string& root) {
    if (!root.empty() && !contains(root)) roots.push_back(root);
  };
  for (const script::RuntimeTag& tag : journal) {
    const std::string command = Lower(tag.name);
    if (command == "__aether_restore_runtime_state") {
      if (const script::Value* order =
              NativeAttribute(tag, "root_layer_order")) {
        roots = SplitNativeStringList(order->ToString());
      }
      continue;
    }
    if (command == "reset" || command == "clear_all_layer") {
      roots.clear();
      continue;
    }
    const script::Value* id_value = NativeAttribute(tag, "id");
    if (id_value == nullptr) continue;
    const std::string id = id_value->ToString();
    const std::string root = NativeRootLayerId(id);
    if (root.empty()) continue;
    if (command == "lydel" || command == "lydel2" ||
        command == "animedel") {
      if (id == root) EraseNativeRoot(&roots, root);
      continue;
    }
    if (command == "lyrename" && id == root) {
      const script::Value* target = NativeAttribute(tag, "to");
      if (target == nullptr) target = NativeAttribute(tag, "name");
      const std::string renamed =
          target == nullptr ? std::string{} : NativeRootLayerId(target->ToString());
      if (renamed == root) continue;
      if (std::find(roots.begin(), roots.end(), root) != roots.end() &&
          !renamed.empty()) {
        EraseNativeRoot(&roots, renamed);
        const auto found = std::find(roots.begin(), roots.end(), root);
        if (found != roots.end()) *found = renamed;
      }
      continue;
    }
    const bool animation_init =
        command == "anime" &&
        Lower(NativeAttribute(tag, "mode") == nullptr
                  ? std::string{}
                  : NativeAttribute(tag, "mode")->ToString()) == "init";
    const bool replaces =
        command == "lyc" || command == "video" || animation_init;
    if (replaces && id == root) {
      EraseNativeRoot(&roots, root);
      roots.push_back(root);
      continue;
    }
    if (replaces || command == "lyprop" || command == "lytween" ||
        command == "lyshader" || command == "lyedit") {
      insert_if_missing(root);
    }
  }
  return roots;
}

bool HasExplicitNativeRootLayerOrder(
    const std::vector<script::RuntimeTag>& journal) {
  return std::any_of(journal.begin(), journal.end(),
                     [](const script::RuntimeTag& tag) {
                       return Lower(tag.name) ==
                                  "__aether_restore_runtime_state" &&
                              NativeAttribute(tag, "root_layer_order") !=
                                  nullptr;
                     });
}

void PreserveNativeRootLayerOrder(
    const std::vector<std::string>& roots, ArtemisStateSnapshot* snapshot) {
  if (snapshot == nullptr || roots.empty()) return;
  auto state = std::find_if(
      snapshot->runtime_journal.rbegin(), snapshot->runtime_journal.rend(),
      [](const script::RuntimeTag& tag) {
        return Lower(tag.name) == "__aether_restore_runtime_state";
      });
  if (state == snapshot->runtime_journal.rend()) {
    script::RuntimeTag restored;
    restored.name = "__aether_restore_runtime_state";
    snapshot->runtime_journal.push_back(std::move(restored));
    state = snapshot->runtime_journal.rbegin();
  }
  state->attributes.insert_or_assign(
      "root_layer_order", script::Value(JoinNativeStringList(roots)));
}

uint32_t NativeColorAttribute(const script::RuntimeTag& tag,
                              const char* name, uint32_t fallback) {
  const script::Value* value = NativeAttribute(tag, name);
  if (value == nullptr) return fallback;
  std::string text = value->ToString();
  if (!text.empty() && text.front() == '#') text.erase(text.begin());
  if (text.size() > 2u && text[0] == '0' &&
      (text[1] == 'x' || text[1] == 'X')) {
    text.erase(0, 2);
  }
  if (text.empty()) return fallback;
  char* end = nullptr;
  const unsigned long parsed = std::strtoul(text.c_str(), &end, 16);
  return end != text.c_str() && *end == '\0'
             ? static_cast<uint32_t>(parsed)
             : fallback;
}

void ApplyNativeFontAttributes(NativeFontProperty* property,
                               const script::RuntimeTag& tag) {
  if (property == nullptr) return;
  const auto string_attribute = [&](const char* name,
                                    const std::string& fallback) {
    const script::Value* value = NativeAttribute(tag, name);
    return value == nullptr ? fallback : value->ToString();
  };
  const auto float_attribute = [&](const char* name, float fallback) {
    const script::Value* value = NativeAttribute(tag, name);
    return value == nullptr ? fallback
                            : static_cast<float>(value->ToNumber());
  };
  const auto bool_attribute = [&](const char* name, uint8_t fallback) {
    const script::Value* value = NativeAttribute(tag, name);
    return value == nullptr ? fallback
                            : static_cast<uint8_t>(value->ToBoolean());
  };
  property->face = string_attribute("face", property->face);
  property->ruby_face = string_attribute("rubyface", property->ruby_face);
  property->left = float_attribute("left", property->left);
  property->top = float_attribute("top", property->top);
  property->width = float_attribute("width", property->width);
  property->height = float_attribute("height", property->height);
  property->entire_anchor_x =
      float_attribute("entireanchorx", property->entire_anchor_x);
  property->entire_anchor_y =
      float_attribute("entireanchory", property->entire_anchor_y);
  property->anchor_center =
      bool_attribute("anchorcenter", property->anchor_center);
  property->entire_alpha =
      float_attribute("entirealpha", property->entire_alpha);
  property->entire_x_scale =
      float_attribute("entirexscale", property->entire_x_scale);
  property->entire_y_scale =
      float_attribute("entireyscale", property->entire_y_scale);
  property->entire_rotate =
      float_attribute("entirerotate", property->entire_rotate);
  property->visible = bool_attribute("visible", property->visible);
  property->alpha = float_attribute("alpha", property->alpha);
  property->x_scale = float_attribute("xscale", property->x_scale);
  property->y_scale = float_attribute("yscale", property->y_scale);
  property->rotate = float_attribute("rotate", property->rotate);
  property->size = NativeUnsignedAttribute(tag, "size", property->size);
  property->shadow =
      NativeUnsignedAttribute(tag, "shadow", property->shadow);
  property->outline =
      NativeUnsignedAttribute(tag, "outline", property->outline);
  property->ruby_size =
      NativeUnsignedAttribute(tag, "rubysize", property->ruby_size);
  property->ruby_shadow =
      NativeUnsignedAttribute(tag, "rubyshadow", property->ruby_shadow);
  property->ruby_outline =
      NativeUnsignedAttribute(tag, "rubyoutline", property->ruby_outline);
  property->space_top = float_attribute("spacetop", property->space_top);
  property->space_middle =
      float_attribute("spacemiddle", property->space_middle);
  property->space_bottom =
      float_attribute("spacebottom", property->space_bottom);
  property->kerning = float_attribute("kerning", property->kerning);
  property->ruby_kerning =
      float_attribute("rubykerning", property->ruby_kerning);
  property->color = NativeColorAttribute(tag, "color", property->color);
  property->shadow_color =
      NativeColorAttribute(tag, "shadowcolor", property->shadow_color);
  property->outline_color =
      NativeColorAttribute(tag, "outlinecolor", property->outline_color);
  property->vertical = bool_attribute("vertical", property->vertical);
  property->hung = bool_attribute("hung", property->hung);
  property->overflow =
      NativeUnsignedAttribute(tag, "overflow", property->overflow);

  if (const script::Value* mode = NativeAttribute(tag, "layermode")) {
    const std::string value = Lower(mode->ToString());
    if (value == "normal") property->layer_mode = 0;
    else if (value == "add") property->layer_mode = 1;
    else if (value == "multiply") property->layer_mode = 2;
    else if (value == "screen") property->layer_mode = 4;
  }
  if (const script::Value* alignment = NativeAttribute(tag, "align")) {
    const std::string value = Lower(alignment->ToString());
    if (value == "left") property->align = 0;
    else if (value == "center") property->align = 1;
    else if (value == "right") property->align = 2;
    else if (value == "equalize" || value == "justify" ||
             value == "justified") {
      property->align = 3;
    }
  }
  if (const script::Value* style = NativeAttribute(tag, "style")) {
    property->style = 0;
    std::string value = Lower(style->ToString());
    for (char& character : value) {
      if (character == '|' || character == ';' ||
          std::isspace(static_cast<unsigned char>(character))) {
        character = ',';
      }
    }
    size_t begin = 0;
    while (begin <= value.size()) {
      const size_t end = value.find(',', begin);
      const std::string item = value.substr(
          begin, end == std::string::npos ? std::string::npos : end - begin);
      if (item == "single") property->style |= 0x1u;
      else if (item == "shadow") property->style |= 0x2u;
      else if (item == "outline") property->style |= 0x4u;
      else if (item == "outline_shadow") property->style |= 0x6u;
      else if (item == "bold") property->style |= 0x8u;
      else if (item == "italic") property->style |= 0x10u;
      else if (item == "underline") property->style |= 0x20u;
      else if (item == "strikeout") property->style |= 0x40u;
      if (end == std::string::npos) break;
      begin = end + 1u;
    }
  }
}

uint32_t NativeTweenEasing(const std::string& source) {
  static constexpr std::array<std::string_view, 30> kEasings = {
      "easein_quad",       "easeout_quad",       "easeinout_quad",
      "easein_cubic",      "easeout_cubic",      "easeinout_cubic",
      "easein_quart",      "easeout_quart",      "easeinout_quart",
      "easein_quint",      "easeout_quint",      "easeinout_quint",
      "easein_expo",       "easeout_expo",       "easeinout_expo",
      "easein_circ",       "easeout_circ",       "easeinout_circ",
      "easein_sine",       "easeout_sine",       "easeinout_sine",
      "easein_back",       "easeout_back",       "easeinout_back",
      "easein_elastic",    "easeout_elastic",    "easeinout_elastic",
      "easein_bounce",     "easeout_bounce",     "easeinout_bounce"};
  const std::string easing = Lower(source);
  const auto found = std::find(kEasings.begin(), kEasings.end(), easing);
  return found == kEasings.end()
             ? 31u
             : static_cast<uint32_t>(
                   std::distance(kEasings.begin(), found) + 1);
}

const char* NativeTweenEasingName(uint32_t easing) {
  static constexpr std::array<const char*, 30> kEasings = {
      "easein_quad",       "easeout_quad",       "easeinout_quad",
      "easein_cubic",      "easeout_cubic",      "easeinout_cubic",
      "easein_quart",      "easeout_quart",      "easeinout_quart",
      "easein_quint",      "easeout_quint",      "easeinout_quint",
      "easein_expo",       "easeout_expo",       "easeinout_expo",
      "easein_circ",       "easeout_circ",       "easeinout_circ",
      "easein_sine",       "easeout_sine",       "easeinout_sine",
      "easein_back",       "easeout_back",       "easeinout_back",
      "easein_elastic",    "easeout_elastic",    "easeinout_elastic",
      "easein_bounce",     "easeout_bounce",     "easeinout_bounce"};
  return easing >= 1u && easing <= kEasings.size()
             ? kEasings[easing - 1u]
             : "linear";
}

NativeTextTweenInfo NativeTextTweenFromTag(
    const script::RuntimeTag& tag, bool outgoing) {
  NativeTextTweenInfo tween;
  tween.outgoing = static_cast<uint8_t>(outgoing);
  std::string parameter =
      NativeAttribute(tag, "param") == nullptr
          ? std::string()
          : Lower(NativeAttribute(tag, "param")->ToString());
  if (parameter.rfind("entire", 0) == 0) {
    tween.entire = 1;
    parameter.erase(0, 6);
  }
  if (parameter == "left") tween.property = 0;
  else if (parameter == "top") tween.property = 1;
  else if (parameter == "alpha") tween.property = 2;
  else if (parameter == "xscale") tween.property = 3;
  else if (parameter == "yscale") tween.property = 4;
  else if (parameter == "rotate") tween.property = 5;
  const script::Value* difference = NativeAttribute(tag, "diff");
  tween.difference =
      difference == nullptr ? 0.0f
                            : static_cast<float>(difference->ToNumber());
  if (tween.property == 2) tween.difference /= 255.0f;
  else if (tween.property == 3 || tween.property == 4)
    tween.difference /= 100.0f;
  const script::Value* easing = NativeAttribute(tag, "ease");
  tween.easing =
      NativeTweenEasing(easing == nullptr ? std::string() : easing->ToString());
  const script::Value* duration = NativeAttribute(tag, "time");
  if (duration == nullptr) duration = NativeAttribute(tag, "msec");
  tween.duration_ms = duration == nullptr
                          ? 0u
                          : static_cast<uint32_t>(std::clamp<double>(
                                std::round(duration->ToNumber()), 0,
                                std::numeric_limits<uint32_t>::max()));
  tween.delay_ms =
      NativeUnsignedAttribute(tag, "delay", 0);
  const script::Value* random = NativeAttribute(tag, "randomdelay");
  tween.random_delay =
      static_cast<uint8_t>(random != nullptr && random->ToBoolean());
  return tween;
}

class Writer {
 public:
  void U8(uint8_t value) { bytes.push_back(value); }
  void U32(uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
      bytes.push_back(static_cast<uint8_t>(value >> shift));
    }
  }
  void U64(uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
      bytes.push_back(static_cast<uint8_t>(value >> shift));
    }
  }
  bool String(const std::string& value, std::string* error) {
    if (value.size() > kMaximumStringSize) {
      SetError(error, "Artemis save contains a string larger than 32 MiB");
      return false;
    }
    U32(static_cast<uint32_t>(value.size()));
    bytes.insert(bytes.end(), value.begin(), value.end());
    return true;
  }
  bool ValueData(const script::Value& value, std::string* error) {
    if (value.is_null()) {
      U8(0);
    } else if (value.is_number()) {
      U8(1);
      const double number = value.ToNumber();
      uint64_t bits = 0;
      static_assert(sizeof(bits) == sizeof(number));
      std::memcpy(&bits, &number, sizeof(bits));
      U64(bits);
    } else if (value.is_bool()) {
      U8(2);
      U8(value.ToBoolean() ? 1 : 0);
    } else {
      U8(3);
      return String(value.ToString(), error);
    }
    return true;
  }
  bool FrameData(const script::VariableStore::Frame& frame,
                 std::string* error) {
    if (frame.size() > kMaximumCollectionSize) {
      SetError(error, "Artemis save variable table is too large");
      return false;
    }
    std::vector<const script::VariableStore::Frame::value_type*> ordered;
    ordered.reserve(frame.size());
    for (const auto& item : frame) ordered.push_back(&item);
    std::sort(ordered.begin(), ordered.end(), [](const auto* left,
                                                 const auto* right) {
      return left->first < right->first;
    });
    U32(static_cast<uint32_t>(ordered.size()));
    for (const auto* item : ordered) {
      if (!String(item->first, error) || !ValueData(item->second, error)) {
        return false;
      }
    }
    return true;
  }
  bool Tag(const script::RuntimeTag& tag, std::string* error) {
    if (!String(tag.name, error)) return false;
    if (!FrameData(tag.attributes, error)) return false;
    if (tag.positional.size() > kMaximumCollectionSize) {
      SetError(error, "Artemis save tag has too many positional values");
      return false;
    }
    U32(static_cast<uint32_t>(tag.positional.size()));
    for (const auto& value : tag.positional) {
      if (!ValueData(value, error)) return false;
    }
    return true;
  }

  std::vector<uint8_t> bytes;
};

class Reader {
 public:
  Reader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

  bool U8(uint8_t* output) {
    if (remaining() < 1u) return false;
    *output = data_[cursor_++];
    return true;
  }
  bool U32(uint32_t* output) {
    if (remaining() < 4u) return false;
    *output = static_cast<uint32_t>(data_[cursor_]) |
              static_cast<uint32_t>(data_[cursor_ + 1u]) << 8u |
              static_cast<uint32_t>(data_[cursor_ + 2u]) << 16u |
              static_cast<uint32_t>(data_[cursor_ + 3u]) << 24u;
    cursor_ += 4u;
    return true;
  }
  bool U64(uint64_t* output) {
    if (remaining() < 8u) return false;
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 8) {
      value |= static_cast<uint64_t>(data_[cursor_++]) << shift;
    }
    *output = value;
    return true;
  }
  bool String(std::string* output) {
    uint32_t length = 0;
    if (!U32(&length) || length > kMaximumStringSize || remaining() < length) {
      return false;
    }
    output->assign(reinterpret_cast<const char*>(data_ + cursor_), length);
    cursor_ += length;
    return true;
  }
  bool ValueData(script::Value* output) {
    uint8_t type = 0;
    if (!U8(&type)) return false;
    if (type == 0) {
      *output = script::Value();
      return true;
    }
    if (type == 1) {
      uint64_t bits = 0;
      double number = 0;
      if (!U64(&bits)) return false;
      std::memcpy(&number, &bits, sizeof(number));
      *output = script::Value(number);
      return true;
    }
    if (type == 2) {
      uint8_t boolean = 0;
      if (!U8(&boolean) || boolean > 1u) return false;
      *output = script::Value(boolean != 0);
      return true;
    }
    if (type == 3) {
      std::string value;
      if (!String(&value)) return false;
      *output = script::Value(std::move(value));
      return true;
    }
    return false;
  }
  bool FrameData(script::VariableStore::Frame* output) {
    uint32_t count = 0;
    if (!U32(&count) || count > kMaximumCollectionSize) return false;
    output->clear();
    output->reserve(count);
    for (uint32_t index = 0; index < count; ++index) {
      std::string name;
      script::Value value;
      if (!String(&name) || !ValueData(&value) || name.empty() ||
          !output->emplace(std::move(name), std::move(value)).second) {
        return false;
      }
    }
    return true;
  }
  bool Tag(script::RuntimeTag* output) {
    output->attributes.clear();
    output->positional.clear();
    if (!String(&output->name) || !FrameData(&output->attributes)) return false;
    uint32_t count = 0;
    if (!U32(&count) || count > kMaximumCollectionSize) return false;
    output->positional.reserve(count);
    for (uint32_t index = 0; index < count; ++index) {
      script::Value value;
      if (!ValueData(&value)) return false;
      output->positional.push_back(std::move(value));
    }
    return true;
  }
  size_t remaining() const { return size_ - cursor_; }

 private:
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  size_t cursor_ = 0;
};

bool WriteTags(Writer* writer, const std::vector<script::RuntimeTag>& tags,
               std::string* error) {
  if (tags.size() > kMaximumCollectionSize) {
    SetError(error, "Artemis save command collection is too large");
    return false;
  }
  writer->U32(static_cast<uint32_t>(tags.size()));
  for (const auto& tag : tags) {
    if (!writer->Tag(tag, error)) return false;
  }
  return true;
}

bool ReadTags(Reader* reader, std::vector<script::RuntimeTag>* tags) {
  uint32_t count = 0;
  if (!reader->U32(&count) || count > kMaximumCollectionSize) return false;
  tags->clear();
  tags->resize(count);
  for (auto& tag : *tags) {
    if (!reader->Tag(&tag)) return false;
  }
  return true;
}

bool ReadLe32At(const uint8_t* data, size_t size, size_t offset,
                uint32_t* output) {
  if (data == nullptr || output == nullptr || offset > size ||
      size - offset < 4u) {
    return false;
  }
  *output = static_cast<uint32_t>(data[offset]) |
            static_cast<uint32_t>(data[offset + 1u]) << 8u |
            static_cast<uint32_t>(data[offset + 2u]) << 16u |
            static_cast<uint32_t>(data[offset + 3u]) << 24u;
  return true;
}

bool ReadLe64At(const uint8_t* data, size_t size, size_t offset,
                uint64_t* output) {
  if (data == nullptr || output == nullptr || offset > size ||
      size - offset < 8u) {
    return false;
  }
  uint64_t value = 0;
  for (unsigned shift = 0; shift < 64; shift += 8) {
    value |= static_cast<uint64_t>(data[offset + shift / 8u]) << shift;
  }
  *output = value;
  return true;
}

struct NativeScope {
  uint32_t start = 0;
  std::vector<std::pair<uint32_t, uint32_t>> fields;
};

class NativeSerializerWriter {
 public:
  NativeSerializerWriter() {
    scopes_.push_back(NativeScope{});
    stack_.push_back(0);
  }

  bool Field(uint32_t id, std::string* error) {
    if (bytes_.size() > std::numeric_limits<uint32_t>::max()) {
      SetError(error, "Artemis save serializer stream exceeds 4 GiB");
      return false;
    }
    scopes_[stack_.back()].fields.emplace_back(
        id, static_cast<uint32_t>(bytes_.size()));
    return true;
  }

  bool BeginObject(uint32_t id, std::string* error) {
    if (id != 0 && !Field(id, error)) return false;
    if (bytes_.size() > std::numeric_limits<uint32_t>::max()) {
      SetError(error, "Artemis save serializer stream exceeds 4 GiB");
      return false;
    }
    const size_t scope = scopes_.size();
    scopes_.push_back(
        NativeScope{static_cast<uint32_t>(bytes_.size()), {}});
    stack_.push_back(scope);
    return true;
  }

  void EndObject() {
    if (stack_.size() > 1u) {
      completed_.push_back(stack_.back());
      stack_.pop_back();
    }
  }

  void U8(uint8_t value) { bytes_.push_back(value); }
  void U32(uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
      bytes_.push_back(static_cast<uint8_t>(value >> shift));
    }
  }
  void F32(float value) {
    uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    U32(bits);
  }
  bool String(const std::string& value, std::string* error) {
    if (value.size() > kMaximumStringSize) {
      SetError(error, "Artemis save contains a string larger than 32 MiB");
      return false;
    }
    U32(static_cast<uint32_t>(value.size()));
    bytes_.insert(bytes_.end(), value.begin(), value.end());
    return true;
  }

  bool StringCollection(uint32_t field,
                        const std::vector<std::string>& values,
                        std::string* error) {
    if (values.size() > kMaximumCollectionSize || !Field(field, error)) {
      SetError(error, "Artemis native string collection is too large");
      return false;
    }
    U32(static_cast<uint32_t>(values.size()));
    for (const std::string& value : values) {
      if (!String(value, error)) return false;
    }
    return true;
  }

  bool ByteField(uint32_t field, uint8_t value, std::string* error) {
    if (!Field(field, error)) return false;
    U8(value);
    return true;
  }

  bool WordField(uint32_t field, uint32_t value, std::string* error) {
    if (!Field(field, error)) return false;
    U32(value);
    return true;
  }

  bool StringField(uint32_t field, const std::string& value,
                   std::string* error) {
    return Field(field, error) && String(value, error);
  }

  bool StringMap(const script::VariableStore::Frame& values,
                 bool native_save_filter, std::string* error) {
    std::vector<const script::VariableStore::Frame::value_type*> ordered;
    ordered.reserve(values.size());
    for (const auto& item : values) {
      // CArtemisVariables::Serialize deliberately excludes g./s./t. from an
      // ordinary save. Those namespaces are persisted by BOWG/BOWX files.
      if (native_save_filter && item.first.size() >= 2u &&
          item.first[1] == '.' &&
          (item.first[0] == 'g' || item.first[0] == 's' ||
           item.first[0] == 't')) {
        continue;
      }
      ordered.push_back(&item);
    }
    std::sort(ordered.begin(), ordered.end(),
              [](const auto* left, const auto* right) {
                return left->first < right->first;
              });
    if (ordered.size() > kMaximumCollectionSize) {
      SetError(error, "Artemis native variable table is too large");
      return false;
    }
    U32(static_cast<uint32_t>(ordered.size()));
    for (const auto* item : ordered) {
      if (!String(item->first, error) ||
          !String(item->second.ToString(), error)) {
        return false;
      }
    }
    return true;
  }

  bool ArtemisVariables(const script::VariableStore::Frame& values,
                        std::string* error,
                        bool native_save_filter = true) {
    if (!Field(1, error)) return false;
    U32(0);  // std::set<char>, unused by restored scenario variables.
    if (!Field(2, error) ||
        !StringMap(values, native_save_filter, error)) {
      return false;
    }
    if (!Field(3, error)) return false;
    U32(0);  // nested CArtemisVariables deque
    return true;
  }

  bool ScriptBlock(const script::RuntimeTag& tag, std::string* error) {
    if (!Field(2, error)) return false;
    U32(0);
    if (!Field(3, error) || !String(tag.name, error)) return false;
    if (!Field(4, error)) return false;
    script::VariableStore::Frame attributes = tag.attributes;
    if (!tag.positional.empty() && attributes.find("data") == attributes.end()) {
      std::string data;
      for (const script::Value& value : tag.positional) {
        data += value.ToString();
      }
      attributes.emplace("data", script::Value(std::move(data)));
    }
    return StringMap(attributes, false, error);
  }

  bool ScriptBlockVectorMap(
      uint32_t field,
      const std::map<std::string, std::vector<script::RuntimeTag>>& values,
      std::string* error) {
    if (values.size() > kMaximumCollectionSize ||
        !Field(field, error)) {
      SetError(error, "Artemis native script block map is too large");
      return false;
    }
    U32(static_cast<uint32_t>(values.size()));
    for (const auto& [key, blocks] : values) {
      if (blocks.size() > kMaximumCollectionSize ||
          !String(key, error)) {
        SetError(error, "Artemis native script block vector is too large");
        return false;
      }
      U32(static_cast<uint32_t>(blocks.size()));
      for (const script::RuntimeTag& block : blocks) {
        if (!BeginObject(0, error) || !ScriptBlock(block, error)) {
          return false;
        }
        EndObject();
      }
    }
    return true;
  }

  bool ScriptBlockMap(
      uint32_t field,
      const std::map<std::string, script::RuntimeTag>& values,
      std::string* error) {
    if (values.size() > kMaximumCollectionSize ||
        !Field(field, error)) {
      SetError(error, "Artemis native script block map is too large");
      return false;
    }
    U32(static_cast<uint32_t>(values.size()));
    for (const auto& [key, block] : values) {
      if (!String(key, error) || !BeginObject(0, error) ||
          !ScriptBlock(block, error)) {
        return false;
      }
      EndObject();
    }
    return true;
  }

  bool ScriptBlockIntMap(
      uint32_t field,
      const std::map<int32_t, script::RuntimeTag>& values,
      std::string* error) {
    if (values.size() > kMaximumCollectionSize ||
        !Field(field, error)) {
      SetError(error, "Artemis native integer script block map is too large");
      return false;
    }
    U32(static_cast<uint32_t>(values.size()));
    for (const auto& [key, block] : values) {
      U32(static_cast<uint32_t>(key));
      if (!BeginObject(0, error) || !ScriptBlock(block, error)) {
        return false;
      }
      EndObject();
    }
    return true;
  }

  bool ScriptBlockObject(uint32_t field, const script::RuntimeTag& value,
                         std::string* error) {
    if (!BeginObject(field, error) || !ScriptBlock(value, error)) {
      return false;
    }
    EndObject();
    return true;
  }

  bool FontProperty(const NativeFontProperty& property,
                    std::string* error) {
    const auto word = [&](uint32_t field, uint32_t value) {
      if (!Field(field, error)) return false;
      U32(value);
      return true;
    };
    const auto real = [&](uint32_t field, float value) {
      if (!Field(field, error)) return false;
      F32(value);
      return true;
    };
    const auto byte = [&](uint32_t field, uint8_t value) {
      if (!Field(field, error)) return false;
      U8(value);
      return true;
    };
    // Exact schema-2 order from CFontProperty::Serialize in libartemis.so
    // and libartemis-compatible-v2.so.
    if (!word(35, 2) ||
        !real(3, property.left) || !real(4, property.top) ||
        !real(5, property.width) || !real(6, property.height) ||
        !real(10, property.entire_alpha) ||
        !real(7, property.entire_anchor_x) ||
        !real(8, property.entire_anchor_y) ||
        !byte(9, property.anchor_center) ||
        !real(11, property.entire_x_scale) ||
        !real(12, property.entire_y_scale) ||
        !real(13, property.entire_rotate) ||
        !word(14, property.layer_mode) ||
        !byte(15, property.visible) ||
        !real(16, property.alpha) ||
        !real(17, property.x_scale) ||
        !real(18, property.y_scale) ||
        !real(19, property.rotate) ||
        !Field(1, error) || !String(property.face, error) ||
        !Field(2, error) || !String(property.ruby_face, error) ||
        !word(20, property.size) ||
        !word(37, property.shadow) ||
        !word(38, property.outline) ||
        !word(21, property.ruby_size) ||
        !word(39, property.ruby_shadow) ||
        !word(40, property.ruby_outline) ||
        !real(22, property.space_top) ||
        !real(23, property.space_middle) ||
        !real(24, property.space_bottom) ||
        !real(33, property.kerning) ||
        !real(34, property.ruby_kerning) ||
        !word(25, property.color) ||
        !word(26, property.shadow_color) ||
        !word(27, property.outline_color) ||
        !word(28, property.align) ||
        !word(29, property.style) ||
        !byte(30, property.vertical) ||
        !byte(31, property.hung) ||
        !word(36, property.overflow)) {
      return false;
    }
    return true;
  }

  bool FontPropertyMap(
      uint32_t field,
      const std::map<std::string, std::vector<NativeFontProperty>>& values,
      std::string* error) {
    if (values.size() > kMaximumCollectionSize || !Field(field, error)) {
      SetError(error, "Artemis native font property map is too large");
      return false;
    }
    U32(static_cast<uint32_t>(values.size()));
    for (const auto& [key, properties] : values) {
      if (properties.empty() ||
          properties.size() > kMaximumCollectionSize ||
          !String(key, error)) {
        SetError(error, "Artemis native font property deque is malformed");
        return false;
      }
      U32(static_cast<uint32_t>(properties.size()));
      for (const NativeFontProperty& property : properties) {
        if (!BeginObject(0, error) || !FontProperty(property, error)) {
          return false;
        }
        EndObject();
      }
    }
    return true;
  }

  bool TextTweenInfo(const NativeTextTweenInfo& tween,
                     std::string* error) {
    const auto word = [&](uint32_t field, uint32_t value) {
      if (!Field(field, error)) return false;
      U32(value);
      return true;
    };
    const auto real = [&](uint32_t field, float value) {
      if (!Field(field, error)) return false;
      F32(value);
      return true;
    };
    const auto byte = [&](uint32_t field, uint8_t value) {
      if (!Field(field, error)) return false;
      U8(value);
      return true;
    };
    // CTweenInfoSerializer schema 1 is byte-for-byte identical in the three
    // native libraries. Keep its non-numeric field order as emitted there.
    return word(10, 1u) &&
           word(5, tween.property) &&
           byte(8, tween.entire) &&
           word(4, tween.easing) &&
           real(3, tween.difference) &&
           word(7, tween.duration_ms) &&
           word(6, tween.delay_ms) &&
           byte(9, tween.random_delay) &&
           word(2, tween.assignment_cursor) &&
           byte(1, tween.outgoing);
  }

  bool TextTweenMap(
      uint32_t field,
      const std::map<std::string, std::vector<NativeTextTweenInfo>>& values,
      std::string* error) {
    if (values.size() > kMaximumCollectionSize || !Field(field, error)) {
      SetError(error, "Artemis native text tween map is too large");
      return false;
    }
    U32(static_cast<uint32_t>(values.size()));
    for (const auto& [key, tweens] : values) {
      if (tweens.size() > kMaximumCollectionSize || !String(key, error)) {
        SetError(error, "Artemis native text tween vector is too large");
        return false;
      }
      U32(static_cast<uint32_t>(tweens.size()));
      for (const NativeTextTweenInfo& tween : tweens) {
        if (!BeginObject(0, error) || !TextTweenInfo(tween, error)) {
          return false;
        }
        EndObject();
      }
    }
    return true;
  }

  bool GlyphInfo(const NativeGlyphInfo& glyph, std::string* error) {
    // CGlyphInfo::Serialize is schema-less and identical in all three
    // inspected libraries: three bytes, two strings and four signed words.
    return ByteField(1, glyph.homing, error) &&
           ByteField(2, glyph.normal_enabled, error) &&
           ByteField(3, glyph.page_break_enabled, error) &&
           StringField(4, glyph.normal_layer, error) &&
           StringField(5, glyph.page_break_layer, error) &&
           WordField(6, static_cast<uint32_t>(glyph.normal_left), error) &&
           WordField(7, static_cast<uint32_t>(glyph.normal_top), error) &&
           WordField(8, static_cast<uint32_t>(glyph.page_break_left),
                     error) &&
           WordField(9, static_cast<uint32_t>(glyph.page_break_top), error);
  }

  bool GlyphInfoMap(uint32_t field,
                    const std::map<std::string, NativeGlyphInfo>& values,
                    std::string* error) {
    if (values.size() > kMaximumCollectionSize || !Field(field, error)) {
      SetError(error, "Artemis native glyph map is too large");
      return false;
    }
    U32(static_cast<uint32_t>(values.size()));
    for (const auto& [key, glyph] : values) {
      if (!String(key, error) || !BeginObject(0, error) ||
          !GlyphInfo(glyph, error)) {
        return false;
      }
      EndObject();
    }
    return true;
  }

  bool IconInfoMap(uint32_t field,
                   const std::map<std::string, NativeIconInfo>& values,
                   std::string* error) {
    if (values.size() > kMaximumCollectionSize || !Field(field, error)) {
      SetError(error, "Artemis native icon map is too large");
      return false;
    }
    U32(static_cast<uint32_t>(values.size()));
    for (const auto& [key, icon] : values) {
      if (!String(key, error) || !BeginObject(0, error) ||
          !ByteField(1, icon.enabled, error) ||
          !StringField(2, icon.layer, error)) {
        return false;
      }
      EndObject();
    }
    return true;
  }

  bool KeyConfig(const NativeKeyConfig& roles, std::string* error) {
    if (roles.size() > kMaximumCollectionSize ||
        !BeginObject(65, error) || !Field(1, error)) {
      SetError(error, "Artemis native key configuration is too large");
      return false;
    }
    U32(static_cast<uint32_t>(roles.size()));
    for (const auto& [role, keys] : roles) {
      if (keys.size() > kMaximumCollectionSize) {
        SetError(error, "Artemis native key role is too large");
        return false;
      }
      U32(static_cast<uint32_t>(role));
      U32(static_cast<uint32_t>(keys.size()));
      for (const int32_t key : keys) U32(static_cast<uint32_t>(key));
    }
    EndObject();
    return true;
  }

  bool Backlog(const ArtemisStateSnapshot& snapshot, std::string* error) {
    if (snapshot.native_backlog_pages.size() > kMaximumCollectionSize ||
        !BeginObject(31, error)) {
      SetError(error, "Artemis native backlog is too large");
      return false;
    }

    // CBackLog emits its page metadata first (field 7), followed by parallel
    // font and script deques (fields 1 and 2), then four transition vectors.
    if (!Field(7, error)) return false;
    U32(static_cast<uint32_t>(snapshot.native_backlog_pages.size()));
    for (const ArtemisSavedBacklogPage& page :
         snapshot.native_backlog_pages) {
      if (!BeginObject(0, error)) return false;
      // CPage field 0 is positional at the object start. Fields 1..3 have
      // directory entries and field 4 is the annotation string.
      F32(page.left);
      if (!Field(1, error)) return false;
      F32(page.top);
      if (!Field(2, error)) return false;
      F32(page.right);
      if (!Field(3, error)) return false;
      F32(page.bottom);
      if (!Field(4, error) || !String(page.annotation, error)) return false;
      EndObject();
    }

    if (!Field(1, error)) return false;
    U32(static_cast<uint32_t>(snapshot.native_backlog_pages.size()));
    for (const ArtemisSavedBacklogPage& page :
         snapshot.native_backlog_pages) {
      if (page.font_properties.size() > kMaximumCollectionSize) {
        SetError(error, "Artemis native backlog font deque is too large");
        return false;
      }
      U32(static_cast<uint32_t>(page.font_properties.size()));
      for (const script::RuntimeTag& tag : page.font_properties) {
        NativeFontProperty property;
        ApplyNativeFontAttributes(&property, tag);
        if (!BeginObject(0, error) || !FontProperty(property, error)) {
          return false;
        }
        EndObject();
      }
    }

    if (!Field(2, error)) return false;
    U32(static_cast<uint32_t>(snapshot.native_backlog_pages.size()));
    for (const ArtemisSavedBacklogPage& page :
         snapshot.native_backlog_pages) {
      if (page.script_blocks.size() > kMaximumCollectionSize) {
        SetError(error, "Artemis native backlog script deque is too large");
        return false;
      }
      U32(static_cast<uint32_t>(page.script_blocks.size()));
      for (const script::RuntimeTag& block : page.script_blocks) {
        if (!BeginObject(0, error) || !ScriptBlock(block, error)) {
          return false;
        }
        EndObject();
      }
    }

    for (size_t index = 0; index < snapshot.native_backlog_tweens.size();
         ++index) {
      const auto& tweens = snapshot.native_backlog_tweens[index];
      if (tweens.size() > kMaximumCollectionSize ||
          !Field(static_cast<uint32_t>(index + 3u), error)) {
        SetError(error, "Artemis native backlog tween vector is too large");
        return false;
      }
      U32(static_cast<uint32_t>(tweens.size()));
      for (const script::RuntimeTag& tag : tweens) {
        const NativeTextTweenInfo tween =
            NativeTextTweenFromTag(tag, index == 1u || index == 3u);
        if (!BeginObject(0, error) || !TextTweenInfo(tween, error)) {
          return false;
        }
        EndObject();
      }
    }
    EndObject();
    return true;
  }

  bool Caret(const ArtemisSavedScriptFrame& frame,
             const script::VariableStore::Frame& locals,
             uint32_t stack_depth, const ArtemisStateSnapshot& snapshot,
             std::string* error) {
    // CCaret::Serialize is identical in the current and compatible-v2
    // libraries. Fields 1/2 are native parser cursors, field 3 is the IET
    // path, field 4 is the node cursor, field 6 is the pending-command deque,
    // and field 8 is the local CArtemisVariables object. Field 5 is accepted
    // only by Deserialize for old saves and is not emitted by native code.
    if (!Field(1, error)) return false;
    U32(0);
    if (!Field(2, error)) return false;
    U32(0);
    if (!Field(3, error) || !String(frame.file, error)) return false;
    if (!Field(4, error)) return false;
    U32(static_cast<uint32_t>(std::min<uint64_t>(
        frame.node, std::numeric_limits<uint32_t>::max())));
    if (!Field(6, error)) return false;
    std::vector<size_t> commands;
    for (size_t command = 0; command < snapshot.command_queue.size();
         ++command) {
      if (snapshot.command_queue_depths[command] == stack_depth) {
        commands.push_back(command);
      }
    }
    U32(static_cast<uint32_t>(commands.size()));
    for (const size_t command : commands) {
      if (!BeginObject(0, error) ||
          !ScriptBlock(snapshot.command_queue[command], error)) {
        return false;
      }
      EndObject();
    }
    if (!BeginObject(8, error) || !ArtemisVariables(locals, error)) {
      return false;
    }
    EndObject();
    return true;
  }

  bool Carets(const ArtemisStateSnapshot& snapshot, std::string* error) {
    // Native CArtemis owns one active CCaret at +2944 (CSaveData field 3)
    // and a deque of suspended parent carets at +3192 (field 4). Our runtime
    // stack is ordered parent-to-current, so only [0, size-1) belongs in the
    // deque and the final frame is the active object.
    static const ArtemisSavedScriptFrame kEmptyFrame;
    static const script::VariableStore::Frame kEmptyLocals;
    const bool has_current = !snapshot.script_frames.empty();
    const size_t current_index =
        has_current ? snapshot.script_frames.size() - 1u : 0u;
    if (!BeginObject(3, error) ||
        !Caret(has_current ? snapshot.script_frames[current_index]
                           : kEmptyFrame,
               has_current ? snapshot.local_variables[current_index]
                           : kEmptyLocals,
               has_current ? static_cast<uint32_t>(current_index + 1u) : 0u,
               snapshot, error)) {
      return false;
    }
    EndObject();

    if (!Field(4, error)) return false;
    U32(static_cast<uint32_t>(current_index));
    for (size_t index = 0; index < current_index; ++index) {
      if (!BeginObject(0, error) ||
          !Caret(snapshot.script_frames[index],
                 snapshot.local_variables[index],
                 static_cast<uint32_t>(index + 1u), snapshot, error)) {
        return false;
      }
      EndObject();
    }
    return true;
  }

  bool Finish(std::vector<uint8_t>* output, std::string* error) {
    if (output == nullptr ||
        bytes_.size() > std::numeric_limits<uint32_t>::max() ||
        scopes_.size() > kMaximumCollectionSize) {
      SetError(error, "Artemis save serializer stream exceeds 4 GiB");
      return false;
    }
    const uint32_t data_end = static_cast<uint32_t>(bytes_.size());
    // SerializePostwork appends a scope only when it closes. Consequently
    // native CSerializer writes children before parents and the root scope
    // last, rather than in construction/preorder.
    completed_.push_back(0);
    U32(static_cast<uint32_t>(completed_.size()));
    for (const size_t scope_index : completed_) {
      const NativeScope& scope = scopes_[scope_index];
      U32(scope.start);
      U32(static_cast<uint32_t>(scope.fields.size()));
      for (const auto& field : scope.fields) {
        U32(field.first);
        U32(field.second);
      }
    }
    U32(data_end);
    *output = std::move(bytes_);
    return true;
  }

  std::vector<uint8_t>& bytes() { return bytes_; }

 private:
  std::vector<uint8_t> bytes_;
  std::vector<NativeScope> scopes_;
  std::vector<size_t> stack_;
  std::vector<size_t> completed_;
};

struct NativeSerializerView {
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint32_t data_end = 0;
  std::vector<NativeScope> scopes;

  const NativeScope* scope(size_t index) const {
    return index < scopes.size() ? &scopes[index] : nullptr;
  }
  std::optional<uint32_t> Field(size_t scope_index, uint32_t id) const {
    const NativeScope* current = scope(scope_index);
    if (current == nullptr) return std::nullopt;
    for (const auto& field : current->fields) {
      if (field.first == id) return field.second;
    }
    return std::nullopt;
  }
  std::optional<size_t> ScopeAt(uint32_t offset) const {
    for (size_t index = 0; index < scopes.size(); ++index) {
      if (scopes[index].start == offset) return index;
    }
    return std::nullopt;
  }
};

bool ParseNativeSerializerView(const uint8_t* data, size_t size,
                               NativeSerializerView* output,
                               std::string* error) {
  if (data == nullptr || output == nullptr || size < 4u) {
    SetError(error, "native Artemis serializer payload is truncated");
    return false;
  }
  uint32_t data_end = 0;
  if (!ReadLe32At(data, size, size - 4u, &data_end) ||
      data_end > size - 4u) {
    SetError(error, "native Artemis serializer directory is invalid");
    return false;
  }
  Reader directory(data + data_end, size - data_end - 4u);
  uint32_t scope_count = 0;
  if (!directory.U32(&scope_count) || scope_count == 0 ||
      scope_count > kMaximumCollectionSize) {
    SetError(error, "native Artemis serializer scope count is invalid");
    return false;
  }
  NativeSerializerView parsed;
  parsed.data = data;
  parsed.size = size;
  parsed.data_end = data_end;
  parsed.scopes.resize(scope_count);
  for (NativeScope& scope : parsed.scopes) {
    uint32_t field_count = 0;
    if (!directory.U32(&scope.start) || !directory.U32(&field_count) ||
        scope.start > data_end || field_count > kMaximumCollectionSize) {
      SetError(error, "native Artemis serializer scope is invalid");
      return false;
    }
    scope.fields.resize(field_count);
    for (auto& field : scope.fields) {
      if (!directory.U32(&field.first) || !directory.U32(&field.second) ||
          field.second > data_end) {
        SetError(error, "native Artemis serializer field is invalid");
        return false;
      }
    }
  }
  if (directory.remaining() != 0) {
    SetError(error, "native Artemis serializer directory is invalid");
    return false;
  }
  *output = std::move(parsed);
  return true;
}

bool NativeStringAt(const NativeSerializerView& view, uint32_t offset,
                    std::string* output, uint32_t* end = nullptr) {
  uint32_t length = 0;
  if (!ReadLe32At(view.data, view.data_end, offset, &length) ||
      length > kMaximumStringSize ||
      offset + 4u > view.data_end ||
      length > view.data_end - offset - 4u) {
    return false;
  }
  output->assign(reinterpret_cast<const char*>(view.data + offset + 4u),
                 length);
  if (end != nullptr) *end = offset + 4u + length;
  return true;
}

bool NativeFloatAt(const NativeSerializerView& view, uint32_t offset,
                   float* output) {
  uint32_t bits = 0;
  if (output == nullptr ||
      !ReadLe32At(view.data, view.data_end, offset, &bits)) {
    return false;
  }
  static_assert(sizeof(bits) == sizeof(*output));
  std::memcpy(output, &bits, sizeof(bits));
  return true;
}

std::string NativeColorString(uint32_t value) {
  constexpr char kHex[] = "0123456789abcdef";
  std::string output(8, '0');
  for (size_t index = 0; index < output.size(); ++index) {
    output[index] = kHex[(value >> ((7u - index) * 4u)) & 0xfu];
  }
  return output;
}

bool NativeStringMapAt(const NativeSerializerView& view, uint32_t offset,
                       script::VariableStore::Frame* output,
                       uint32_t* end = nullptr) {
  uint32_t count = 0;
  if (!ReadLe32At(view.data, view.data_end, offset, &count) ||
      count > kMaximumCollectionSize) {
    return false;
  }
  uint32_t cursor = offset + 4u;
  for (uint32_t index = 0; index < count; ++index) {
    std::string name;
    std::string value;
    if (!NativeStringAt(view, cursor, &name, &cursor) ||
        !NativeStringAt(view, cursor, &value, &cursor) || name.empty()) {
      return false;
    }
    output->insert_or_assign(std::move(name),
                             script::Value(std::move(value)));
  }
  if (end != nullptr) *end = cursor;
  return true;
}

bool DecodeNativeVariables(const NativeSerializerView& view,
                           size_t scope_index,
                           script::VariableStore::Frame* output,
                           size_t* next_scope, uint32_t* data_cursor) {
  const NativeScope* scope = view.scope(scope_index);
  if (scope == nullptr || output == nullptr) return false;
  uint32_t cursor = scope->start;
  if (const auto values = view.Field(scope_index, 2)) {
    if (!NativeStringMapAt(view, *values, output, &cursor)) return false;
  }
  if (const auto locals = view.Field(scope_index, 3)) {
    uint32_t count = 0;
    if (!ReadLe32At(view.data, view.data_end, *locals, &count) ||
        count > kMaximumCollectionSize) {
      return false;
    }
    cursor = *locals + 4u;
    for (uint32_t index = 0; index < count; ++index) {
      const auto child = view.ScopeAt(cursor);
      if (!child.has_value()) return false;
      script::VariableStore::Frame ignored;
      size_t ignored_scope = 0;
      if (!DecodeNativeVariables(view, *child, &ignored, &ignored_scope,
                                 &cursor)) {
        return false;
      }
    }
  }
  if (next_scope != nullptr) *next_scope = scope_index;
  if (data_cursor != nullptr) *data_cursor = cursor;
  return true;
}

bool DecodeNativeScriptBlock(const NativeSerializerView& view,
                             size_t scope_index,
                             script::RuntimeTag* output,
                             uint32_t* data_cursor) {
  if (output == nullptr || view.scope(scope_index) == nullptr) return false;
  output->attributes.clear();
  output->positional.clear();
  uint32_t cursor = view.scopes[scope_index].start;
  const auto name = view.Field(scope_index, 3);
  if (!name.has_value() ||
      !NativeStringAt(view, *name, &output->name, &cursor)) {
    return false;
  }
  if (const auto attributes = view.Field(scope_index, 4)) {
    if (!NativeStringMapAt(view, *attributes, &output->attributes, &cursor)) {
      return false;
    }
  }
  if (data_cursor != nullptr) *data_cursor = cursor;
  return true;
}

using NativeScriptBlockVectorMap =
    std::vector<std::pair<std::string, std::vector<script::RuntimeTag>>>;
using NativeScriptBlockMap =
    std::vector<std::pair<std::string, script::RuntimeTag>>;
using NativeScriptBlockIntMap =
    std::vector<std::pair<int32_t, script::RuntimeTag>>;
using NativeFontPropertyMap =
    std::vector<std::pair<std::string, std::vector<script::RuntimeTag>>>;
using NativeTextTweenMap =
    std::vector<std::pair<std::string, std::vector<NativeTextTweenInfo>>>;
using NativeGlyphInfoMap =
    std::vector<std::pair<std::string, NativeGlyphInfo>>;
using NativeIconInfoMap =
    std::vector<std::pair<std::string, NativeIconInfo>>;

bool DecodeNativeFontProperty(const NativeSerializerView& view,
                              size_t scope_index,
                              script::RuntimeTag* output,
                              uint32_t* data_cursor) {
  const NativeScope* scope = view.scope(scope_index);
  if (scope == nullptr || output == nullptr) return false;
  output->name = "font";
  output->attributes.clear();
  output->positional.clear();
  uint32_t cursor = scope->start;
  const auto advance = [&](uint32_t offset, uint32_t size) {
    if (offset > view.data_end || size > view.data_end - offset) return false;
    cursor = std::max(cursor, offset + size);
    return true;
  };
  uint32_t schema = 1;
  if (const auto offset = view.Field(scope_index, 35)) {
    if (!ReadLe32At(view.data, view.data_end, *offset, &schema) ||
        !advance(*offset, 4u) || schema == 0 || schema > 2) {
      return false;
    }
  }
  const auto string_field = [&](uint32_t field, const char* name) {
    const auto offset = view.Field(scope_index, field);
    if (!offset.has_value()) return true;
    std::string value;
    uint32_t end = 0;
    if (!NativeStringAt(view, *offset, &value, &end)) return false;
    cursor = std::max(cursor, end);
    output->attributes.insert_or_assign(name,
                                        script::Value(std::move(value)));
    return true;
  };
  const auto float_field = [&](uint32_t field, const char* name) {
    const auto offset = view.Field(scope_index, field);
    if (!offset.has_value()) return true;
    float value = 0;
    if (!NativeFloatAt(view, *offset, &value) ||
        !advance(*offset, 4u)) {
      return false;
    }
    output->attributes.insert_or_assign(
        name, script::Value(static_cast<double>(value)));
    return true;
  };
  const auto byte_field = [&](uint32_t field, const char* name) {
    const auto offset = view.Field(scope_index, field);
    if (!offset.has_value()) return true;
    if (*offset >= view.data_end || !advance(*offset, 1u)) return false;
    output->attributes.insert_or_assign(
        name, script::Value(static_cast<int64_t>(view.data[*offset])));
    return true;
  };
  const auto word_value = [&](uint32_t field, uint32_t size,
                              uint32_t* value) {
    const auto offset = view.Field(scope_index, field);
    if (!offset.has_value()) return true;
    if (size == 1u) {
      if (*offset >= view.data_end || !advance(*offset, 1u)) return false;
      *value = view.data[*offset];
      return true;
    }
    return ReadLe32At(view.data, view.data_end, *offset, value) &&
           advance(*offset, 4u);
  };
  const auto word_field = [&](uint32_t field, const char* name,
                              uint32_t size = 4u) {
    if (!view.Field(scope_index, field).has_value()) return true;
    uint32_t value = 0;
    if (!word_value(field, size, &value)) return false;
    output->attributes.insert_or_assign(
        name, script::Value(static_cast<int64_t>(value)));
    return true;
  };
  const auto color_field = [&](uint32_t field, const char* name) {
    if (!view.Field(scope_index, field).has_value()) return true;
    uint32_t value = 0;
    if (!word_value(field, 4u, &value)) return false;
    output->attributes.insert_or_assign(
        name, script::Value(NativeColorString(value)));
    return true;
  };

  if (!string_field(1, "face") ||
      !string_field(2, "rubyface") ||
      !float_field(3, "left") || !float_field(4, "top") ||
      !float_field(5, "width") || !float_field(6, "height") ||
      !float_field(7, "entireanchorx") ||
      !float_field(8, "entireanchory") ||
      !byte_field(9, "anchorcenter") ||
      !float_field(10, "entirealpha") ||
      !float_field(11, "entirexscale") ||
      !float_field(12, "entireyscale") ||
      !float_field(13, "entirerotate") ||
      !byte_field(15, "visible") ||
      !float_field(16, "alpha") ||
      !float_field(17, "xscale") ||
      !float_field(18, "yscale") ||
      !float_field(19, "rotate") ||
      !word_field(20, "size", schema == 1 ? 1u : 4u) ||
      !word_field(21, "rubysize", schema == 1 ? 1u : 4u) ||
      !float_field(22, "spacetop") ||
      !float_field(23, "spacemiddle") ||
      !float_field(24, "spacebottom") ||
      !color_field(25, "color") ||
      !color_field(26, "shadowcolor") ||
      !color_field(27, "outlinecolor") ||
      !byte_field(30, "vertical") ||
      !byte_field(31, "hung") ||
      !float_field(33, "kerning") ||
      !float_field(34, "rubykerning") ||
      !word_field(36, "overflow") ||
      !word_field(37, "shadow") ||
      !word_field(38, "outline") ||
      !word_field(39, "rubyshadow") ||
      !word_field(40, "rubyoutline")) {
    return false;
  }

  if (view.Field(scope_index, 14).has_value()) {
    uint32_t mode = 0;
    if (!word_value(14, 4u, &mode)) return false;
    static constexpr std::array<const char*, 5> kModes = {
        "normal", "add", "multiply", "", "screen"};
    output->attributes.insert_or_assign(
        "layermode",
        script::Value(mode < kModes.size() && kModes[mode][0] != '\0'
                          ? kModes[mode]
                          : std::to_string(mode)));
  }
  if (view.Field(scope_index, 28).has_value()) {
    uint32_t alignment = 0;
    if (!word_value(28, 4u, &alignment)) return false;
    static constexpr std::array<const char*, 4> kAlignments = {
        "left", "center", "right", "equalize"};
    output->attributes.insert_or_assign(
        "align", script::Value(alignment < kAlignments.size()
                                   ? kAlignments[alignment]
                                   : std::to_string(alignment)));
  }
  if (view.Field(scope_index, 29).has_value()) {
    uint32_t style = 0;
    if (!word_value(29, 4u, &style)) return false;
    std::string decorations;
    const auto append = [&](const char* name, uint32_t flag) {
      if ((style & flag) == 0) return;
      if (!decorations.empty()) decorations.push_back(',');
      decorations += name;
    };
    // The low style bits remain the authoritative effect switches in both
    // native schemas. Schema 2 adds numeric thickness fields, but real saves
    // can leave those fields at zero and rely on the outline/shadow style bit
    // for the native one-pixel default. Dropping the low bits therefore
    // removes text effects after Load Game even though their colors survive.
    append("shadow", 0x2u);
    append("outline", 0x4u);
    append("bold", 0x8u);
    append("italic", 0x10u);
    append("underline", 0x20u);
    append("strikeout", 0x40u);
    output->attributes.insert_or_assign(
        "style", script::Value(std::move(decorations)));
    // Schema 1 has no numeric thickness fields. Also expose explicit
    // one-pixel values for callers that inspect the schema-2 properties.
    if (schema == 1) {
      output->attributes.insert_or_assign(
          "shadow", script::Value(static_cast<int64_t>(
                        (style & 0x2u) != 0 ? 1 : 0)));
      output->attributes.insert_or_assign(
          "outline", script::Value(static_cast<int64_t>(
                         (style & 0x4u) != 0 ? 1 : 0)));
    }
  }
  if (data_cursor != nullptr) *data_cursor = cursor;
  return true;
}

bool DecodeNativeFontPropertyMap(const NativeSerializerView& view,
                                 uint32_t offset,
                                 NativeFontPropertyMap* output) {
  if (output == nullptr) return false;
  uint32_t count = 0;
  if (!ReadLe32At(view.data, view.data_end, offset, &count) ||
      count > kMaximumCollectionSize) {
    return false;
  }
  uint32_t cursor = offset + 4u;
  output->clear();
  output->reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    std::string key;
    uint32_t property_count = 0;
    if (!NativeStringAt(view, cursor, &key, &cursor) ||
        !ReadLe32At(view.data, view.data_end, cursor, &property_count) ||
        property_count > kMaximumCollectionSize) {
      return false;
    }
    cursor += 4u;
    std::vector<script::RuntimeTag> properties;
    properties.reserve(property_count);
    for (uint32_t property = 0; property < property_count; ++property) {
      const auto scope = view.ScopeAt(cursor);
      script::RuntimeTag tag;
      if (!scope.has_value() ||
          !DecodeNativeFontProperty(view, *scope, &tag, &cursor)) {
        return false;
      }
      properties.push_back(std::move(tag));
    }
    output->emplace_back(std::move(key), std::move(properties));
  }
  return true;
}

bool DecodeNativeTextTween(const NativeSerializerView& view,
                           size_t scope_index,
                           NativeTextTweenInfo* output,
                           uint32_t* data_cursor) {
  const NativeScope* scope = view.scope(scope_index);
  if (scope == nullptr || output == nullptr) return false;
  NativeTextTweenInfo tween;
  uint32_t cursor = scope->start;
  const auto word = [&](uint32_t field, uint32_t* value) {
    const auto offset = view.Field(scope_index, field);
    if (!offset.has_value()) return true;
    if (!ReadLe32At(view.data, view.data_end, *offset, value)) return false;
    cursor = std::max(cursor, *offset + 4u);
    return true;
  };
  const auto byte = [&](uint32_t field, uint8_t* value) {
    const auto offset = view.Field(scope_index, field);
    if (!offset.has_value()) return true;
    if (*offset >= view.data_end) return false;
    *value = view.data[*offset];
    cursor = std::max(cursor, *offset + 1u);
    return true;
  };
  uint32_t schema = 1;
  uint32_t difference = 0;
  if (!word(10, &schema) || schema != 1u ||
      !word(5, &tween.property) ||
      !byte(8, &tween.entire) ||
      !word(4, &tween.easing) ||
      !word(3, &difference) ||
      !word(7, &tween.duration_ms) ||
      !word(6, &tween.delay_ms) ||
      !byte(9, &tween.random_delay) ||
      !word(2, &tween.assignment_cursor) ||
      !byte(1, &tween.outgoing)) {
    return false;
  }
  static_assert(sizeof(difference) == sizeof(tween.difference));
  std::memcpy(&tween.difference, &difference, sizeof(difference));
  *output = tween;
  if (data_cursor != nullptr) *data_cursor = cursor;
  return true;
}

bool DecodeNativeTextTweenMap(const NativeSerializerView& view,
                              uint32_t offset,
                              NativeTextTweenMap* output) {
  if (output == nullptr) return false;
  uint32_t count = 0;
  if (!ReadLe32At(view.data, view.data_end, offset, &count) ||
      count > kMaximumCollectionSize) {
    return false;
  }
  uint32_t cursor = offset + 4u;
  output->clear();
  output->reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    std::string key;
    uint32_t tween_count = 0;
    if (!NativeStringAt(view, cursor, &key, &cursor) ||
        !ReadLe32At(view.data, view.data_end, cursor, &tween_count) ||
        tween_count > kMaximumCollectionSize) {
      return false;
    }
    cursor += 4u;
    std::vector<NativeTextTweenInfo> tweens;
    tweens.reserve(tween_count);
    for (uint32_t tween = 0; tween < tween_count; ++tween) {
      const auto scope = view.ScopeAt(cursor);
      NativeTextTweenInfo info;
      if (!scope.has_value() ||
          !DecodeNativeTextTween(view, *scope, &info, &cursor)) {
        return false;
      }
      tweens.push_back(info);
    }
    output->emplace_back(std::move(key), std::move(tweens));
  }
  return true;
}

bool DecodeNativeGlyphInfo(const NativeSerializerView& view,
                           size_t scope_index,
                           NativeGlyphInfo* output,
                           uint32_t* data_cursor) {
  const NativeScope* scope = view.scope(scope_index);
  if (scope == nullptr || output == nullptr) return false;
  NativeGlyphInfo glyph;
  uint32_t cursor = scope->start;
  const auto byte = [&](uint32_t field, uint8_t* value) {
    const auto offset = view.Field(scope_index, field);
    if (!offset.has_value()) return true;
    if (*offset >= view.data_end) return false;
    *value = view.data[*offset];
    cursor = std::max(cursor, *offset + 1u);
    return true;
  };
  const auto string = [&](uint32_t field, std::string* value) {
    const auto offset = view.Field(scope_index, field);
    if (!offset.has_value()) return true;
    uint32_t end = 0;
    if (!NativeStringAt(view, *offset, value, &end)) return false;
    cursor = std::max(cursor, end);
    return true;
  };
  const auto word = [&](uint32_t field, int32_t* value) {
    const auto offset = view.Field(scope_index, field);
    if (!offset.has_value()) return true;
    uint32_t raw = 0;
    if (!ReadLe32At(view.data, view.data_end, *offset, &raw)) return false;
    *value = static_cast<int32_t>(raw);
    cursor = std::max(cursor, *offset + 4u);
    return true;
  };
  if (!byte(1, &glyph.homing) ||
      !byte(2, &glyph.normal_enabled) ||
      !byte(3, &glyph.page_break_enabled) ||
      !string(4, &glyph.normal_layer) ||
      !string(5, &glyph.page_break_layer) ||
      !word(6, &glyph.normal_left) ||
      !word(7, &glyph.normal_top) ||
      !word(8, &glyph.page_break_left) ||
      !word(9, &glyph.page_break_top)) {
    return false;
  }
  *output = std::move(glyph);
  if (data_cursor != nullptr) *data_cursor = cursor;
  return true;
}

bool DecodeNativeGlyphInfoMap(const NativeSerializerView& view,
                              uint32_t offset,
                              NativeGlyphInfoMap* output) {
  if (output == nullptr) return false;
  uint32_t count = 0;
  if (!ReadLe32At(view.data, view.data_end, offset, &count) ||
      count > kMaximumCollectionSize) {
    return false;
  }
  uint32_t cursor = offset + 4u;
  output->clear();
  output->reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    std::string key;
    if (!NativeStringAt(view, cursor, &key, &cursor)) return false;
    const auto scope = view.ScopeAt(cursor);
    NativeGlyphInfo glyph;
    if (!scope.has_value() ||
        !DecodeNativeGlyphInfo(view, *scope, &glyph, &cursor)) {
      return false;
    }
    output->emplace_back(std::move(key), std::move(glyph));
  }
  return true;
}

bool DecodeNativeIconInfo(const NativeSerializerView& view,
                          size_t scope_index, NativeIconInfo* output,
                          uint32_t* data_cursor) {
  if (output == nullptr || view.scope(scope_index) == nullptr) return false;
  NativeIconInfo icon;
  uint32_t cursor = view.scopes[scope_index].start;
  if (const auto enabled = view.Field(scope_index, 1)) {
    if (*enabled >= view.data_end) return false;
    icon.enabled = view.data[*enabled];
    cursor = std::max(cursor, *enabled + 1u);
  }
  if (const auto layer = view.Field(scope_index, 2)) {
    if (!NativeStringAt(view, *layer, &icon.layer, &cursor)) return false;
  }
  *output = std::move(icon);
  if (data_cursor != nullptr) *data_cursor = cursor;
  return true;
}

bool DecodeNativeIconInfoMap(const NativeSerializerView& view,
                             uint32_t offset,
                             NativeIconInfoMap* output) {
  if (output == nullptr) return false;
  uint32_t count = 0;
  if (!ReadLe32At(view.data, view.data_end, offset, &count) ||
      count > kMaximumCollectionSize) {
    return false;
  }
  uint32_t cursor = offset + 4u;
  output->clear();
  output->reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    std::string key;
    if (!NativeStringAt(view, cursor, &key, &cursor)) return false;
    const auto scope = view.ScopeAt(cursor);
    NativeIconInfo icon;
    if (!scope.has_value() ||
        !DecodeNativeIconInfo(view, *scope, &icon, &cursor)) {
      return false;
    }
    output->emplace_back(std::move(key), std::move(icon));
  }
  return true;
}

bool DecodeNativeKeyConfig(const NativeSerializerView& view,
                           size_t scope_index,
                           NativeKeyConfig* output) {
  if (output == nullptr) return false;
  const auto offset = view.Field(scope_index, 1);
  if (!offset.has_value()) {
    output->clear();
    return true;
  }
  uint32_t count = 0;
  if (!ReadLe32At(view.data, view.data_end, *offset, &count) ||
      count > kMaximumCollectionSize) {
    return false;
  }
  uint32_t cursor = *offset + 4u;
  output->clear();
  for (uint32_t index = 0; index < count; ++index) {
    uint32_t raw_role = 0;
    uint32_t key_count = 0;
    if (!ReadLe32At(view.data, view.data_end, cursor, &raw_role) ||
        !ReadLe32At(view.data, view.data_end, cursor + 4u, &key_count) ||
        key_count > kMaximumCollectionSize) {
      return false;
    }
    cursor += 8u;
    std::set<int32_t>& keys =
        (*output)[static_cast<int32_t>(raw_role)];
    for (uint32_t key = 0; key < key_count; ++key) {
      uint32_t raw_key = 0;
      if (!ReadLe32At(view.data, view.data_end, cursor, &raw_key)) {
        return false;
      }
      cursor += 4u;
      keys.insert(static_cast<int32_t>(raw_key));
    }
  }
  return true;
}

script::RuntimeTag NativeTextTweenTag(const NativeTextTweenInfo& tween,
                                      const char* type) {
  script::RuntimeTag tag;
  tag.name = "scetween";
  tag.attributes.emplace("mode", script::Value("add"));
  tag.attributes.emplace("type", script::Value(type));
  static constexpr std::array<const char*, 6> kProperties = {
      "left", "top", "alpha", "xscale", "yscale", "rotate"};
  std::string parameter = tween.entire != 0 ? "entire" : std::string();
  if (tween.property < kProperties.size()) {
    parameter += kProperties[tween.property];
  }
  tag.attributes.emplace("param", script::Value(std::move(parameter)));
  double difference = tween.difference;
  if (tween.property == 2u) {
    difference *= 255.0;
  } else if (tween.property == 3u || tween.property == 4u) {
    difference *= 100.0;
  }
  tag.attributes.emplace("diff", script::Value(difference));
  tag.attributes.emplace(
      "time", script::Value(static_cast<int64_t>(tween.duration_ms)));
  tag.attributes.emplace(
      "delay", script::Value(static_cast<int64_t>(tween.delay_ms)));
  tag.attributes.emplace(
      "randomdelay",
      script::Value(static_cast<int64_t>(tween.random_delay != 0)));
  tag.attributes.emplace(
      "ease", script::Value(NativeTweenEasingName(tween.easing)));
  return tag;
}

bool DecodeNativeBacklog(const NativeSerializerView& view,
                         size_t scope_index,
                         ArtemisStateSnapshot* output) {
  const NativeScope* scope = view.scope(scope_index);
  if (scope == nullptr || output == nullptr) return false;
  const auto pages_offset = view.Field(scope_index, 7);
  const auto fonts_offset = view.Field(scope_index, 1);
  const auto scripts_offset = view.Field(scope_index, 2);
  if (!pages_offset.has_value() || !fonts_offset.has_value() ||
      !scripts_offset.has_value()) {
    return false;
  }

  uint32_t page_count = 0;
  if (!ReadLe32At(view.data, view.data_end, *pages_offset, &page_count) ||
      page_count > kMaximumCollectionSize) {
    return false;
  }
  output->native_backlog_present = true;
  output->native_backlog_pages.clear();
  output->native_backlog_pages.resize(page_count);
  uint32_t cursor = *pages_offset + 4u;
  for (uint32_t index = 0; index < page_count; ++index) {
    const auto page_scope_index = view.ScopeAt(cursor);
    if (!page_scope_index.has_value()) return false;
    const NativeScope* page_scope = view.scope(*page_scope_index);
    if (page_scope == nullptr) return false;
    ArtemisSavedBacklogPage& page = output->native_backlog_pages[index];
    const auto read_coordinate = [&](uint32_t field, float* value) {
      const std::optional<uint32_t> offset =
          field == 0u ? std::optional<uint32_t>(page_scope->start)
                      : view.Field(*page_scope_index, field);
      if (!offset.has_value() || !NativeFloatAt(view, *offset, value)) {
        return false;
      }
      cursor = std::max(cursor, *offset + 4u);
      return true;
    };
    if (!read_coordinate(0, &page.left) ||
        !read_coordinate(1, &page.top) ||
        !read_coordinate(2, &page.right) ||
        !read_coordinate(3, &page.bottom)) {
      return false;
    }
    if (const auto annotation = view.Field(*page_scope_index, 4)) {
      uint32_t end = 0;
      if (!NativeStringAt(view, *annotation, &page.annotation, &end)) {
        return false;
      }
      cursor = std::max(cursor, end);
    }
  }

  uint32_t font_page_count = 0;
  if (!ReadLe32At(view.data, view.data_end, *fonts_offset,
                  &font_page_count) ||
      font_page_count != page_count) {
    return false;
  }
  cursor = *fonts_offset + 4u;
  for (uint32_t page_index = 0; page_index < page_count; ++page_index) {
    uint32_t font_count = 0;
    if (!ReadLe32At(view.data, view.data_end, cursor, &font_count) ||
        font_count > kMaximumCollectionSize) {
      return false;
    }
    cursor += 4u;
    auto& properties =
        output->native_backlog_pages[page_index].font_properties;
    properties.reserve(font_count);
    for (uint32_t font = 0; font < font_count; ++font) {
      const auto font_scope = view.ScopeAt(cursor);
      script::RuntimeTag property;
      if (!font_scope.has_value() ||
          !DecodeNativeFontProperty(view, *font_scope, &property, &cursor)) {
        return false;
      }
      properties.push_back(std::move(property));
    }
  }

  uint32_t script_page_count = 0;
  if (!ReadLe32At(view.data, view.data_end, *scripts_offset,
                  &script_page_count) ||
      script_page_count != page_count) {
    return false;
  }
  cursor = *scripts_offset + 4u;
  for (uint32_t page_index = 0; page_index < page_count; ++page_index) {
    uint32_t block_count = 0;
    if (!ReadLe32At(view.data, view.data_end, cursor, &block_count) ||
        block_count > kMaximumCollectionSize) {
      return false;
    }
    cursor += 4u;
    auto& blocks = output->native_backlog_pages[page_index].script_blocks;
    blocks.reserve(block_count);
    for (uint32_t block = 0; block < block_count; ++block) {
      const auto block_scope = view.ScopeAt(cursor);
      script::RuntimeTag tag;
      if (!block_scope.has_value() ||
          !DecodeNativeScriptBlock(view, *block_scope, &tag, &cursor)) {
        return false;
      }
      blocks.push_back(std::move(tag));
    }
  }

  static constexpr std::array<const char*, 4> kTypes = {
      "backlog_down_in", "backlog_down_out", "backlog_up_in",
      "backlog_up_out"};
  for (size_t index = 0; index < kTypes.size(); ++index) {
    output->native_backlog_tweens[index].clear();
    const auto offset =
        view.Field(scope_index, static_cast<uint32_t>(index + 3u));
    if (!offset.has_value()) continue;
    uint32_t tween_count = 0;
    if (!ReadLe32At(view.data, view.data_end, *offset, &tween_count) ||
        tween_count > kMaximumCollectionSize) {
      return false;
    }
    cursor = *offset + 4u;
    auto& tweens = output->native_backlog_tweens[index];
    tweens.reserve(tween_count);
    for (uint32_t tween_index = 0; tween_index < tween_count;
         ++tween_index) {
      const auto tween_scope = view.ScopeAt(cursor);
      NativeTextTweenInfo tween;
      if (!tween_scope.has_value() ||
          !DecodeNativeTextTween(view, *tween_scope, &tween, &cursor) ||
          tween.property >= 6u) {
        return false;
      }
      tweens.push_back(NativeTextTweenTag(tween, kTypes[index]));
    }
  }
  return true;
}

bool DecodeNativeScriptBlockVectorMap(
    const NativeSerializerView& view, uint32_t offset,
    NativeScriptBlockVectorMap* output) {
  if (output == nullptr) return false;
  uint32_t count = 0;
  if (!ReadLe32At(view.data, view.data_end, offset, &count) ||
      count > kMaximumCollectionSize) {
    return false;
  }
  uint32_t cursor = offset + 4u;
  output->clear();
  output->reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    std::string key;
    uint32_t block_count = 0;
    if (!NativeStringAt(view, cursor, &key, &cursor) ||
        !ReadLe32At(view.data, view.data_end, cursor, &block_count) ||
        block_count > kMaximumCollectionSize) {
      return false;
    }
    cursor += 4u;
    std::vector<script::RuntimeTag> blocks;
    blocks.reserve(block_count);
    for (uint32_t block = 0; block < block_count; ++block) {
      const auto scope = view.ScopeAt(cursor);
      script::RuntimeTag tag;
      if (!scope.has_value() ||
          !DecodeNativeScriptBlock(view, *scope, &tag, &cursor)) {
        return false;
      }
      blocks.push_back(std::move(tag));
    }
    output->emplace_back(std::move(key), std::move(blocks));
  }
  return true;
}

bool DecodeNativeStringCollection(const NativeSerializerView& view,
                                  uint32_t offset,
                                  std::vector<std::string>* output) {
  if (output == nullptr) return false;
  uint32_t count = 0;
  if (!ReadLe32At(view.data, view.data_end, offset, &count) ||
      count > kMaximumCollectionSize) {
    return false;
  }
  uint32_t cursor = offset + 4u;
  output->clear();
  output->reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    std::string value;
    if (!NativeStringAt(view, cursor, &value, &cursor)) return false;
    output->push_back(std::move(value));
  }
  return true;
}

bool DecodeNativeScriptBlockMap(const NativeSerializerView& view,
                                uint32_t offset,
                                NativeScriptBlockMap* output) {
  if (output == nullptr) return false;
  uint32_t count = 0;
  if (!ReadLe32At(view.data, view.data_end, offset, &count) ||
      count > kMaximumCollectionSize) {
    return false;
  }
  uint32_t cursor = offset + 4u;
  output->clear();
  output->reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    std::string key;
    script::RuntimeTag tag;
    if (!NativeStringAt(view, cursor, &key, &cursor)) return false;
    const auto scope = view.ScopeAt(cursor);
    if (!scope.has_value() ||
        !DecodeNativeScriptBlock(view, *scope, &tag, &cursor)) {
      return false;
    }
    output->emplace_back(std::move(key), std::move(tag));
  }
  return true;
}

bool DecodeNativeScriptBlockIntMap(const NativeSerializerView& view,
                                   uint32_t offset,
                                   NativeScriptBlockIntMap* output) {
  if (output == nullptr) return false;
  uint32_t count = 0;
  if (!ReadLe32At(view.data, view.data_end, offset, &count) ||
      count > kMaximumCollectionSize) {
    return false;
  }
  uint32_t cursor = offset + 4u;
  output->clear();
  output->reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    uint32_t raw_key = 0;
    if (!ReadLe32At(view.data, view.data_end, cursor, &raw_key)) return false;
    cursor += 4u;
    const auto scope = view.ScopeAt(cursor);
    script::RuntimeTag tag;
    if (!scope.has_value() ||
        !DecodeNativeScriptBlock(view, *scope, &tag, &cursor)) {
      return false;
    }
    output->emplace_back(static_cast<int32_t>(raw_key), std::move(tag));
  }
  return true;
}

void AppendNativeTextLayerSelection(
    const std::string& id, std::vector<script::RuntimeTag>* journal) {
  script::RuntimeTag select;
  select.name = "chgmsg";
  select.attributes.emplace("id", script::Value(id));
  select.attributes.emplace("stack", script::Value("0"));
  journal->push_back(std::move(select));
}

bool DecodeNativeCaret(const NativeSerializerView& view, size_t scope_index,
                       uint32_t stack_depth,
                       ArtemisSavedScriptFrame* frame,
                       script::VariableStore::Frame* locals,
                       std::vector<script::RuntimeTag>* commands,
                       std::vector<uint32_t>* command_depths,
                       uint32_t* data_cursor, std::string* error) {
  const NativeScope* scope = view.scope(scope_index);
  if (scope == nullptr || frame == nullptr || locals == nullptr ||
      commands == nullptr || command_depths == nullptr) {
    return false;
  }
  uint32_t cursor = scope->start;
  const auto advance_word = [&](uint32_t field, uint32_t* value) {
    const auto offset = view.Field(scope_index, field);
    if (!offset.has_value()) return true;
    if (!ReadLe32At(view.data, view.data_end, *offset, value)) return false;
    cursor = std::max(cursor, *offset + 4u);
    return true;
  };

  const auto file = view.Field(scope_index, 3);
  if (!file.has_value() ||
      !NativeStringAt(view, *file, &frame->file, &cursor)) {
    SetError(error, "native Artemis caret file is malformed");
    return false;
  }
  uint32_t ignored_parser_cursor = 0;
  uint32_t position = 0;
  if (!advance_word(1, &ignored_parser_cursor) ||
      !advance_word(2, &ignored_parser_cursor) ||
      !advance_word(4, &position)) {
    SetError(error, "native Artemis caret position is malformed");
    return false;
  }
  frame->node = position;

  // Current native serializers do not emit field 5, but all three
  // deserializers accept it for backwards-compatible saves.
  uint32_t branch = 0;
  if (view.Field(scope_index, 5).has_value()) {
    if (!advance_word(5, &branch)) {
      SetError(error, "native Artemis legacy caret branch is malformed");
      return false;
    }
    frame->branch_entry = branch;
  }

  if (const auto command_field = view.Field(scope_index, 6)) {
    uint32_t command_count = 0;
    if (!ReadLe32At(view.data, view.data_end, *command_field,
                    &command_count) ||
        command_count > kMaximumCollectionSize) {
      SetError(error, "native Artemis command deque is malformed");
      return false;
    }
    uint32_t command_cursor = *command_field + 4u;
    for (uint32_t command = 0; command < command_count; ++command) {
      const auto command_scope = view.ScopeAt(command_cursor);
      script::RuntimeTag tag;
      if (!command_scope.has_value() ||
          !DecodeNativeScriptBlock(view, *command_scope, &tag,
                                   &command_cursor)) {
        SetError(error, "native Artemis script block is malformed");
        return false;
      }
      commands->push_back(std::move(tag));
      command_depths->push_back(stack_depth);
    }
    cursor = std::max(cursor, command_cursor);
  }

  if (const auto local_field = view.Field(scope_index, 8)) {
    const auto local_scope = view.ScopeAt(*local_field);
    size_t ignored_scope = 0;
    uint32_t local_cursor = *local_field;
    if (!local_scope.has_value() ||
        !DecodeNativeVariables(view, *local_scope, locals, &ignored_scope,
                               &local_cursor)) {
      SetError(error, "native Artemis caret variables are malformed");
      return false;
    }
    cursor = std::max(cursor, local_cursor);
  }
  if (data_cursor != nullptr) *data_cursor = cursor;
  return true;
}

bool IsNativeTransientAudioCommand(std::string_view command) {
  // CSaveData does not serialize either CSoundManager or chronological audio
  // history. Its one persistent looped BGM command is represented separately
  // by fields 28/29; effects remain transient. Voice tags are intentionally
  // excluded here: the active message block stores them in field 24 so the
  // current page can be reconstructed like native Artemis.
  return command == "splay" || command == "sxfade" ||
         command == "sstop" || command == "sfade" ||
         command == "sfadein" || command == "sfadeout" ||
         command == "span" || command == "seplay" ||
         command == "sestop" || command == "sefade" ||
         command == "sefadein" || command == "sefadeout" ||
         command == "sepan";
}

bool IsNativeDerivedRuntimeCommand(std::string_view command) {
  // These built-ins are represented by dedicated CSaveData fields. They can
  // occur in an old Aether field-53 history, but native Serialize never needs
  // to replay the chronological copies in addition to the authoritative
  // object/map field.
  return command == "@" || command == "exec" || command == "skip" ||
         command == "alreadyread" || command == "hide" ||
         command == "rclick" || command == "mouse" ||
         command == "keyconfig" || command == "backloglayer" ||
         command == "writebacklog" || command == "glyph" ||
         command == "fontdefault" || command == "dialog";
}

void ApplyNativeGlobalCommand(
    std::map<std::string, script::RuntimeTag>* commands,
    const script::RuntimeTag& tag) {
  if (commands == nullptr) return;
  const std::string command = Lower(tag.name);
  // Queue delimiters describe script execution, not persistent global state.
  // Older Aether saves put both in field 53's unordered command map. Replaying
  // its sorted keys closes a queue before opening one and captures every
  // subsequent standalone tween in an unclosed queue after loading.
  if (command == "tweenset" || command == "/tweenset") return;
  if (IsNativeTransientAudioCommand(command) ||
      IsNativeDerivedRuntimeCommand(command)) {
    return;
  }
  const script::Value* id_value = NativeAttribute(tag, "id");
  std::string id = id_value == nullptr ? std::string{} : id_value->ToString();
  if ((command == "setonsoundfinish" ||
       command == "delonsoundfinish") && id.empty()) {
    id = "bgm";
  }
  if (command == "delonsoundfinish" || command == "delonvideofinish") {
    commands->erase("seton" + command.substr(5u) + "\x1f" + id);
    return;
  }
  if (command == "setonsoundfinish" || command == "setonvideofinish") {
    commands->insert_or_assign(command + "\x1f" + id, tag);
    return;
  }
  // Field 53 is a map, not a chronological deque. Preserve independent
  // id-bearing compatibility commands while replacing repeated singleton
  // setters with their latest state.
  std::string key = command;
  if (!id.empty()) key += "\x1f" + id;
  commands->insert_or_assign(std::move(key), tag);
}

using NativeLayerCommandMap =
    std::map<std::string, std::vector<script::RuntimeTag>>;

bool NativeLayerIsDescendant(const std::string& id,
                             const std::string& root) {
  return id == root ||
         (id.size() > root.size() && id.compare(0, root.size(), root) == 0 &&
          id[root.size()] == '.');
}

void MergeNativeLayerCommand(
    std::vector<script::RuntimeTag>* commands,
    const script::RuntimeTag& command,
    std::initializer_list<std::string_view> identity = {}) {
  if (commands == nullptr) return;
  const std::string name = Lower(command.name);
  for (auto iterator = commands->rbegin(); iterator != commands->rend();
       ++iterator) {
    if (Lower(iterator->name) != name) continue;
    bool matches = true;
    for (const std::string_view key : identity) {
      const auto old_value = iterator->attributes.find(std::string(key));
      const auto new_value = command.attributes.find(std::string(key));
      if (old_value == iterator->attributes.end() ||
          new_value == command.attributes.end() ||
          old_value->second.ToString() != new_value->second.ToString()) {
        matches = false;
        break;
      }
    }
    if (!matches) continue;
    for (const auto& [key, value] : command.attributes) {
      iterator->attributes.insert_or_assign(key, value);
    }
    return;
  }
  commands->push_back(command);
}

bool ApplyNativeLayerCommand(NativeLayerCommandMap* layers,
                             const script::RuntimeTag& tag) {
  if (layers == nullptr) return false;
  const auto id_attribute = tag.attributes.find("id");
  if (id_attribute == tag.attributes.end()) return false;
  const std::string id = id_attribute->second.ToString();
  if (id.empty()) return false;
  const std::string command = Lower(tag.name);

  // These state transitions mirror the CSaveData map mutations used by the
  // three native command handlers. CommandLyc and anime mode=init replace a
  // layer's command vector; CommandLydel erases every deleted stage node.
  if (command == "lyc" || command == "video" ||
      (command == "anime" &&
       Lower(NativeAttribute(tag, "mode") == nullptr
                 ? std::string{}
                 : NativeAttribute(tag, "mode")->ToString()) == "init")) {
    (*layers)[id] = {tag};
    return true;
  }
  if (command == "lydel" || command == "lydel2") {
    for (auto iterator = layers->begin(); iterator != layers->end();) {
      if (NativeLayerIsDescendant(iterator->first, id)) {
        iterator = layers->erase(iterator);
      } else {
        ++iterator;
      }
    }
    return true;
  }
  if (command == "lyrename") {
    const script::Value* target = NativeAttribute(tag, "to");
    if (target == nullptr) target = NativeAttribute(tag, "name");
    const std::string renamed = target == nullptr ? std::string{}
                                                   : target->ToString();
    if (renamed.empty()) return true;
    std::vector<std::pair<std::string, std::vector<script::RuntimeTag>>>
        moved;
    for (auto iterator = layers->begin(); iterator != layers->end();) {
      if (!NativeLayerIsDescendant(iterator->first, id)) {
        ++iterator;
        continue;
      }
      const std::string suffix = iterator->first.substr(id.size());
      auto commands = std::move(iterator->second);
      const std::string next_id = renamed + suffix;
      for (script::RuntimeTag& saved : commands) {
        saved.attributes.insert_or_assign("id", script::Value(next_id));
      }
      moved.emplace_back(next_id, std::move(commands));
      iterator = layers->erase(iterator);
    }
    for (auto& [next_id, commands] : moved) {
      (*layers)[next_id] = std::move(commands);
    }
    return true;
  }

  std::vector<script::RuntimeTag>& commands = (*layers)[id];
  if (command == "animedel") {
    commands.erase(
        std::remove_if(commands.begin(), commands.end(), [](const auto& item) {
          return Lower(item.name) == "anime";
        }),
        commands.end());
    return true;
  }
  if (command == "lytweendel") {
    commands.erase(
        std::remove_if(commands.begin(), commands.end(), [](const auto& item) {
          return Lower(item.name) == "lytween";
        }),
        commands.end());
    return true;
  }
  if (command == "lytween") {
    const auto number = [&](const char* key) {
      const script::Value* value = NativeAttribute(tag, key);
      return value == nullptr ? 0 : static_cast<int>(value->ToNumber());
    };
    const int loop = NativeAttribute(tag, "loop") != nullptr
                         ? number("loop") : number("repeat");
    const int yoyo = number("yoyo");
    const script::Value* remove = NativeAttribute(tag, "delete");
    if (loop != -1 && yoyo != -1 &&
        (remove == nullptr || !remove->ToBoolean())) {
      // CommandLytween persists finite movement as lyprop at its endpoint,
      // not as a fresh animation. An odd yoyo without loop returns to from.
      const script::Value* property = NativeAttribute(tag, "param");
      const script::Value* value = NativeAttribute(
          tag, loop == 0 && (yoyo & 1) != 0 ? "from" : "to");
      if (property != nullptr && value != nullptr) {
        script::RuntimeTag endpoint;
        endpoint.name = "lyprop";
        endpoint.attributes.emplace("id", script::Value(id));
        endpoint.attributes.emplace(property->ToString(), *value);
        MergeNativeLayerCommand(&commands, endpoint);
      }
    } else {
      // Infinite and delete tweens stay chronological. Merging by command
      // name loses independent properties and leaks old delete/loop flags.
      commands.push_back(tag);
    }
    return true;
  }
  if (command == "lyprop" || command == "lyshader") {
    // MergeLayerCommand(block, true) searches backward for the same command
    // name and overlays every new attribute on that saved block.
    MergeNativeLayerCommand(&commands, tag);
    return true;
  }
  if (command == "lyevent") {
    const std::string mode = Lower(
        NativeAttribute(tag, "mode") == nullptr
            ? std::string{}
            : NativeAttribute(tag, "mode")->ToString());
    const std::string type =
        NativeAttribute(tag, "type") == nullptr
            ? std::string{}
            : NativeAttribute(tag, "type")->ToString();
    if (mode == "disable" || mode == "del" || mode == "delete") {
      commands.erase(
          std::remove_if(
              commands.begin(), commands.end(), [&](const auto& item) {
                const script::Value* saved_type =
                    NativeAttribute(item, "type");
                return Lower(item.name) == "lyevent" &&
                       saved_type != nullptr &&
                       saved_type->ToString() == type;
              }),
          commands.end());
    } else {
      // CommandLyevent passes {mode,type} to the native merge overload. Its
      // init path first purges the old event of that type, making type the
      // stable identity of the active listener.
      MergeNativeLayerCommand(&commands, tag, {"type"});
    }
    return true;
  }

  // lyedit is intentionally chronological: image operations accumulate.
  commands.push_back(tag);
  return true;
}

bool DecodeNativeObjectGraph(const NativeSerializerView& view,
                             ArtemisStateSnapshot* output,
                             std::string* error,
                             bool compacting_runtime_journal = false) {
  if (output == nullptr || view.scopes.empty()) return false;
  ArtemisStateSnapshot decoded;
  decoded.script_state = 1;  // ScriptRunState::kRunning
  const size_t root_scope = view.scopes.size() - 1u;
  std::string native_current_message;
  std::vector<std::string> native_message_stack;
  std::vector<std::string> native_layered_messages;
  NativeFontPropertyMap deferred_font_properties;
  bool has_native_message_state = false;

  if (const auto variables = view.Field(root_scope, 30)) {
    const auto scope = view.ScopeAt(*variables);
    size_t ignored_scope = 0;
    uint32_t ignored_cursor = 0;
    if (!scope.has_value() ||
        !DecodeNativeVariables(view, *scope, &decoded.persistent_variables,
                               &ignored_scope, &ignored_cursor)) {
      SetError(error, "native Artemis variable object is malformed");
      return false;
    }
  } else if (view.Field(root_scope, 2).has_value()) {
    // BOWG/BOWX serialize CArtemisVariables as the root object rather than as
    // CSaveData field 30.
    size_t ignored_scope = 0;
    uint32_t ignored_cursor = 0;
    if (!DecodeNativeVariables(view, root_scope,
                               &decoded.persistent_variables,
                               &ignored_scope, &ignored_cursor)) {
      SetError(error, "native Artemis variable object is malformed");
      return false;
    }
  }

  // CommandMacroadd stores its loaded macro-library filenames directly in
  // CArtemis field 36; CommandMacrodel erases the first matching entry.
  if (const auto macros = view.Field(root_scope, 36)) {
    std::vector<std::string> files;
    if (!DecodeNativeStringCollection(view, *macros, &files)) {
      SetError(error, "native Artemis macro file list is malformed");
      return false;
    }
    for (std::string& file : files) {
      script::RuntimeTag command;
      command.name = "macroadd";
      command.attributes.emplace("file", script::Value(std::move(file)));
      decoded.runtime_journal.push_back(std::move(command));
    }
  }

  const auto parent_carets = view.Field(root_scope, 4);
  uint32_t parent_count = 0;
  if (parent_carets.has_value()) {
    if (!ReadLe32At(view.data, view.data_end, *parent_carets,
                    &parent_count) ||
        parent_count > 4096u) {
      SetError(error, "native Artemis caret stack is malformed");
      return false;
    }
    uint32_t cursor = *parent_carets + 4u;
    decoded.script_frames.reserve(parent_count + 1u);
    decoded.local_variables.reserve(parent_count + 1u);
    for (uint32_t index = 0; index < parent_count; ++index) {
      const auto caret_scope = view.ScopeAt(cursor);
      if (!caret_scope.has_value()) {
        SetError(error, "native Artemis caret scope is missing");
        return false;
      }
      ArtemisSavedScriptFrame frame;
      script::VariableStore::Frame locals;
      if (!DecodeNativeCaret(
              view, *caret_scope, index + 1u, &frame, &locals,
              &decoded.command_queue, &decoded.command_queue_depths, &cursor,
              error) ||
          frame.file.empty()) {
        SetError(error, "native Artemis parent caret is malformed");
        return false;
      }
      decoded.script_frames.push_back(std::move(frame));
      decoded.local_variables.push_back(std::move(locals));
    }
  }

  if (const auto current_caret = view.Field(root_scope, 3)) {
    const auto caret_scope = view.ScopeAt(*current_caret);
    ArtemisSavedScriptFrame frame;
    script::VariableStore::Frame locals;
    uint32_t ignored_cursor = *current_caret;
    if (!caret_scope.has_value() ||
        !DecodeNativeCaret(
            view, *caret_scope, parent_count + 1u, &frame, &locals,
            &decoded.command_queue, &decoded.command_queue_depths,
            &ignored_cursor, error)) {
      SetError(error, "native Artemis active caret is malformed");
      return false;
    }
    if (!frame.file.empty()) {
      decoded.script_frames.push_back(std::move(frame));
      decoded.local_variables.push_back(std::move(locals));
    } else if (parent_count != 0u || !decoded.command_queue.empty()) {
      SetError(error, "native Artemis save has an empty active caret");
      return false;
    } else {
      decoded.script_state = 5;  // ScriptRunState::kExited
    }
  } else if (parent_carets.has_value() && parent_count == 0u) {
    // Accept saves produced by the earlier Aether codec, which placed its
    // sole active caret in field 4. Native Artemis itself always has field 3.
    decoded.script_state = 5;  // ScriptRunState::kExited
  }

  // CSaveData field 31 is the optional CBackLog object. Field 63 is the
  // engine's default CFontProperty at CArtemis+0x3618; confusing the two
  // produces a self-consistent Aether save which native Artemis cannot load.
  if (const auto backlog = view.Field(root_scope, 31)) {
    const auto backlog_scope = view.ScopeAt(*backlog);
    if (!backlog_scope.has_value() ||
        !DecodeNativeBacklog(view, *backlog_scope, &decoded)) {
      SetError(error, "native Artemis backlog object is malformed");
      return false;
    }
  }

  if (const auto font_default = view.Field(root_scope, 63)) {
    const auto font_scope = view.ScopeAt(*font_default);
    script::RuntimeTag tag;
    uint32_t ignored_cursor = 0;
    if (!font_scope.has_value() ||
        !DecodeNativeFontProperty(view, *font_scope, &tag,
                                  &ignored_cursor)) {
      SetError(error, "native Artemis default font property is malformed");
      return false;
    }
    tag.name = "fontdefault";
    decoded.runtime_journal.push_back(std::move(tag));
  }

  // These fields are the embedded CScriptBlock slots written by CommandSeton.
  // They are not part of field 53's generic command map. Field 77 is the
  // no-button setonwindowbutton overload; numbered buttons use field 83.
  for (const uint32_t field :
       {40u, 41u, 42u, 43u, 44u, 45u, 46u, 47u, 48u, 49u, 77u, 33u}) {
    const auto offset = view.Field(root_scope, field);
    if (!offset.has_value()) continue;
    const auto block_scope = view.ScopeAt(*offset);
    script::RuntimeTag block;
    uint32_t ignored_cursor = 0;
    if (!block_scope.has_value() ||
        !DecodeNativeScriptBlock(view, *block_scope, &block,
                                 &ignored_cursor)) {
      SetError(error, "native Artemis singleton event is malformed");
      return false;
    }
    if (!block.name.empty()) {
      decoded.runtime_journal.push_back(std::move(block));
    }
  }

  // Fields 56 and 78 are the normal-release and key-repeat setonpush maps;
  // field 83 is setonwindowbutton. CommandSeton writes those exact engine
  // offsets in all three native variants.
  for (const auto [field, attribute, repeat] :
       {std::tuple<uint32_t, const char*, const char*>{56u, "key", "0"},
        {78u, "key", "1"},
        {83u, "button", nullptr}}) {
    if (const auto offset = view.Field(root_scope, field)) {
      NativeScriptBlockIntMap blocks;
      if (!DecodeNativeScriptBlockIntMap(view, *offset, &blocks)) {
        SetError(error, "native Artemis integer event map is malformed");
        return false;
      }
      for (auto& [key, block] : blocks) {
        block.attributes.insert_or_assign(
            attribute, script::Value(static_cast<int64_t>(key)));
        if (repeat != nullptr) {
          block.attributes.insert_or_assign("keyrepeat",
                                            script::Value(repeat));
        }
        decoded.runtime_journal.push_back(std::move(block));
      }
    }
  }

  // Fields 13/14/59/60 are the in/out/show/hide CTweenInfo presets. Native
  // Deserialize assigns the maps directly; replaying init/add commands gives
  // the renderer the same per-message vectors.
  for (const auto [field, type] :
       {std::pair<uint32_t, const char*>{13u, "in"},
        {14u, "out"}, {59u, "show"}, {60u, "hide"}}) {
    const auto offset = view.Field(root_scope, field);
    if (!offset.has_value()) continue;
    NativeTextTweenMap messages;
    if (!DecodeNativeTextTweenMap(view, *offset, &messages)) {
      SetError(error, "native Artemis text tween map is malformed");
      return false;
    }
    for (auto& [message, tweens] : messages) {
      AppendNativeTextLayerSelection(message, &decoded.runtime_journal);
      script::RuntimeTag initialize;
      initialize.name = "scetween";
      initialize.attributes.emplace("mode", script::Value("init"));
      initialize.attributes.emplace("type", script::Value(type));
      decoded.runtime_journal.push_back(std::move(initialize));
      for (const NativeTextTweenInfo& tween : tweens) {
        static constexpr std::array<const char*, 6> kProperties = {
            "left", "top", "alpha", "xscale", "yscale", "rotate"};
        if (tween.property >= kProperties.size()) continue;
        script::RuntimeTag add;
        add.name = "scetween";
        add.attributes.emplace("mode", script::Value("add"));
        add.attributes.emplace("type", script::Value(type));
        std::string parameter =
            tween.entire != 0 ? "entire" : std::string();
        parameter += kProperties[tween.property];
        add.attributes.emplace("param", script::Value(std::move(parameter)));
        double difference = tween.difference;
        if (tween.property == 2) difference *= 255.0;
        else if (tween.property == 3 || tween.property == 4)
          difference *= 100.0;
        add.attributes.emplace("diff", script::Value(difference));
        add.attributes.emplace(
            "time",
            script::Value(static_cast<int64_t>(tween.duration_ms)));
        add.attributes.emplace(
            "delay", script::Value(static_cast<int64_t>(tween.delay_ms)));
        add.attributes.emplace(
            "randomdelay",
            script::Value(static_cast<int64_t>(tween.random_delay != 0)));
        add.attributes.emplace(
            "ease", script::Value(NativeTweenEasingName(tween.easing)));
        decoded.runtime_journal.push_back(std::move(add));
      }
    }
  }

  // Field 25 is map<string, deque<CFontProperty>>. The deque is the native
  // font stack followed by the active property. Replaying the first property
  // in-place and pushing each successor reconstructs both the active style
  // and the exact /font pop history.
  if (const auto offset = view.Field(root_scope, 25)) {
    NativeFontPropertyMap messages;
    if (!DecodeNativeFontPropertyMap(view, *offset, &messages)) {
      SetError(error, "native Artemis font property map is malformed");
      return false;
    }
    for (auto& [message, properties] : messages) {
      if (properties.empty()) continue;
      if (compacting_runtime_journal) {
        deferred_font_properties.emplace_back(std::move(message),
                                              std::move(properties));
        continue;
      }
      AppendNativeTextLayerSelection(message, &decoded.runtime_journal);
      for (size_t index = 0; index < properties.size(); ++index) {
        properties[index].attributes.insert_or_assign(
            "stack", script::Value(index == 0 ? "0" : "1"));
        // Field 25 assigns the live font deque directly. Replaying it through
        // the portable renderer is an implementation detail and must not add
        // a second set of font commands to field 24/get_message_tags.
        properties[index].attributes.insert_or_assign(
            "__aether_restore_font_state", script::Value("1"));
        decoded.runtime_journal.push_back(std::move(properties[index]));
      }
    }
  }

  // Fields 19/20 are the per-message automode/backlog indicator layers.
  // Preserve the disabled flag separately from the retained layer string;
  // CommandAutomode/CommandBacklog normally retain that string when `layer`
  // is omitted.
  for (const auto [field, command_name] :
       {std::pair<uint32_t, const char*>{19u, "automode"},
        std::pair<uint32_t, const char*>{20u, "backlog"}}) {
    if (const auto offset = view.Field(root_scope, field)) {
      NativeIconInfoMap messages;
      if (!DecodeNativeIconInfoMap(view, *offset, &messages)) {
        SetError(error, "native Artemis icon map is malformed");
        return false;
      }
      for (auto& [message, icon] : messages) {
        AppendNativeTextLayerSelection(message, &decoded.runtime_journal);
        script::RuntimeTag command;
        command.name = command_name;
        command.attributes.emplace("layer",
                                   script::Value(std::move(icon.layer)));
        command.attributes.emplace(
            "__aether_icon_enabled",
            script::Value(static_cast<int64_t>(icon.enabled != 0)));
        decoded.runtime_journal.push_back(std::move(command));
      }
    }
  }

  // Field 18 is CArtemis' map<string, CGlyphInfo>.  It is direct state, not
  // a CScriptBlock collection; rebuild it through CommandGlyph before the
  // exact field-11/12 message pointer is restored at the end.
  if (const auto offset = view.Field(root_scope, 18)) {
    NativeGlyphInfoMap messages;
    if (!DecodeNativeGlyphInfoMap(view, *offset, &messages)) {
      SetError(error, "native Artemis glyph map is malformed");
      return false;
    }
    for (auto& [message, glyph] : messages) {
      AppendNativeTextLayerSelection(message, &decoded.runtime_journal);
      script::RuntimeTag command;
      command.name = "glyph";
      command.attributes.emplace(
          "homing", script::Value(static_cast<int64_t>(glyph.homing != 0)));
      if (glyph.normal_enabled != 0) {
        command.attributes.emplace("layer",
                                   script::Value(glyph.normal_layer));
        command.attributes.emplace(
            "left", script::Value(static_cast<int64_t>(glyph.normal_left)));
        command.attributes.emplace(
            "top", script::Value(static_cast<int64_t>(glyph.normal_top)));
      }
      if (glyph.page_break_enabled != 0) {
        command.attributes.emplace(
            "rplayer", script::Value(glyph.page_break_layer));
        command.attributes.emplace(
            "rpleft",
            script::Value(static_cast<int64_t>(glyph.page_break_left)));
        command.attributes.emplace(
            "rptop",
            script::Value(static_cast<int64_t>(glyph.page_break_top)));
      }
      decoded.runtime_journal.push_back(std::move(command));
    }
  }

  // CSaveData::Deserialize restores these collections by feeding their
  // CScriptBlocks back through CArtemis::Command.  Preserve the native order:
  // per-message singleton state, message command streams, layer creation/media
  // first, remaining layer properties second, then global singleton commands.
  for (const uint32_t field : {66u, 75u}) {
    if (const auto offset = view.Field(root_scope, field)) {
      NativeScriptBlockMap blocks;
      if (!DecodeNativeScriptBlockMap(view, *offset, &blocks)) {
        SetError(error, "native Artemis text-layer command map is malformed");
        return false;
      }
      for (auto& [message, block] : blocks) {
        AppendNativeTextLayerSelection(message, &decoded.runtime_journal);
        decoded.runtime_journal.push_back(std::move(block));
      }
    }
  }

  if (const auto offset = view.Field(root_scope, 24)) {
    NativeScriptBlockVectorMap messages;
    if (!DecodeNativeScriptBlockVectorMap(view, *offset, &messages)) {
      SetError(error, "native Artemis message command map is malformed");
      return false;
    }
    for (auto& [message, blocks] : messages) {
      AppendNativeTextLayerSelection(message, &decoded.runtime_journal);
      bool outgoing = false;
      for (script::RuntimeTag& block : blocks) {
        const std::string command = Lower(block.name);
        // Native Deserialize does not execute scein/sceout blocks. It tracks
        // the last one, assigns the saved show/hide vector after every other
        // command, and immediately finishes the hide vector.
        if (command == "scein") {
          outgoing = false;
        } else if (command == "sceout") {
          outgoing = true;
        } else {
          decoded.runtime_journal.push_back(std::move(block));
        }
      }
      script::RuntimeTag final_tween;
      final_tween.name = outgoing ? "sceout" : "scein";
      // Deserialize rebuilds the saved text layer at its settled visual
      // endpoint. CommandScein/Sceout are not executed as a fresh animation;
      // doing so offsets visible text by the authored entrance delta after a
      // load uses a large negative top delta.
      final_tween.attributes.emplace("__aether_restore_finish",
                                     script::Value("1"));
      decoded.runtime_journal.push_back(std::move(final_tween));
    }
  }
  if (const auto current_message = view.Field(root_scope, 11)) {
    if (!NativeStringAt(view, *current_message, &native_current_message)) {
      SetError(error, "native Artemis current message layer is malformed");
      return false;
    }
    has_native_message_state = true;
  }
  if (const auto stack = view.Field(root_scope, 12)) {
    if (!DecodeNativeStringCollection(view, *stack,
                                      &native_message_stack)) {
      SetError(error, "native Artemis message layer stack is malformed");
      return false;
    }
    has_native_message_state = true;
  }

  if (const auto offset = view.Field(root_scope, 26)) {
    NativeScriptBlockVectorMap layers;
    if (!DecodeNativeScriptBlockVectorMap(view, *offset, &layers)) {
      SetError(error, "native Artemis layer command map is malformed");
      return false;
    }
    NativeLayerCommandMap compacted_layers;
    for (const auto& [id, blocks] : layers) {
      (void)id;
      for (const script::RuntimeTag& block : blocks) {
        ApplyNativeLayerCommand(&compacted_layers, block);
      }
    }
    const auto append_pass =
        [&](bool creation_pass) {
          for (auto& [id, blocks] : compacted_layers) {
            (void)id;
            for (script::RuntimeTag& block : blocks) {
              const std::string command = Lower(block.name);
              const bool creates_or_starts =
                  command == "lyc" || command == "anime" ||
                  command == "video";
              if (creates_or_starts == creation_pass) {
                decoded.runtime_journal.push_back(block);
              }
            }
          }
        };
    append_pass(true);
    append_pass(false);
  }

  if (const auto enabled = view.Field(root_scope, 28)) {
    uint8_t has_singleton = 0;
    if (*enabled >= view.data_end) {
      SetError(error, "native Artemis singleton command flag is malformed");
      return false;
    }
    has_singleton = view.data[*enabled];
    if (has_singleton != 0) {
      const auto command_offset = view.Field(root_scope, 29);
      const auto command_scope =
          command_offset.has_value() ? view.ScopeAt(*command_offset)
                                     : std::nullopt;
      script::RuntimeTag block;
      uint32_t ignored_cursor = 0;
      if (!command_scope.has_value() ||
          !DecodeNativeScriptBlock(view, *command_scope, &block,
                                   &ignored_cursor)) {
        SetError(error, "native Artemis singleton command is malformed");
        return false;
      }
      decoded.runtime_journal.push_back(std::move(block));
    }
  }
  if (const auto offset = view.Field(root_scope, 53)) {
    NativeScriptBlockMap blocks;
    if (!DecodeNativeScriptBlockMap(view, *offset, &blocks)) {
      SetError(error, "native Artemis global command map is malformed");
      return false;
    }
    std::map<std::string, script::RuntimeTag> compacted_globals;
    for (auto& [key, block] : blocks) {
      (void)key;
      ApplyNativeGlobalCommand(&compacted_globals, block);
    }
    for (auto& [key, block] : compacted_globals) {
      (void)key;
      decoded.runtime_journal.push_back(std::move(block));
    }
  }

  if (const auto key_config = view.Field(root_scope, 65)) {
    const auto key_scope = view.ScopeAt(*key_config);
    NativeKeyConfig saved_roles;
    if (!key_scope.has_value() ||
        !DecodeNativeKeyConfig(view, *key_scope, &saved_roles)) {
      SetError(error, "native Artemis key configuration is malformed");
      return false;
    }
    std::set<int32_t> role_ids;
    for (const auto& [role, keys] : NativeDefaultKeyConfig()) {
      (void)keys;
      role_ids.insert(role);
    }
    for (const auto& [role, keys] : saved_roles) {
      (void)keys;
      role_ids.insert(role);
    }
    for (const int32_t role : role_ids) {
      static const std::set<int32_t> kEmpty;
      const auto saved = saved_roles.find(role);
      const auto defaults = NativeDefaultKeyConfig().find(role);
      const std::set<int32_t>& saved_keys =
          saved == saved_roles.end() ? kEmpty : saved->second;
      const std::set<int32_t>& default_keys =
          defaults == NativeDefaultKeyConfig().end()
              ? kEmpty
              : defaults->second;
      if (saved_keys == default_keys) continue;
      script::RuntimeTag command;
      command.name = "keyconfig";
      command.attributes.emplace(
          "role", script::Value(static_cast<int64_t>(role)));
      if (!saved_keys.empty()) {
        std::string keys;
        for (const int32_t key : saved_keys) {
          if (!keys.empty()) keys.push_back(',');
          keys += std::to_string(key);
        }
        command.attributes.emplace("keys", script::Value(std::move(keys)));
      }
      decoded.runtime_journal.push_back(std::move(command));
    }
  }

  // CSaveData keeps the live backlog configuration outside the generic
  // field-53 replay map.  Deserialize applies these members after replaying
  // the saved commands, so append authoritative setters in the same order.
  bool native_backlog_allowed = false;
  bool has_native_backlog_allowed = false;
  if (const auto allowed = view.Field(root_scope, 17)) {
    if (*allowed >= view.data_end) {
      SetError(error, "native Artemis backlog allow flag is malformed");
      return false;
    }
    native_backlog_allowed = view.data[*allowed] != 0;
    has_native_backlog_allowed = true;
  }
  std::vector<std::string> native_backlog_hidden_layers;
  bool has_native_backlog_hidden_layers = false;
  if (const auto hidden = view.Field(root_scope, 37)) {
    if (!DecodeNativeStringCollection(
            view, *hidden, &native_backlog_hidden_layers)) {
      SetError(error, "native Artemis backlog hidden-layer list is malformed");
      return false;
    }
    has_native_backlog_hidden_layers = true;
  }
  if ((has_native_backlog_allowed && native_backlog_allowed) ||
      (has_native_backlog_hidden_layers &&
       !native_backlog_hidden_layers.empty())) {
    script::RuntimeTag backlog;
    backlog.name = "backlog";
    if (has_native_backlog_allowed) {
      backlog.attributes.emplace(
          "allow",
          script::Value(static_cast<int64_t>(native_backlog_allowed)));
    }
    if (has_native_backlog_hidden_layers) {
      backlog.attributes.emplace(
          "hide",
          script::Value(
              JoinNativeStringList(native_backlog_hidden_layers)));
    }
    decoded.runtime_journal.push_back(std::move(backlog));
  }

  std::string native_backlog_layer_id;
  bool has_native_backlog_layer_id = false;
  if (const auto layer = view.Field(root_scope, 62)) {
    if (!NativeStringAt(view, *layer, &native_backlog_layer_id)) {
      SetError(error, "native Artemis backlog layer id is malformed");
      return false;
    }
    has_native_backlog_layer_id = true;
  }
  bool native_backlog_bound = false;
  bool has_native_backlog_bound = false;
  if (const auto bound = view.Field(root_scope, 52)) {
    if (*bound >= view.data_end) {
      SetError(error, "native Artemis backlog bind flag is malformed");
      return false;
    }
    native_backlog_bound = view.data[*bound] != 0;
    has_native_backlog_bound = true;
  }
  bool native_write_backlog = true;
  bool has_native_write_backlog = false;
  if (const auto write = view.Field(root_scope, 61)) {
    if (*write >= view.data_end) {
      SetError(error, "native Artemis backlog write flag is malformed");
      return false;
    }
    native_write_backlog = view.data[*write] != 0;
    has_native_write_backlog = true;
  }
  if ((has_native_backlog_layer_id && !native_backlog_layer_id.empty()) ||
      (has_native_backlog_bound && native_backlog_bound) ||
      (has_native_write_backlog && !native_write_backlog)) {
    script::RuntimeTag backlog_layer;
    backlog_layer.name = "backloglayer";
    if (has_native_backlog_layer_id) {
      backlog_layer.attributes.emplace(
          "id", script::Value(std::move(native_backlog_layer_id)));
    }
    if (has_native_backlog_bound) {
      backlog_layer.attributes.emplace(
          "bind",
          script::Value(static_cast<int64_t>(native_backlog_bound)));
    }
    if (has_native_write_backlog) {
      backlog_layer.attributes.emplace(
          "write",
          script::Value(static_cast<int64_t>(native_write_backlog)));
    }
    decoded.runtime_journal.push_back(std::move(backlog_layer));
  }

  script::RuntimeTag runtime_state;
  runtime_state.name = "__aether_restore_runtime_state";
  bool has_runtime_state = false;
  const auto decode_byte =
      [&](uint32_t field, const char* attribute) -> bool {
    const auto offset = view.Field(root_scope, field);
    if (!offset.has_value()) return true;
    if (*offset >= view.data_end) return false;
    runtime_state.attributes.emplace(
        attribute,
        script::Value(static_cast<int64_t>(view.data[*offset] != 0)));
    has_runtime_state = true;
    return true;
  };
  const auto decode_word =
      [&](uint32_t field, const char* attribute, bool signed_value) -> bool {
    const auto offset = view.Field(root_scope, field);
    if (!offset.has_value()) return true;
    uint32_t value = 0;
    if (!ReadLe32At(view.data, view.data_end, *offset, &value)) return false;
    const int64_t decoded_value =
        signed_value ? static_cast<int64_t>(static_cast<int32_t>(value))
                     : static_cast<int64_t>(value);
    runtime_state.attributes.emplace(attribute,
                                     script::Value(decoded_value));
    has_runtime_state = true;
    return true;
  };
  const auto decode_string =
      [&](uint32_t field, const char* attribute) -> bool {
    const auto offset = view.Field(root_scope, field);
    if (!offset.has_value()) return true;
    std::string value;
    if (!NativeStringAt(view, *offset, &value)) return false;
    runtime_state.attributes.emplace(attribute,
                                     script::Value(std::move(value)));
    has_runtime_state = true;
    return true;
  };
  const auto decode_strings =
      [&](uint32_t field, const char* attribute) -> bool {
    const auto offset = view.Field(root_scope, field);
    if (!offset.has_value()) return true;
    std::vector<std::string> values;
    if (!DecodeNativeStringCollection(view, *offset, &values)) return false;
    runtime_state.attributes.emplace(
        attribute, script::Value(JoinNativeStringList(values)));
    has_runtime_state = true;
    return true;
  };
  if (!decode_byte(1, "automode_allowed") ||
      !decode_byte(72, "automode_enabled") ||
      !decode_byte(57, "automode_stop_by_click") ||
      !decode_byte(58, "automode_stop_by_stop") ||
      !decode_strings(35, "automode_sync_sounds") ||
      !decode_byte(2, "command_skip_allowed") ||
      !decode_byte(73, "command_skip_enabled") ||
      !decode_byte(74, "control_skip_enabled") ||
      !decode_byte(68, "skip_unread") ||
      !decode_byte(71, "already_read_mode") ||
      !decode_byte(15, "hide_allowed") ||
      !decode_strings(16, "hide_windows") ||
      !decode_byte(17, "backlog_allowed") ||
      !decode_strings(37, "backlog_hide_layers") ||
      !decode_byte(6, "rclick_allowed") ||
      !decode_string(51, "rclick_file") ||
      !decode_byte(7, "rclick_active") ||
      !decode_word(8, "rclick_depth", false) ||
      !decode_string(81, "avoid_file") ||
      !decode_word(82, "avoid_window_button", true) ||
      !decode_word(79, "mouse_autohide_ms", true) ||
      !decode_word(9, "debug_mode", true) ||
      !decode_word(39, "debug_level", true) ||
      !decode_string(34, "lua_handler.onEnterFrame") ||
      !decode_string(38, "lua_handler.onClickWait") ||
      !decode_string(50, "lua_handler.onClickWaitOut") ||
      !decode_string(69, "lua_handler.onSave") ||
      !decode_string(70, "lua_handler.onLoad") ||
      !decode_string(84, "lua_handler.onInputEvent") ||
      !decode_string(80, "lua_handler.onDebugSkipOut") ||
      !decode_word(5, "autosave_mode", false)) {
    SetError(error, "native Artemis runtime state is malformed");
    return false;
  }
  // CSaveData field 64 is built from CStage's text-layer map entries whose
  // `layered` flag is true. Native Deserialize installs those wrappers after
  // replaying every saved command, then restores fields 11/12 as the exact
  // current layer and nested chgmsg stack.
  if (const auto layered = view.Field(root_scope, 64)) {
    if (!DecodeNativeStringCollection(view, *layered,
                                      &native_layered_messages)) {
      SetError(error, "native Artemis layered message list is malformed");
      return false;
    }
    for (const std::string& id : native_layered_messages) {
      script::RuntimeTag select;
      select.name = "chgmsg";
      select.attributes.emplace("id", script::Value(id));
      select.attributes.emplace("stack", script::Value("0"));
      select.attributes.emplace("layered", script::Value("1"));
      decoded.runtime_journal.push_back(std::move(select));
    }
    has_native_message_state = true;
  }
  // Native load first assigns field 25's font deques and then replays field
  // 24's message command history. That load-time behavior is correct for a
  // real CSaveData restore, but using it for the periodic journal compactor
  // feeds every saved font snapshot into the already assigned deque. A
  // message such as Winter Kiss' basefont.font01 consequently doubles from
  // 1K to 2K, 4K, ... entries while merely fast-forwarding.
  //
  // During compaction, replay the chronological message blocks first, then
  // replace each live font deque with a marked snapshot. The marker keeps the
  // replacement out of field 24 and out of get_message_tags' script-block
  // history on the next round, making compaction a fixed point without
  // changing actual native save/load ordering.
  for (auto& [message, properties] : deferred_font_properties) {
    AppendNativeTextLayerSelection(message, &decoded.runtime_journal);
    script::RuntimeTag initialize;
    initialize.name = "fontinit";
    initialize.attributes.emplace("__aether_restore_font_state",
                                  script::Value("1"));
    decoded.runtime_journal.push_back(std::move(initialize));
    for (size_t index = 0; index < properties.size(); ++index) {
      properties[index].attributes.insert_or_assign(
          "stack", script::Value(index == 0 ? "0" : "1"));
      properties[index].attributes.insert_or_assign(
          "__aether_restore_font_state", script::Value("1"));
      decoded.runtime_journal.push_back(std::move(properties[index]));
    }
  }
  if (has_native_message_state) {
    script::RuntimeTag restore;
    restore.name = "__aether_restore_message_state";
    restore.attributes.emplace("current",
                               script::Value(native_current_message));
    restore.attributes.emplace(
        "stack_size",
        script::Value(static_cast<int64_t>(native_message_stack.size())));
    for (size_t index = 0; index < native_message_stack.size(); ++index) {
      restore.attributes.emplace("stack." + std::to_string(index),
                                 script::Value(native_message_stack[index]));
    }
    decoded.runtime_journal.push_back(std::move(restore));
  }
  if (has_runtime_state) {
    decoded.runtime_journal.push_back(std::move(runtime_state));
  }

  *output = std::move(decoded);
  return true;
}

bool DecodeNativeVariableRoot(const NativeSerializerView& view,
                              ArtemisStateSnapshot* output,
                              std::string* error, bool globals) {
  if (output == nullptr || view.scopes.empty()) {
    SetError(error, "native Artemis variable object is missing");
    return false;
  }
  ArtemisStateSnapshot decoded;
  if (globals) {
    if (const auto offset = view.Field(view.scopes.size() - 1u, 1)) {
      Reader reader(view.data + *offset, view.data_end - *offset);
      uint32_t files = 0;
      if (!reader.U32(&files) || files > kMaximumCollectionSize) return false;
      for (uint32_t file = 0; file < files; ++file) {
        std::string name;
        uint32_t count = 0;
        if (!reader.String(&name) || !reader.U32(&count) ||
            count > kMaximumCollectionSize) return false;
        auto& nodes = decoded.read_script_nodes[name];
        for (uint32_t node = 0; node < count; ++node) {
          uint32_t index = 0;
          if (!reader.U32(&index)) return false;
          nodes.insert(index);
        }
      }
    }
  }
  decoded.script_state = 1;  // ScriptRunState::kRunning
  size_t ignored_scope = 0;
  uint32_t ignored_cursor = 0;
  if (!DecodeNativeVariables(view, view.scopes.size() - 1u,
                             &decoded.persistent_variables,
                             &ignored_scope, &ignored_cursor)) {
    SetError(error, "native Artemis variable object is malformed");
    return false;
  }
  *output = std::move(decoded);
  return true;
}

bool IsNativeLayerStateCommand(std::string_view command) {
  return command == "lyc" || command == "lyprop" ||
         command == "lyshader" || command == "lyedit" ||
         command == "lydel" || command == "lydel2" ||
         command == "lyrename" || command == "anime" ||
         command == "animedel" || command == "video" ||
         command == "lytween" || command == "lytweendel" ||
         command == "lyevent";
}

void RemoveLegacyFinishedLayerTweens(
    std::vector<script::RuntimeTag>* journal) {
  std::vector<std::string> deleted;
  for (const script::RuntimeTag& tag : *journal) {
    if (Lower(tag.name) != "lytween") continue;
    const script::Value* remove = NativeAttribute(tag, "delete");
    const script::Value* sync = NativeAttribute(tag, "sync");
    const script::Value* id = NativeAttribute(tag, "id");
    const script::Value* loop = NativeAttribute(tag, "loop");
    if (loop == nullptr) loop = NativeAttribute(tag, "repeat");
    const script::Value* yoyo = NativeAttribute(tag, "yoyo");
    if (id != nullptr && remove != nullptr && remove->ToBoolean() &&
        (sync == nullptr || !sync->ToBoolean()) &&
        (loop == nullptr || loop->ToNumber() != -1) &&
        (yoyo == nullptr || yoyo->ToNumber() != -1)) {
      deleted.push_back(id->ToString());
    }
  }
  // Old Aether saves cannot distinguish finished deletes from ones still in
  // flight. Restore their settled endpoint. Native saves and version 4 saves
  // retain live delete animations; only historical Aether data is migrated.
  journal->erase(std::remove_if(journal->begin(), journal->end(),
      [&](const script::RuntimeTag& tag) {
        const script::Value* id = NativeAttribute(tag, "id");
        return id != nullptr && IsNativeLayerStateCommand(Lower(tag.name)) &&
            std::any_of(deleted.begin(), deleted.end(),
                [&](const std::string& parent) {
                  return NativeLayerIsDescendant(id->ToString(), parent);
                });
      }), journal->end());
}

bool IsNativeMessageStateCommand(std::string_view command) {
  return command == "fontinit" || command == "font" ||
         command == "/font" || command == "print" ||
         command == "rt" || command == "rp" ||
         command == "locate" || command == "scetween" ||
         command == "ruby" || command == "/ruby" ||
         command == "voice" || command == "/voice" ||
         command == "wordparts" || command == "prohibit" ||
         command == "indent" || command == "indentmodify" ||
         command == "linkenable" || command == "linkdisable" ||
         command == "linkreset" || command == "link" ||
         command == "/link" || command == "scein" ||
         command == "sceout";
}

std::optional<uint32_t> NativeSingletonEventField(
    std::string_view command) {
  if (command == "setonautomodein") return 40u;
  if (command == "setonautomodeout") return 41u;
  if (command == "setoncommandskipin") return 42u;
  if (command == "setoncommandskipout") return 43u;
  if (command == "setoncontrolskipin") return 44u;
  if (command == "setoncontrolskipout") return 45u;
  if (command == "setonhidein") return 46u;
  if (command == "setonhideout") return 47u;
  if (command == "setonbacklogin") return 48u;
  if (command == "setonbacklogout") return 49u;
  if (command == "setondirchg") return 33u;
  return std::nullopt;
}

bool BuildNativeSerializer(const std::vector<uint8_t>& payload,
                           const ArtemisStateSnapshot& snapshot,
                           std::vector<uint8_t>* output,
                           std::string* error) {
  if (output == nullptr ||
      payload.size() > std::numeric_limits<uint32_t>::max()) {
    SetError(error, "Artemis save serializer stream exceeds 4 GiB");
    return false;
  }
  std::map<std::string, std::vector<script::RuntimeTag>> layer_commands;
  std::map<std::string, std::vector<script::RuntimeTag>> message_commands;
  std::map<std::string, script::RuntimeTag> completed_prohibit_commands;
  std::map<std::string, script::RuntimeTag> active_prohibit_commands;
  std::map<std::string, script::RuntimeTag> completed_layout_commands;
  std::map<std::string, script::RuntimeTag> active_layout_commands;
  std::map<std::string, script::RuntimeTag> global_commands;
  std::map<int32_t, script::RuntimeTag> key_commands;
  std::map<int32_t, script::RuntimeTag> key_repeat_commands;
  std::map<int32_t, script::RuntimeTag> window_button_commands;
  std::map<uint32_t, script::RuntimeTag> singleton_event_commands;
  std::optional<script::RuntimeTag> active_bgm_command;
  std::optional<script::RuntimeTag> native_runtime_state;
  std::array<std::map<std::string, std::vector<NativeTextTweenInfo>>, 4>
      text_tween_maps;
  std::map<std::string, NativeGlyphInfo> glyphs;
  std::map<std::string, NativeIconInfo> automode_icons;
  std::map<std::string, NativeIconInfo> backlog_icons;
  NativeKeyConfig key_config = NativeDefaultKeyConfig();
  struct NativeFontStack {
    NativeFontProperty current;
    std::vector<NativeFontProperty> stack;
  };
  NativeFontProperty default_font;
  std::map<std::string, NativeFontStack> font_stacks;
  std::string current_message;
  std::vector<std::string> message_stack;
  std::vector<std::string> macro_files;
  std::set<std::string> layered_messages;
  std::string backlog_layer_id;
  bool backlog_bound = false;
  bool write_backlog = true;
  const auto font_stack = [&](const std::string& id) -> NativeFontStack& {
    const auto found = font_stacks.find(id);
    if (found != font_stacks.end()) return found->second;
    NativeFontStack state;
    state.current = default_font;
    return font_stacks.emplace(id, std::move(state)).first->second;
  };
  for (const script::RuntimeTag& saved_tag : snapshot.runtime_journal) {
    // Lua tag tables omit boolean false values. Early Aether saves retained
    // them in the extension journal; encoding one into a native script block
    // coerces it to numeric zero and can incorrectly turn an optional alpha
    // into a real alpha=0 property. Scrub the legacy representation before
    // constructing CSaveData's native state graph.
    script::RuntimeTag tag = saved_tag;
    for (auto iterator = tag.attributes.begin();
         iterator != tag.attributes.end();) {
      if (iterator->second.is_bool() && !iterator->second.ToBoolean()) {
        iterator = tag.attributes.erase(iterator);
      } else {
        ++iterator;
      }
    }
    const std::string command = Lower(tag.name);
    if (command == "splay" || command == "sxfade") {
      const script::Value* loop = NativeAttribute(tag, "loop");
      if (loop != nullptr && loop->ToString() == "0") {
        active_bgm_command.reset();
      } else {
        active_bgm_command = tag;
      }
      continue;
    }
    if (command == "sstop") {
      active_bgm_command.reset();
      continue;
    }
    if (active_bgm_command.has_value() &&
        (command == "sfade" || command == "sfadein" ||
         command == "sfadeout")) {
      const script::Value* gain = NativeAttribute(tag, "gain");
      active_bgm_command->attributes["gain"] =
          command == "sfadeout"
              ? script::Value(int64_t{0})
              : (gain == nullptr ? script::Value(int64_t{1000}) : *gain);
      continue;
    }
    if (active_bgm_command.has_value() && command == "span") {
      const script::Value* pan = NativeAttribute(tag, "pan");
      active_bgm_command->attributes["pan"] =
          pan == nullptr ? script::Value(int64_t{0}) : *pan;
      continue;
    }
    if (IsNativeTransientAudioCommand(command)) continue;
    if (command == "__aether_restore_runtime_state") {
      native_runtime_state = tag;
      continue;
    }
    if (command == "macroadd" || command == "macrodel") {
      const script::Value* file = NativeAttribute(tag, "file");
      if (file != nullptr) {
        const std::string value = file->ToString();
        const auto found =
            std::find(macro_files.begin(), macro_files.end(), value);
        if (command == "macroadd") {
          if (found == macro_files.end()) macro_files.push_back(value);
        } else if (found != macro_files.end()) {
          macro_files.erase(found);
        }
      }
      continue;
    }
    if (command == "chgmsg") {
      const auto stack = tag.attributes.find("stack");
      if (stack == tag.attributes.end() || stack->second.ToString() != "0") {
        message_stack.push_back(current_message);
      }
      const auto id = tag.attributes.find("id");
      current_message =
          id == tag.attributes.end() ? std::string() : id->second.ToString();
      (void)font_stack(current_message);
      if (const auto layered = tag.attributes.find("layered");
          layered != tag.attributes.end()) {
        if (layered->second.ToString() == "0") {
          layered_messages.erase(current_message);
        } else {
          layered_messages.insert(current_message);
        }
      }
      continue;
    }
    if (command == "/chgmsg") {
      if (!message_stack.empty()) {
        current_message = std::move(message_stack.back());
        message_stack.pop_back();
      }
      continue;
    }
    bool captured = command == "automode" || command == "backlog";
    if (command == "fontdefault") {
      ApplyNativeFontAttributes(&default_font, tag);
      captured = true;
    } else if (command == "fontinit") {
      NativeFontStack& state = font_stack(current_message);
      state.current = default_font;
      state.stack.clear();
    } else if (command == "font") {
      NativeFontStack& state = font_stack(current_message);
      const script::Value* stack = NativeAttribute(tag, "stack");
      if (stack == nullptr || stack->ToBoolean()) {
        state.stack.push_back(state.current);
      }
      ApplyNativeFontAttributes(&state.current, tag);
    } else if (command == "/font") {
      NativeFontStack& state = font_stack(current_message);
      if (!state.stack.empty()) {
        state.current = state.stack.back();
        state.stack.pop_back();
      }
    } else if (command == "scetween") {
      const script::Value* type_attribute = NativeAttribute(tag, "type");
      const std::string type =
          Lower(type_attribute == nullptr ? "in"
                                          : type_attribute->ToString());
      size_t type_index = 0;
      if (type == "out") type_index = 1;
      else if (type == "show") type_index = 2;
      else if (type == "hide") type_index = 3;
      const script::Value* mode_attribute = NativeAttribute(tag, "mode");
      const std::string mode =
          Lower(mode_attribute == nullptr ? std::string()
                                          : mode_attribute->ToString());
      if (mode == "init") {
        text_tween_maps[type_index][current_message].clear();
      } else if (mode == "add") {
        text_tween_maps[type_index][current_message].push_back(
            NativeTextTweenFromTag(tag, type_index == 1u ||
                                           type_index == 3u));
      }
    } else if (command == "glyph") {
      NativeGlyphInfo& glyph = glyphs[current_message];
      if (const script::Value* layer = NativeAttribute(tag, "layer")) {
        glyph.normal_enabled = 1;
        glyph.normal_layer = layer->ToString();
        if (const script::Value* left = NativeAttribute(tag, "left")) {
          glyph.normal_left = static_cast<int32_t>(left->ToNumber());
        }
        if (const script::Value* top = NativeAttribute(tag, "top")) {
          glyph.normal_top = static_cast<int32_t>(top->ToNumber());
        }
      } else {
        glyph.normal_enabled = 0;
      }
      if (const script::Value* layer = NativeAttribute(tag, "rplayer")) {
        glyph.page_break_enabled = 1;
        glyph.page_break_layer = layer->ToString();
        if (const script::Value* left = NativeAttribute(tag, "rpleft")) {
          glyph.page_break_left = static_cast<int32_t>(left->ToNumber());
        }
        if (const script::Value* top = NativeAttribute(tag, "rptop")) {
          glyph.page_break_top = static_cast<int32_t>(top->ToNumber());
        }
      } else {
        glyph.page_break_enabled = glyph.normal_enabled;
        glyph.page_break_layer = glyph.normal_layer;
        glyph.page_break_left = glyph.normal_left;
        glyph.page_break_top = glyph.normal_top;
      }
      if (const script::Value* homing = NativeAttribute(tag, "homing")) {
        glyph.homing = homing->ToString() != "0";
      }
      captured = true;
    }
    if (command == "automode" || command == "backlog") {
      auto& icons =
          command == "automode" ? automode_icons : backlog_icons;
      NativeIconInfo& icon = icons[current_message];
      if (const script::Value* layer = NativeAttribute(tag, "layer")) {
        icon.enabled = 1;
        icon.layer = layer->ToString();
      } else {
        icon.enabled = 0;
      }
      if (const script::Value* enabled =
              NativeAttribute(tag, "__aether_icon_enabled")) {
        icon.enabled = enabled->ToBoolean() ? 1 : 0;
      }
    }
    if (command == "backloglayer") {
      if (const script::Value* id = NativeAttribute(tag, "id")) {
        backlog_layer_id = id->ToString();
      }
      if (const script::Value* bind = NativeAttribute(tag, "bind")) {
        const std::string value = bind->ToString();
        backlog_bound = !value.empty() && value != "0";
      }
      if (const script::Value* write = NativeAttribute(tag, "write")) {
        const std::string value = write->ToString();
        write_backlog = !value.empty() && value != "0";
      }
      captured = true;
    } else if (command == "writebacklog") {
      const script::Value* mode = NativeAttribute(tag, "mode");
      write_backlog = mode != nullptr && mode->ToString() != "0";
      captured = true;
    } else if (command == "keyconfig") {
      const script::Value* role = NativeAttribute(tag, "role");
      if (role != nullptr) {
        const int32_t role_id =
            static_cast<int32_t>(std::strtol(
                role->ToString().c_str(), nullptr, 10));
        std::set<int32_t>& keys = key_config[role_id];
        keys.clear();
        if (const script::Value* values = NativeAttribute(tag, "keys")) {
          const std::string text = values->ToString();
          size_t begin = 0;
          while (begin <= text.size()) {
            const size_t end = text.find(',', begin);
            const std::string item =
                text.substr(begin, end == std::string::npos
                                       ? std::string::npos
                                       : end - begin);
            keys.insert(static_cast<int32_t>(
                std::strtol(item.c_str(), nullptr, 10)));
            if (end == std::string::npos) break;
            begin = end + 1u;
          }
        }
      }
      captured = true;
    }
    if (command == "setonpush" || command == "delonpush") {
      const auto key = tag.attributes.find("key");
      if (key != tag.attributes.end()) {
        const int32_t value =
            static_cast<int32_t>(key->second.ToNumber());
        if (command == "delonpush") {
          key_commands.erase(value);
          key_repeat_commands.erase(value);
        } else {
          const auto repeat = tag.attributes.find("keyrepeat");
          const bool repeats =
              repeat != tag.attributes.end() &&
              repeat->second.ToString() != "0";
          (repeats ? key_repeat_commands : key_commands)
              .insert_or_assign(value, tag);
          (repeats ? key_commands : key_repeat_commands).erase(value);
        }
        captured = true;
      }
    } else if (command == "setonwindowbutton" ||
               command == "delonwindowbutton") {
      const auto button = tag.attributes.find("button");
      if (button != tag.attributes.end()) {
        const int32_t value =
            static_cast<int32_t>(button->second.ToNumber());
        if (command == "setonwindowbutton") {
          window_button_commands.insert_or_assign(value, tag);
        } else {
          window_button_commands.erase(value);
        }
      } else if (command == "setonwindowbutton") {
        // The no-button overload is the embedded CScriptBlock at field 77;
        // numbered window buttons live in field 83's integer map.
        singleton_event_commands.insert_or_assign(77u, tag);
      } else {
        singleton_event_commands.erase(77u);
      }
      captured = true;
    } else {
      std::string set_command = command;
      if (set_command.rfind("delon", 0) == 0) {
        set_command.replace(0, 5u, "seton");
      }
      if (const auto field = NativeSingletonEventField(set_command)) {
        if (command.rfind("delon", 0) == 0) {
          singleton_event_commands.erase(*field);
        } else {
          singleton_event_commands.insert_or_assign(*field, tag);
        }
        captured = true;
      }
    }
    const bool restoring_font_state =
        (command == "fontinit" || command == "font" ||
         command == "/font") &&
        NativeAttribute(tag, "__aether_restore_font_state") != nullptr;
    if (IsNativeMessageStateCommand(command) && !restoring_font_state) {
      // CommandRp archives the current text-layer command vector into
      // CBackLog, clears it, and carries the active prohibit/layout singleton
      // into fields 66/75. Fields 67/76 retain only an unfinished page. The
      // rp block itself is never appended after that clear.
      if (command == "rp") {
        message_commands[current_message].clear();
        if (const auto prohibit =
                active_prohibit_commands.find(current_message);
            prohibit != active_prohibit_commands.end()) {
          completed_prohibit_commands.insert_or_assign(
              current_message, prohibit->second);
          active_prohibit_commands.erase(prohibit);
        }
        if (const auto layout =
                active_layout_commands.find(current_message);
            layout != active_layout_commands.end()) {
          completed_layout_commands.insert_or_assign(
              current_message, layout->second);
          active_layout_commands.erase(layout);
        }
      } else {
        message_commands[current_message].push_back(tag);
        if (command == "prohibit") {
          active_prohibit_commands.insert_or_assign(current_message, tag);
        } else if (command == "indent" || command == "wordparts") {
          active_layout_commands.insert_or_assign(current_message, tag);
        }
      }
      captured = true;
    } else if (restoring_font_state) {
      // CompactRuntimeJournal appends a direct font-deque replacement after
      // the chronological message commands. It participates in field 25's
      // live state above, but must not become another field 24 command or the
      // next compaction would duplicate the same stack again.
      captured = true;
    }
    if (IsNativeLayerStateCommand(command)) {
      captured = ApplyNativeLayerCommand(&layer_commands, tag) || captured;
    }
    if (!captured) {
      ApplyNativeGlobalCommand(&global_commands, tag);
    }
  }
  std::map<std::string, std::vector<NativeFontProperty>> font_properties;
  for (auto& [message, state] : font_stacks) {
    std::vector<NativeFontProperty>& properties = font_properties[message];
    properties = std::move(state.stack);
    properties.push_back(std::move(state.current));
  }
  const script::RuntimeTag empty_runtime_state;
  const script::RuntimeTag& state =
      native_runtime_state.has_value() ? *native_runtime_state
                                       : empty_runtime_state;
  const auto boolean = [&](const char* name, bool fallback) {
    const script::Value* value = NativeAttribute(state, name);
    return value == nullptr ? fallback : value->ToBoolean();
  };
  const auto number = [&](const char* name, uint32_t fallback) {
    return NativeUnsignedAttribute(state, name, fallback);
  };
  const auto string = [&](const char* name,
                          const std::string& fallback = std::string{}) {
    const script::Value* value = NativeAttribute(state, name);
    return value == nullptr ? fallback : value->ToString();
  };

  NativeSerializerWriter serializer;
  const script::RuntimeTag empty_block;
  const auto singleton = [&](uint32_t field) -> const script::RuntimeTag& {
    const auto found = singleton_event_commands.find(field);
    return found == singleton_event_commands.end() ? empty_block
                                                    : found->second;
  };
  const auto write_singleton = [&](uint32_t field) {
    return serializer.ScriptBlockObject(field, singleton(field), error);
  };

  // Exact root-field sequence from CSaveData::Serialize in libartemis.so.
  // The AETH extension is deliberately appended after all native fields so
  // native directory ordering remains intact.
  if (!serializer.ByteField(1, boolean("automode_allowed", false), error) ||
      !serializer.ByteField(72, boolean("automode_enabled", false), error) ||
      !serializer.IconInfoMap(19, automode_icons, error) ||
      !serializer.ByteField(2, boolean("command_skip_allowed", false),
                            error) ||
      !serializer.ByteField(73, boolean("command_skip_enabled", false),
                            error) ||
      !serializer.ByteField(74, boolean("control_skip_enabled", false),
                            error) ||
      !serializer.StringCollection(36, macro_files, error) ||
      !serializer.ByteField(71, boolean("already_read_mode", false), error) ||
      !serializer.Carets(snapshot, error) ||
      !serializer.ByteField(6, boolean("rclick_allowed", false), error) ||
      !serializer.StringField(51, string("rclick_file", "rclick.iet"),
                              error) ||
      !serializer.ByteField(7, boolean("rclick_active", false), error) ||
      !serializer.WordField(8, number("rclick_depth", 0), error) ||
      !serializer.WordField(5, number("autosave_mode", 1), error) ||
      !serializer.WordField(9, number("debug_mode", 0), error) ||
      !serializer.WordField(39, number("debug_level", 0), error) ||
      !serializer.ByteField(
          57, boolean("automode_stop_by_click", false), error) ||
      !serializer.ByteField(
          58, boolean("automode_stop_by_stop", false), error) ||
      !serializer.StringCollection(
          35, SplitNativeStringList(string("automode_sync_sounds")),
          error) ||
      !serializer.ByteField(68, boolean("skip_unread", false), error) ||
      !serializer.StringField(81, string("avoid_file"), error) ||
      !serializer.WordField(82, number("avoid_window_button", 0), error) ||
      !serializer.StringField(11, current_message, error) ||
      !serializer.StringCollection(12, message_stack, error)) {
    return false;
  }
  if (!serializer.BeginObject(63, error) ||
      !serializer.FontProperty(default_font, error)) {
    return false;
  }
  serializer.EndObject();
  if (!serializer.TextTweenMap(13, text_tween_maps[0], error) ||
      !serializer.TextTweenMap(14, text_tween_maps[1], error) ||
      !serializer.TextTweenMap(59, text_tween_maps[2], error) ||
      !serializer.TextTweenMap(60, text_tween_maps[3], error) ||
      !serializer.ByteField(15, boolean("hide_allowed", false), error) ||
      !serializer.StringCollection(
          16, SplitNativeStringList(string("hide_windows")), error) ||
      !serializer.StringField(62, backlog_layer_id, error) ||
      !serializer.ByteField(52, backlog_bound, error) ||
      !serializer.ByteField(61, write_backlog, error) ||
      !serializer.ByteField(17, boolean("backlog_allowed", false), error) ||
      !serializer.StringCollection(
          37, SplitNativeStringList(string("backlog_hide_layers")),
          error) ||
      !serializer.IconInfoMap(20, backlog_icons, error) ||
      !serializer.GlyphInfoMap(18, glyphs, error) ||
      !serializer.WordField(79, number("mouse_autohide_ms", 0), error) ||
      !serializer.ScriptBlockIntMap(56, key_commands, error) ||
      !serializer.ScriptBlockIntMap(78, key_repeat_commands, error)) {
    return false;
  }
  for (const uint32_t field :
       {40u, 41u, 42u, 43u, 44u, 45u, 46u, 47u, 48u, 49u}) {
    if (!write_singleton(field)) return false;
  }
  if (!serializer.ScriptBlockIntMap(83, window_button_commands, error) ||
      !write_singleton(77) || !write_singleton(33) ||
      !serializer.StringField(
          34, string("lua_handler.onEnterFrame"), error) ||
      !serializer.StringField(
          38, string("lua_handler.onClickWait"), error) ||
      !serializer.StringField(
          50, string("lua_handler.onClickWaitOut"), error) ||
      !serializer.StringField(69, string("lua_handler.onSave"), error) ||
      !serializer.StringField(70, string("lua_handler.onLoad"), error) ||
      !serializer.StringField(
          84, string("lua_handler.onInputEvent"), error) ||
      !serializer.StringField(
          80, string("lua_handler.onDebugSkipOut"), error) ||
      !serializer.ScriptBlockVectorMap(24, message_commands, error) ||
      !serializer.FontPropertyMap(25, font_properties, error) ||
      !serializer.ScriptBlockMap(66, completed_prohibit_commands, error) ||
      !serializer.ScriptBlockMap(67, active_prohibit_commands, error) ||
      !serializer.ScriptBlockMap(75, completed_layout_commands, error) ||
      !serializer.ScriptBlockMap(76, active_layout_commands, error) ||
      !serializer.ScriptBlockVectorMap(26, layer_commands, error) ||
      !serializer.ScriptBlockMap(53, global_commands, error) ||
      !serializer.ByteField(28, active_bgm_command.has_value(), error)) {
    return false;
  }
  if (active_bgm_command.has_value() &&
      !serializer.ScriptBlockObject(29, *active_bgm_command, error)) {
    return false;
  }
  if (!serializer.KeyConfig(key_config, error)) return false;
  if (!serializer.BeginObject(30, error) ||
      !serializer.ArtemisVariables(snapshot.persistent_variables, error)) {
    return false;
  }
  serializer.EndObject();
  if (!serializer.StringCollection(
          64, std::vector<std::string>(layered_messages.begin(),
                                       layered_messages.end()),
          error) ||
      !serializer.Backlog(snapshot, error) ||
      !serializer.Field(kAetherNativeExtensionField, error)) {
    return false;
  }
  serializer.bytes().insert(serializer.bytes().end(), payload.begin(),
                            payload.end());
  return serializer.Finish(output, error);
}

bool ExtractNativeSerializerExtension(const uint8_t* data, size_t size,
                                      std::vector<uint8_t>* output,
                                      std::string* error) {
  if (output == nullptr) return false;
  NativeSerializerView view;
  if (!ParseNativeSerializerView(data, size, &view, error)) return false;
  const std::optional<uint32_t> extension_offset =
      view.Field(view.scopes.size() - 1u, kAetherNativeExtensionField);
  if (!extension_offset.has_value() ||
      *extension_offset > view.data_end ||
      view.data_end - *extension_offset < kHeaderSize) {
    SetError(error,
             "native Artemis serializer payload is not yet importable");
    return false;
  }
  const size_t offset = *extension_offset;
  if (!std::equal(kMagic.begin(), kMagic.end(), data + offset)) {
    SetError(error,
             "native Artemis serializer payload is not yet importable");
    return false;
  }
  uint64_t payload_size = 0;
  if (!ReadLe64At(data, view.data_end, offset + kMagic.size() + 4u,
                  &payload_size) ||
      payload_size > kMaximumPayloadSize ||
      payload_size > view.data_end - offset - kHeaderSize) {
    SetError(error, "native Artemis serializer extension is invalid");
    return false;
  }
  const size_t total_size =
      kHeaderSize + static_cast<size_t>(payload_size);
  output->assign(data + offset, data + offset + total_size);
  return true;
}

}  // namespace

bool ArtemisStateCodec::Encode(const ArtemisStateSnapshot& snapshot,
                               std::vector<uint8_t>* output,
                               std::string* error) {
  if (error != nullptr) error->clear();
  if (output == nullptr) {
    SetError(error, "Artemis save output is null");
    return false;
  }
  if (snapshot.local_variables.size() != snapshot.script_frames.size()) {
    SetError(error, "Artemis save stack/local-frame depth mismatch");
    return false;
  }
  if (snapshot.script_frames.size() > 4096u) {
    SetError(error, "Artemis save script stack is too deep");
    return false;
  }
  if (snapshot.command_queue.size() != snapshot.command_queue_depths.size()) {
    SetError(error, "Artemis save command/depth count mismatch");
    return false;
  }
  Writer payload;
  payload.U32(snapshot.script_state);
  payload.U64(snapshot.wait_remaining_ms);
  payload.U64(snapshot.frame_number);
  if (!payload.FrameData(snapshot.persistent_variables, error)) return false;
  payload.U32(static_cast<uint32_t>(snapshot.script_frames.size()));
  for (size_t index = 0; index < snapshot.script_frames.size(); ++index) {
    const auto& frame = snapshot.script_frames[index];
    if (!payload.String(frame.file, error)) return false;
    payload.U64(frame.node);
    payload.U64(frame.branch_entry);
    payload.U8(frame.macro ? 1u : 0u);
    if (!payload.String(frame.macro_name, error)) return false;
    payload.U8(frame.event_frame ? 1u : 0u);
    payload.U32(frame.event_resume_state);
    if (
        !payload.FrameData(snapshot.local_variables[index], error)) {
      return false;
    }
  }
  if (!WriteTags(&payload, snapshot.command_queue, error)) return false;
  payload.U32(static_cast<uint32_t>(snapshot.command_queue_depths.size()));
  for (const uint32_t depth : snapshot.command_queue_depths) {
    if (depth > snapshot.script_frames.size()) {
      SetError(error, "Artemis save command stack depth is invalid");
      return false;
    }
    payload.U32(depth);
  }
  if (!WriteTags(&payload, snapshot.runtime_journal, error)) {
    return false;
  }
  if (payload.bytes.size() > kMaximumPayloadSize) {
    SetError(error, "Artemis save payload exceeds 256 MiB");
    return false;
  }
  const auto digest = storage::ComputeSha1(payload.bytes.data(),
                                           payload.bytes.size());
  Writer result;
  result.bytes.insert(result.bytes.end(), kMagic.begin(), kMagic.end());
  result.U32(kVersion);
  result.U64(payload.bytes.size());
  result.bytes.insert(result.bytes.end(), digest.begin(), digest.end());
  result.bytes.insert(result.bytes.end(), payload.bytes.begin(),
                      payload.bytes.end());
  std::vector<uint8_t> serializer;
  if (!BuildNativeSerializer(result.bytes, snapshot, &serializer, error)) {
    return false;
  }

  uLongf compressed_size =
      compressBound(static_cast<uLong>(serializer.size()));
  std::vector<uint8_t> compressed(compressed_size);
  const int zlib_result =
      compress2(compressed.data(), &compressed_size, serializer.data(),
                static_cast<uLong>(serializer.size()), Z_BEST_COMPRESSION);
  if (zlib_result != Z_OK) {
    SetError(error, "unable to compress Artemis save serializer stream");
    return false;
  }
  compressed.resize(static_cast<size_t>(compressed_size));

  Writer native;
  native.bytes.insert(native.bytes.end(), kNativeMagic.begin(),
                      kNativeMagic.end());
  native.U8(kNativeSaveType);
  native.U32(kNativeSaveVersion);
  native.U32(static_cast<uint32_t>(serializer.size()));
  native.bytes.insert(native.bytes.end(), compressed.begin(), compressed.end());
  *output = std::move(native.bytes);
  return true;
}

bool ArtemisStateCodec::EncodeNativeVariables(
    const script::VariableStore::Frame& variables, uint8_t native_type,
    uint32_t native_version, std::vector<uint8_t>* output,
    std::string* error,
    const std::map<std::string, std::set<uint32_t>>& read_nodes) {
  if (error != nullptr) error->clear();
  if (output == nullptr) {
    SetError(error, "Artemis native variable output is null");
    return false;
  }
  if ((native_type != static_cast<uint8_t>('G') &&
       native_type != static_cast<uint8_t>('X')) ||
      native_version < 1000u || native_version > 1099u) {
    SetError(error, "invalid native Artemis variable save header");
    return false;
  }

  const char prefix =
      native_type == static_cast<uint8_t>('G') ? 'g' : 's';
  script::VariableStore::Frame selected;
  selected.reserve(variables.size());
  for (const auto& value : variables) {
    if (value.first.size() >= 2u && value.first[0] == prefix &&
        value.first[1] == '.') {
      selected.emplace(value.first, value.second);
    }
  }

  // BOWG field 1 is CArtemis's file -> read-node set; field 2 is g.*.
  // BOWX contains the ordinary CArtemisVariables object for s.*.
  NativeSerializerWriter serializer_writer;
  if (native_type == static_cast<uint8_t>('G')) {
    if (!serializer_writer.Field(1, error)) return false;
    serializer_writer.U32(static_cast<uint32_t>(read_nodes.size()));
    for (const auto& entry : read_nodes) {
      if (!serializer_writer.String(entry.first, error)) return false;
      serializer_writer.U32(static_cast<uint32_t>(entry.second.size()));
      for (uint32_t index : entry.second) serializer_writer.U32(index);
    }
    if (!serializer_writer.Field(2, error) ||
        !serializer_writer.StringMap(selected, false, error)) return false;
  } else if (!serializer_writer.ArtemisVariables(
                 selected, error, /*native_save_filter=*/false)) {
    return false;
  }
  std::vector<uint8_t> serializer;
  if (!serializer_writer.Finish(&serializer, error)) return false;

  Writer native;
  native.bytes.insert(native.bytes.end(), kNativeMagic.begin(),
                      kNativeMagic.end());
  native.U8(native_type);
  native.U32(native_version);
  if (native_version >= 1002u) {
    uLongf compressed_size =
        compressBound(static_cast<uLong>(serializer.size()));
    std::vector<uint8_t> compressed(compressed_size);
    const int zlib_result =
        compress2(compressed.data(), &compressed_size, serializer.data(),
                  static_cast<uLong>(serializer.size()),
                  Z_BEST_COMPRESSION);
    if (zlib_result != Z_OK) {
      SetError(error,
               "unable to compress native Artemis variable serializer");
      return false;
    }
    compressed.resize(static_cast<size_t>(compressed_size));
    native.U32(static_cast<uint32_t>(serializer.size()));
    native.bytes.insert(native.bytes.end(), compressed.begin(),
                        compressed.end());
  } else {
    native.bytes.insert(native.bytes.end(), serializer.begin(),
                        serializer.end());
  }
  *output = std::move(native.bytes);
  return true;
}

bool ArtemisStateCodec::CompactRuntimeJournal(
    const std::vector<script::RuntimeTag>& journal,
    std::vector<script::RuntimeTag>* output, std::string* error) {
  if (error != nullptr) error->clear();
  if (output == nullptr) {
    SetError(error, "Artemis compact journal output is null");
    return false;
  }
  const std::vector<std::string> root_layer_order =
      NativeRootLayerOrder(journal);
  ArtemisStateSnapshot snapshot;
  snapshot.runtime_journal = journal;
  std::vector<uint8_t> serializer;
  const std::vector<uint8_t> empty_extension;
  if (!BuildNativeSerializer(empty_extension, snapshot, &serializer, error)) {
    return false;
  }
  NativeSerializerView view;
  if (!ParseNativeSerializerView(serializer.data(), serializer.size(), &view,
                                 error)) {
    return false;
  }
  ArtemisStateSnapshot compacted;
  if (!DecodeNativeObjectGraph(view, &compacted, error, true)) return false;
  PreserveNativeRootLayerOrder(root_layer_order, &compacted);
  *output = std::move(compacted.runtime_journal);
  return true;
}

bool ArtemisStateCodec::Decode(const void* data, size_t size,
                               ArtemisStateSnapshot* output,
                               std::string* error) {
  if (error != nullptr) error->clear();
  if (data == nullptr || output == nullptr) {
    SetError(error, "Artemis save is truncated");
    return false;
  }
  const auto* bytes = static_cast<const uint8_t*>(data);
  if (size >= kLegacyNativeHeaderSize &&
      std::equal(kNativeMagic.begin(), kNativeMagic.end(), bytes)) {
    Reader native(bytes + kNativeMagic.size(),
                  size - kNativeMagic.size());
    uint8_t type = 0;
    uint32_t version = 0;
    if (!native.U8(&type) || !native.U32(&version) ||
        (type != 'S' && type != 'G' && type != 'X') ||
        version < 1000u || version > 1099u) {
      SetError(error, "invalid native Artemis save header");
      return false;
    }
    std::vector<uint8_t> serializer;
    if (version >= 1002u) {
      uint32_t uncompressed_size = 0;
      if (!native.U32(&uncompressed_size) ||
          uncompressed_size > kMaximumNativeSerializerSize ||
          size < kNativeHeaderSize) {
        SetError(error, "invalid native Artemis save header");
        return false;
      }
      serializer.resize(uncompressed_size);
      uLongf actual_size = static_cast<uLongf>(serializer.size());
      const int zlib_result =
          uncompress(serializer.data(), &actual_size,
                     bytes + kNativeHeaderSize,
                     static_cast<uLong>(size - kNativeHeaderSize));
      if (zlib_result != Z_OK || actual_size != serializer.size()) {
        SetError(error, "Artemis save integrity check failed");
        return false;
      }
    } else {
      if (size - kLegacyNativeHeaderSize > kMaximumNativeSerializerSize) {
        SetError(error, "native Artemis serializer payload is too large");
        return false;
      }
      serializer.assign(bytes + kLegacyNativeHeaderSize, bytes + size);
    }
    NativeSerializerView native_view;
    if (!ParseNativeSerializerView(serializer.data(), serializer.size(),
                                   &native_view, error)) {
      return false;
    }
    // BOWG and BOWX contain only the root CArtemisVariables object. Their
    // small field IDs overlap CSaveData's ordinary BOWS fields, so decoding
    // them as a complete runtime graph would misinterpret variable field 3 as
    // the active caret.
    if (type == 'G' || type == 'X') {
      return DecodeNativeVariableRoot(native_view, output, error, type == 'G');
    }
    if (native_view
            .Field(native_view.scopes.size() - 1u,
                   kAetherNativeExtensionField)
            .has_value()) {
      std::vector<uint8_t> extension;
      if (!ExtractNativeSerializerExtension(
              serializer.data(), serializer.size(), &extension, error)) {
        return false;
      }
      ArtemisStateSnapshot extended_snapshot;
      if (!Decode(extension.data(), extension.size(), &extended_snapshot,
                  error)) {
        return false;
      }
      Reader extension_header(extension.data() + kMagic.size(),
                              extension.size() - kMagic.size());
      uint32_t extension_version = 0;
      extension_header.U32(&extension_version);
      const bool has_explicit_root_layer_order =
          HasExplicitNativeRootLayerOrder(extended_snapshot.runtime_journal);
      const std::vector<std::string> root_layer_order =
          has_explicit_root_layer_order
              ? NativeRootLayerOrder(extended_snapshot.runtime_journal)
              : std::vector<std::string>{};

      // The extension preserves Aether-only caret details and variable types,
      // while the native object graph is the authoritative compact runtime
      // state. Older builds restored the extension's chronological journal,
      // causing tens of thousands of obsolete setonpush/layer/audio commands
      // to execute on every load. Decode the BOWS graph that was written next
      // to it and use only its current-state command set, matching native
      // CSaveData::Deserialize without losing the richer script snapshot.
      ArtemisStateSnapshot native_snapshot;
      std::string native_error;
      if (DecodeNativeObjectGraph(native_view, &native_snapshot,
                                  &native_error)) {
        if (extension_version < 4u) {
          RemoveLegacyFinishedLayerTweens(&native_snapshot.runtime_journal);
        }
        if (has_explicit_root_layer_order) {
          PreserveNativeRootLayerOrder(root_layer_order, &native_snapshot);
        }
        extended_snapshot.runtime_journal =
            std::move(native_snapshot.runtime_journal);
      }
      *output = std::move(extended_snapshot);
      return true;
    }
    return DecodeNativeObjectGraph(native_view, output, error);
  }
  if (size < kHeaderSize) {
    SetError(error, "Artemis save is truncated");
    return false;
  }
  if (!std::equal(kMagic.begin(), kMagic.end(), bytes)) {
    SetError(error, "Artemis save magic is invalid");
    return false;
  }
  Reader header(bytes + kMagic.size(), size - kMagic.size());
  uint32_t version = 0;
  uint64_t payload_size = 0;
  if (!header.U32(&version) || !header.U64(&payload_size) ||
      (version < 1u || version > kVersion) ||
      payload_size > kMaximumPayloadSize ||
      payload_size != size - kHeaderSize) {
    SetError(error, version < 1u || version > kVersion
                        ? "unsupported Artemis save version"
                        : "invalid Artemis save length");
    return false;
  }
  const uint8_t* stored_digest = bytes + 8u + 4u + 8u;
  const uint8_t* payload_data = bytes + kHeaderSize;
  const auto actual_digest = storage::ComputeSha1(payload_data,
                                                  static_cast<size_t>(payload_size));
  if (!std::equal(actual_digest.begin(), actual_digest.end(), stored_digest)) {
    SetError(error, "Artemis save integrity check failed");
    return false;
  }

  Reader reader(payload_data, static_cast<size_t>(payload_size));
  ArtemisStateSnapshot decoded;
  if (!reader.U32(&decoded.script_state) ||
      !reader.U64(&decoded.wait_remaining_ms) ||
      !reader.U64(&decoded.frame_number) ||
      !reader.FrameData(&decoded.persistent_variables)) {
    SetError(error, "Artemis save variable header is malformed");
    return false;
  }
  uint32_t frame_count = 0;
  if (!reader.U32(&frame_count) || frame_count > 4096u) {
    SetError(error, "Artemis save script stack is malformed");
    return false;
  }
  decoded.script_frames.resize(frame_count);
  decoded.local_variables.resize(frame_count);
  for (uint32_t index = 0; index < frame_count; ++index) {
    auto& frame = decoded.script_frames[index];
    uint8_t macro = 0;
    if (!reader.String(&frame.file) ||
        !reader.U64(&frame.node) || !reader.U64(&frame.branch_entry) ||
        !reader.U8(&macro) || macro > 1u ||
        !reader.String(&frame.macro_name)) {
      SetError(error, "Artemis save script frame is malformed");
      return false;
    }
    frame.macro = macro != 0;
    if (version >= 3u) {
      uint8_t event_frame = 0;
      if (!reader.U8(&event_frame) || event_frame > 1u ||
          !reader.U32(&frame.event_resume_state)) {
        SetError(error, "Artemis save event frame is malformed");
        return false;
      }
      frame.event_frame = event_frame != 0;
    }
    if ((frame.file.empty() && !frame.event_frame) ||
        !reader.FrameData(&decoded.local_variables[index])) {
      SetError(error, "Artemis save script frame is malformed");
      return false;
    }
  }
  if (!ReadTags(&reader, &decoded.command_queue)) {
    SetError(error, "Artemis save command data is malformed");
    return false;
  }
  if (version >= 2u) {
    uint32_t depth_count = 0;
    if (!reader.U32(&depth_count) ||
        depth_count != decoded.command_queue.size()) {
      SetError(error, "Artemis save command depth data is malformed");
      return false;
    }
    decoded.command_queue_depths.resize(depth_count);
    for (uint32_t& depth : decoded.command_queue_depths) {
      if (!reader.U32(&depth) || depth > frame_count) {
        SetError(error, "Artemis save command depth data is malformed");
        return false;
      }
    }
  } else {
    // Version 1 drained a single global queue.  Treat its pending commands as
    // belonging to the currently active script frame.
    decoded.command_queue_depths.assign(decoded.command_queue.size(),
                                        frame_count);
  }
  if (!ReadTags(&reader, &decoded.runtime_journal) ||
      reader.remaining() != 0) {
    SetError(error, "Artemis save command data is malformed");
    return false;
  }
  if (version < 4u) {
    std::vector<script::RuntimeTag> compacted;
    if (!CompactRuntimeJournal(decoded.runtime_journal, &compacted, error)) {
      return false;
    }
    RemoveLegacyFinishedLayerTweens(&compacted);
    decoded.runtime_journal = std::move(compacted);
  }
  *output = std::move(decoded);
  return true;
}

}  // namespace aetherinternal::artemis::runtime
