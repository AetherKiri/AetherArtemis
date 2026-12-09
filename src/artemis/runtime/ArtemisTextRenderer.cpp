#include "ArtemisTextRenderer.h"
#include "ArtemisTextRaster.h"
#include "LocalTextTranslation.h"

#if defined(__ANDROID__)
#include <android/log.h>
#define AETHER_TEXT_DIAG(message) \
  __android_log_print(ANDROID_LOG_INFO, "AetherArtemisDiag", "%s", message)
#else
#define AETHER_TEXT_DIAG(message) ((void)0)
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>
#include <utility>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SYNTHESIS_H

namespace aetherinternal::artemis::runtime {
namespace {

std::vector<uint32_t> DecodeUtf8(const std::string& source) {
  std::vector<uint32_t> result;
  for (size_t index = 0; index < source.size();) {
    const uint8_t first = static_cast<uint8_t>(source[index++]);
    if (first < 0x80u) {
      result.push_back(first);
      continue;
    }
    uint32_t codepoint = 0xfffdu;
    size_t continuation = 0;
    if ((first & 0xe0u) == 0xc0u) {
      codepoint = first & 0x1fu;
      continuation = 1;
    } else if ((first & 0xf0u) == 0xe0u) {
      codepoint = first & 0x0fu;
      continuation = 2;
    } else if ((first & 0xf8u) == 0xf0u) {
      codepoint = first & 0x07u;
      continuation = 3;
    } else {
      result.push_back(codepoint);
      continue;
    }
    if (index + continuation > source.size()) {
      result.push_back(0xfffdu);
      break;
    }
    bool valid = true;
    for (size_t offset = 0; offset < continuation; ++offset) {
      const uint8_t next = static_cast<uint8_t>(source[index++]);
      if ((next & 0xc0u) != 0x80u) {
        valid = false;
        break;
      }
      codepoint = (codepoint << 6u) | (next & 0x3fu);
    }
    result.push_back(valid ? codepoint : 0xfffdu);
  }
  return result;
}

void BlendPixel(RgbaImage* image, int x, int y, uint32_t argb,
                uint8_t coverage) {
  if (image == nullptr || x < 0 || y < 0 ||
      x >= static_cast<int>(image->width) ||
      y >= static_cast<int>(image->height) || coverage == 0) {
    return;
  }
  const uint8_t color_alpha = static_cast<uint8_t>(argb >> 24u);
  const uint32_t source_alpha =
      (static_cast<uint32_t>(coverage) * color_alpha + 127u) / 255u;
  if (source_alpha == 0) return;
  const uint8_t source_r = static_cast<uint8_t>(argb >> 16u);
  const uint8_t source_g = static_cast<uint8_t>(argb >> 8u);
  const uint8_t source_b = static_cast<uint8_t>(argb);
  const size_t offset =
      (static_cast<size_t>(y) * image->width + static_cast<size_t>(x)) * 4u;
  const uint32_t destination_alpha = image->pixels[offset + 3u];
  const uint32_t inverse = 255u - source_alpha;
  const uint32_t output_alpha =
      source_alpha + (destination_alpha * inverse + 127u) / 255u;
  if (output_alpha == 0) return;
  const auto channel = [&](uint8_t source, uint8_t destination) {
    const uint32_t premultiplied =
        static_cast<uint32_t>(source) * source_alpha +
        (static_cast<uint32_t>(destination) * destination_alpha * inverse +
         127u) /
            255u;
    return static_cast<uint8_t>((premultiplied + output_alpha / 2u) /
                                output_alpha);
  };
  image->pixels[offset] = channel(source_r, image->pixels[offset]);
  image->pixels[offset + 1u] = channel(source_g, image->pixels[offset + 1u]);
  image->pixels[offset + 2u] = channel(source_b, image->pixels[offset + 2u]);
  image->pixels[offset + 3u] = static_cast<uint8_t>(output_alpha);
}

struct TextMatrix {
  double a = 1;
  double b = 0;
  double c = 0;
  double d = 1;
  double tx = 0;
  double ty = 0;
};

TextMatrix Multiply(const TextMatrix& left, const TextMatrix& right) {
  TextMatrix result;
  result.a = left.a * right.a + left.c * right.b;
  result.b = left.b * right.a + left.d * right.b;
  result.c = left.a * right.c + left.c * right.d;
  result.d = left.b * right.c + left.d * right.d;
  result.tx = left.a * right.tx + left.c * right.ty + left.tx;
  result.ty = left.b * right.tx + left.d * right.ty + left.ty;
  return result;
}

TextMatrix Translation(double x, double y) {
  TextMatrix result;
  result.tx = x;
  result.ty = y;
  return result;
}

TextMatrix ScaleRotate(double scale_x, double scale_y, double degrees) {
  const double radians = degrees * 3.14159265358979323846 / 180.0;
  const double sine = std::sin(radians);
  const double cosine = std::cos(radians);
  TextMatrix result;
  result.a = cosine * scale_x;
  result.b = sine * scale_x;
  result.c = -sine * scale_y;
  result.d = cosine * scale_y;
  return result;
}

bool Invert(const TextMatrix& matrix, TextMatrix* inverse) {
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

std::pair<double, double> Transform(const TextMatrix& matrix, double x,
                                    double y) {
  return {matrix.a * x + matrix.c * y + matrix.tx,
          matrix.b * x + matrix.d * y + matrix.ty};
}

}  // namespace

class ArtemisTextRenderer::FontBackend {
 public:
  explicit FontBackend(storage::ArtemisVfs* vfs) : vfs_(vfs) {
    AETHER_TEXT_DIAG("FontBackend before FT_Init_FreeType");
    if (FT_Init_FreeType(&library_) != 0) library_ = nullptr;
    AETHER_TEXT_DIAG("FontBackend after FT_Init_FreeType");
  }

  ~FontBackend() {
    for (auto& item : faces_) {
      if (item.second->face != nullptr) FT_Done_Face(item.second->face);
    }
    if (library_ != nullptr) FT_Done_FreeType(library_);
  }

  bool RestoreCache(const std::string& prefix, std::string* error) {
    if (error != nullptr) error->clear();
    if (vfs_ == nullptr || prefix.empty()) return true;

    std::vector<std::shared_ptr<RgbaImage>> atlases;
    for (uint32_t index = 0; index < 4096u; ++index) {
      std::vector<uint8_t> png;
      storage::PfError storage_error;
      const std::string path =
          prefix + std::to_string(index) + ".png";
      if (!vfs_->ReadAll(path, &png, &storage_error)) break;
      auto image = std::make_shared<RgbaImage>();
      std::string decode_error;
      if (!ImageDecoder::Decode(png.data(), png.size(), path, image.get(),
                                &decode_error)) {
        if (error != nullptr) {
          *error = decode_error.empty()
                       ? "invalid Artemis font-cache atlas: " + path
                       : decode_error;
        }
        return false;
      }
      atlases.push_back(std::move(image));
    }

    std::vector<uint8_t> index_bytes;
    storage::PfError storage_error;
    if (!vfs_->ReadAll(prefix + "index.dat", &index_bytes, &storage_error)) {
      // CFontCacheDumper::Restore treats a missing bundle as a silent no-op.
      return true;
    }

    size_t cursor = 0;
    const auto read_u32 = [&]() -> std::optional<uint32_t> {
      if (index_bytes.size() - cursor < 4u) return std::nullopt;
      const uint32_t value =
          static_cast<uint32_t>(index_bytes[cursor]) |
          static_cast<uint32_t>(index_bytes[cursor + 1u]) << 8u |
          static_cast<uint32_t>(index_bytes[cursor + 2u]) << 16u |
          static_cast<uint32_t>(index_bytes[cursor + 3u]) << 24u;
      cursor += 4u;
      return value;
    };
    const auto read_float = [&]() -> std::optional<float> {
      const auto bits = read_u32();
      if (!bits.has_value()) return std::nullopt;
      float value = 0;
      static_assert(sizeof(value) == sizeof(*bits));
      const uint32_t raw = *bits;
      std::memcpy(&value, &raw, sizeof(value));
      return value;
    };

    const auto count = read_u32();
    if (!count.has_value() || *count > 2u * 1024u * 1024u) {
      if (error != nullptr) *error = "invalid Artemis font-cache index";
      return false;
    }

    std::vector<CachedGlyph> restored;
    restored.reserve(*count);
    for (uint32_t index = 0; index < *count; ++index) {
      const auto name_size = read_u32();
      if (!name_size.has_value() || *name_size > 1024u * 1024u ||
          index_bytes.size() - cursor < *name_size) {
        if (error != nullptr) *error = "truncated Artemis font-cache name";
        return false;
      }
      CachedGlyph glyph;
      glyph.face.assign(
          reinterpret_cast<const char*>(index_bytes.data() + cursor),
          *name_size);
      cursor += *name_size;
      for (uint32_t& property : glyph.properties) {
        const auto value = read_u32();
        if (!value.has_value()) {
          if (error != nullptr) {
            *error = "truncated Artemis font-cache property";
          }
          return false;
        }
        property = *value;
      }
      const auto atlas_index = read_u32();
      const auto left = read_float();
      const auto top = read_float();
      const auto right = read_float();
      const auto bottom = read_float();
      if (!atlas_index.has_value() || !left.has_value() || !top.has_value() ||
          !right.has_value() || !bottom.has_value() ||
          *atlas_index >= atlases.size()) {
        if (error != nullptr) *error = "invalid Artemis font-cache surface";
        return false;
      }
      const auto& atlas = atlases[*atlas_index];
      const int clip_left = static_cast<int>(std::lround(*left));
      const int clip_top = static_cast<int>(std::lround(*top));
      const int clip_right = static_cast<int>(std::lround(*right));
      const int clip_bottom = static_cast<int>(std::lround(*bottom));
      if (!atlas || !atlas->valid() || clip_left < 0 || clip_top < 0 ||
          clip_right < clip_left || clip_bottom < clip_top ||
          clip_right >= static_cast<int>(atlas->width) ||
          clip_bottom >= static_cast<int>(atlas->height)) {
        if (error != nullptr) *error = "invalid Artemis font-cache clip";
        return false;
      }
      glyph.image = std::make_shared<RgbaImage>();
      glyph.image->width =
          static_cast<uint32_t>(clip_right - clip_left + 1);
      glyph.image->height =
          static_cast<uint32_t>(clip_bottom - clip_top + 1);
      glyph.image->pixels.resize(
          static_cast<size_t>(glyph.image->width) *
          glyph.image->height * 4u);
      for (uint32_t row = 0; row < glyph.image->height; ++row) {
        const size_t source_offset =
            (static_cast<size_t>(clip_top + static_cast<int>(row)) *
                 atlas->width +
             static_cast<size_t>(clip_left)) *
            4u;
        const size_t destination_offset =
            static_cast<size_t>(row) * glyph.image->width * 4u;
        std::copy_n(atlas->pixels.data() + source_offset,
                    static_cast<size_t>(glyph.image->width) * 4u,
                    glyph.image->pixels.data() + destination_offset);
      }
      restored.push_back(std::move(glyph));
    }
    cached_glyphs_ = std::move(restored);
    return true;
  }

  bool Draw(MessageState* message, uint32_t image_width,
            const std::string& text, std::vector<RasterBlock>* output,
            std::string* error) {
    if (message == nullptr) return false;
    const TextStyle& style = message->style;
    FaceRecord* record = Face(style.face, error);
    if (record == nullptr || image_width == 0 || output == nullptr) {
      return false;
    }
    const uint32_t pixel_size = static_cast<uint32_t>(
        std::max(1.0, std::round(style.size)));
    FT_Size_RequestRec size_request{};
    // CFreeTypeFont::COneFont initializes this request as CELL (type 3) and
    // updates only its height before every glyph load. Set_Pixel_Sizes uses
    // nominal face metrics and produces visibly different cell extents.
    size_request.type = FT_SIZE_REQUEST_TYPE_CELL;
    size_request.height = static_cast<FT_Long>(pixel_size) << 6;
    if (FT_Request_Size(record->face, &size_request) != 0) {
      if (error != nullptr) *error = "FreeType rejected Artemis font size";
      return false;
    }
    FT_Matrix font_transform{};
    font_transform.xx = 1 << 16;
    font_transform.yy = 1 << 16;
    font_transform.xy =
        style.italic ? static_cast<FT_Fixed>(std::lround(0.207 * 65536.0))
                     : 0;
    FT_Set_Transform(record->face, &font_transform, nullptr);
    // `entirexscale`/`entireyscale` are COneBlock display transforms. Native
    // Artemis deliberately rasterizes at the unscaled font size (titles use
    // 66% entire scale as a 1.5x supersampling technique), then transforms the
    // block. They must not lower the FreeType resolution or layout width.
    const double horizontal_ratio = 1.0;
    const int outline = static_cast<int>(std::clamp(
        std::lround(style.outline), 0l, 8l));
    // CFontProperty stores shadow as a pixel extent.  CFontRenderer does not
    // derive it from the point size: shadow=1 is one pixel at every size.
    const int shadow_offset = static_cast<int>(
        std::clamp<uint32_t>(style.shadow, 0u, 8u));
    // Native font-cache surfaces contain a complete cell, with the glyph's
    // bearing already applied inside it. CFreeTypeFont::Init places the cell
    // baseline at y_ppem * ascender / units_per_EM (integer division), not
    // FreeType's rounded size-metrics ascender.
    const int cached_cell_ascent = record->face->units_per_EM != 0u
        ? static_cast<int>(record->face->size->metrics.y_ppem) *
              record->face->ascender / record->face->units_per_EM
        : static_cast<int>(record->face->size->metrics.ascender >> 6);
    const double normal_top =
        style.space_top + static_cast<double>(style.ruby_size) +
        static_cast<double>(style.ruby_shadow) +
        static_cast<double>(style.ruby_outline) * 2.0 +
        style.space_middle;
    const double block_bottom =
        static_cast<double>(style.shadow) +
        static_cast<double>(style.outline) * 2.0;
    // COneBlock::GetHeight is the complete property box, including the ruby
    // reservation and both sides of the outline. COneLine::Linefeed advances
    // by that block height rather than by only `size + spacemiddle`.
    const double line_height = std::max<double>(
        1, normal_top + pixel_size + block_bottom + style.space_bottom);
    if (message->cursor_y <= 0) {
      // cursor_y is the normal-glyph baseline. Ruby occupies the property box
      // above it even when the current block has no ruby annotation.
      message->cursor_y = pixel_size + normal_top;
    }

    struct PreparedGlyph {
      double surface_width = 0;
      double advance = 0;
      GlyphRaster raster;
    };
    struct PreparedBlock {
      std::vector<PreparedGlyph> glyphs;
      uint32_t character_count = 0;
      uint32_t first = 0;
      uint8_t flags = 0;
    };
    struct PlacedBlock {
      uint64_t block_id = 0;
      size_t output_index = 0;
      double left = 0;
      double baseline = 0;
    };

    std::vector<std::vector<uint32_t>> units;
    const std::vector<uint32_t> codepoints = DecodeUtf8(text);
    for (size_t index = 0; index < codepoints.size();) {
      const uint32_t codepoint = codepoints[index];
      if (codepoint == '\r') {
        ++index;
        continue;
      }
      if (codepoint == '\n') {
        units.push_back({codepoint});
        ++index;
        continue;
      }
      const bool configured_word_part =
          message->word_parts_configured &&
          message->word_parts.count(codepoint) != 0;
      const bool fallback_word_part =
          !message->word_parts_configured &&
          ((codepoint >= 'A' && codepoint <= 'Z') ||
           (codepoint >= 'a' && codepoint <= 'z'));
      const bool grouped = configured_word_part || fallback_word_part;
      std::vector<uint32_t> unit;
      do {
        unit.push_back(codepoints[index++]);
        if (!grouped || index >= codepoints.size()) break;
        const uint32_t next = codepoints[index];
        const bool next_matches = message->word_parts_configured
                                      ? message->word_parts.count(next) != 0
                                      : ((next >= 'A' && next <= 'Z') ||
                                         (next >= 'a' && next <= 'z'));
        if (!next_matches) break;
      } while ( unit.size() < 1023u );
      units.push_back(std::move(unit));
    }

    const auto prepare = [&](const std::vector<uint32_t>& unit,
                             PreparedBlock* block) {
      if (block == nullptr || unit.empty()) return false;
      block->character_count = static_cast<uint32_t>(unit.size());
      block->first = unit.front();
      if (unit.size() == 1) {
        if (message->prohibit_head.count(unit.front()) != 0)
          block->flags |= 1u;
        if (message->prohibit_foot.count(unit.front()) != 0)
          block->flags |= 2u;
        if (message->indent_pairs.count(unit.front()) != 0) {
          block->flags |= 4u;
        } else if (!message->active_indent_closers.empty() &&
                   message->active_indent_closers.back() == unit.front()) {
          block->flags |= 8u;
        }
      }
      for (const uint32_t codepoint : unit) {
        PreparedGlyph prepared;
        if (auto cached = CachedSurface(style, pixel_size, codepoint)) {
          // Only remove the cell's outline/shadow padding from its advance.
          // Reusing a freshly rasterized glyph's tight bitmap bounds here
          // offsets cached CJK characters and punctuation a second time.
          prepared.surface_width = std::max(
              0.0, static_cast<double>(cached->width) -
                       2.0 * outline - shadow_offset);
          prepared.advance = prepared.surface_width + style.kerning;
          prepared.raster = GlyphRaster{
              std::move(cached), -static_cast<double>(outline),
              -static_cast<double>(cached_cell_ascent + outline)};
          block->glyphs.push_back(std::move(prepared));
          continue;
        }
        const FT_UInt glyph_index =
            FT_Get_Char_Index(record->face, codepoint);
        if (FT_Load_Glyph(record->face, glyph_index, FT_LOAD_DEFAULT) != 0) {
          continue;
        }
        if (style.bold) FT_GlyphSlot_Embolden(record->face->glyph);
        if (FT_Render_Glyph(record->face->glyph, FT_RENDER_MODE_NORMAL) != 0) {
          continue;
        }
        const FT_Bitmap& bitmap = record->face->glyph->bitmap;
        const double advance = record->face->glyph->advance.x / 64.0;
        const double bitmap_right = record->face->glyph->bitmap_left +
                                    static_cast<double>(bitmap.width);
        // CFreeTypeFont::GetGlyph expands the character surface when the
        // rendered bitmap extends beyond FreeType's nominal advance.
        prepared.surface_width =
            std::max({0.0, advance, bitmap_right}) * horizontal_ratio;
        // Native COneChar::GetWidth includes the configured kerning, while
        // COneBlock subtracts it once at the end. Thus a one-character CJK
        // block is never narrowed by negative kerning, and an N-character
        // word block contains exactly N-1 kerning gaps.
        prepared.advance = prepared.surface_width + style.kerning;
        const int glyph_x = static_cast<int>(std::lround(
            record->face->glyph->bitmap_left * horizontal_ratio));
        const int glyph_y = -record->face->glyph->bitmap_top;
        if (bitmap.width != 0 && bitmap.rows != 0) {
          const int bitmap_width =
              static_cast<int>(std::floor((bitmap.width - 1u) *
                                          horizontal_ratio)) +
              1;
          const int decoration_thickness = std::max(
              1, static_cast<int>(std::lround(pixel_size / 16.0)));
          const int underline_y = std::max(
              decoration_thickness,
              static_cast<int>(std::lround(pixel_size / 12.0)));
          const int strikeout_y =
              -static_cast<int>(std::lround(pixel_size * 0.32));
          const int minimum_x = std::min(
              glyph_x - outline,
              (style.underline || style.strikeout) ? 0 : glyph_x - outline);
          const int minimum_y = std::min(
              glyph_y - outline,
              style.strikeout ? strikeout_y : glyph_y - outline);
          const int maximum_x = std::max(
              glyph_x + bitmap_width + std::max(outline, shadow_offset),
              (style.underline || style.strikeout)
                  ? static_cast<int>(std::ceil(prepared.surface_width))
                  : glyph_x + bitmap_width);
          const int maximum_y = std::max(
              glyph_y + static_cast<int>(bitmap.rows) +
                  std::max(outline, shadow_offset),
              style.underline ? underline_y + decoration_thickness
                              : glyph_y + static_cast<int>(bitmap.rows));
          auto sprite = std::make_shared<RgbaImage>();
          sprite->width =
              static_cast<uint32_t>(std::max(1, maximum_x - minimum_x));
          sprite->height =
              static_cast<uint32_t>(std::max(1, maximum_y - minimum_y));
          sprite->pixels.assign(
              static_cast<size_t>(sprite->width) * sprite->height * 4u, 0);
          const auto bitmap_coverage = [&](int column, int row) -> uint8_t {
            if (column < 0 || row < 0 ||
                column >= static_cast<int>(bitmap.width) ||
                row >= static_cast<int>(bitmap.rows)) {
              return 0;
            }
            const int pitch = bitmap.pitch;
            const uint8_t* bitmap_row = pitch >= 0
                ? bitmap.buffer + static_cast<size_t>(row) * pitch
                : bitmap.buffer +
                      static_cast<size_t>(bitmap.rows - 1u - row) *
                          static_cast<size_t>(-pitch);
            return bitmap_row[column];
          };
          const auto draw_bitmap = [&](int offset_x, int offset_y,
                                       uint32_t color) {
            for (uint32_t row = 0; row < bitmap.rows; ++row) {
              for (uint32_t column = 0; column < bitmap.width; ++column) {
                const uint8_t coverage = bitmap_coverage(
                    static_cast<int>(column), static_cast<int>(row));
                const int scaled_x = static_cast<int>(std::floor(
                    static_cast<double>(column) * horizontal_ratio));
                BlendPixel(sprite.get(),
                           glyph_x + scaled_x + offset_x - minimum_x,
                           glyph_y + static_cast<int>(row) + offset_y -
                               minimum_y,
                           color, coverage);
              }
            }
          };
          if (style.shadow) {
            draw_bitmap(shadow_offset, shadow_offset, style.shadow_color);
          }
          if (outline > 0) {
            // Native CFontRenderer grows grayscale glyph coverage with a
            // square max filter. It then blends antialiased foreground edge
            // pixels against that continuous outline. Repeatedly stamping
            // the glyph at a handful of integer offsets leaves diagonal gaps
            // and accumulates uneven alpha, which shows up as dark stippling
            // around one-pixel dialogue outlines.
            std::vector<uint8_t> glyph_coverage(
                static_cast<size_t>(bitmap.width) * bitmap.rows);
            for (uint32_t row = 0; row < bitmap.rows; ++row) {
              for (uint32_t column = 0; column < bitmap.width; ++column) {
                glyph_coverage[static_cast<size_t>(row) * bitmap.width +
                               column] =
                    bitmap_coverage(static_cast<int>(column),
                                    static_cast<int>(row));
              }
            }
            const text_raster::CoverageMask outline_coverage =
                text_raster::GrowNativeOutlineCoverage(
                    glyph_coverage, bitmap.width, bitmap.rows,
                    static_cast<uint32_t>(outline));
            for (int row = -outline;
                 row < static_cast<int>(bitmap.rows) + outline; ++row) {
              for (int column = -outline;
                   column < static_cast<int>(bitmap.width) + outline;
                   ++column) {
                const uint8_t grown_coverage = outline_coverage.At(
                    static_cast<uint32_t>(column + outline),
                    static_cast<uint32_t>(row + outline));
                if (grown_coverage == 0) continue;
                const uint8_t foreground_coverage =
                    bitmap_coverage(column, row);
                const text_raster::OutlinedPixel pixel =
                    text_raster::ComposeNativeOutlinedPixel(
                        foreground_coverage, grown_coverage, style.color,
                        style.outline_color);
                const int scaled_x = static_cast<int>(std::floor(
                    static_cast<double>(column) * horizontal_ratio));
                BlendPixel(sprite.get(),
                           glyph_x + scaled_x - minimum_x,
                           glyph_y + row - minimum_y,
                           pixel.color, pixel.coverage);
              }
            }
          } else {
            draw_bitmap(0, 0, style.color);
          }
          const auto draw_decoration = [&](int y) {
            const int right =
                std::max(1, static_cast<int>(
                                std::ceil(prepared.surface_width)));
            for (int row = 0; row < decoration_thickness; ++row) {
              for (int x = 0; x < right; ++x) {
                BlendPixel(sprite.get(), x - minimum_x,
                           y + row - minimum_y, style.color, 255);
              }
            }
          };
          if (style.underline) draw_decoration(underline_y);
          if (style.strikeout) draw_decoration(strikeout_y);
          prepared.raster = GlyphRaster{std::move(sprite),
                                        static_cast<double>(minimum_x),
                                        static_cast<double>(minimum_y)};
        } else {
          if (style.underline || style.strikeout) {
            const int thickness = std::max(
                1, static_cast<int>(std::lround(pixel_size / 16.0)));
            const int underline_y = std::max(
                thickness,
                static_cast<int>(std::lround(pixel_size / 12.0)));
            const int strikeout_y =
                -static_cast<int>(std::lround(pixel_size * 0.32));
            const int minimum_y =
                style.strikeout ? strikeout_y : underline_y;
            const int maximum_y =
                style.underline ? underline_y + thickness
                                : strikeout_y + thickness;
            auto sprite = std::make_shared<RgbaImage>();
            sprite->width = static_cast<uint32_t>(std::max(
                1, static_cast<int>(std::ceil(prepared.surface_width))));
            sprite->height =
                static_cast<uint32_t>(std::max(1, maximum_y - minimum_y));
            sprite->pixels.assign(
                static_cast<size_t>(sprite->width) * sprite->height * 4u, 0);
            const auto line = [&](int y) {
              for (int row = 0; row < thickness; ++row) {
                for (uint32_t x = 0; x < sprite->width; ++x) {
                  BlendPixel(sprite.get(), static_cast<int>(x),
                             y + row - minimum_y, style.color, 255);
                }
              }
            };
            if (style.underline) line(underline_y);
            if (style.strikeout) line(strikeout_y);
            prepared.raster = GlyphRaster{
                std::move(sprite), 0, static_cast<double>(minimum_y)};
          } else {
            // COneBlock retains non-rendering spaces in its character/delay
            // tables. A null raster preserves that slot for scetween.
            prepared.raster =
                GlyphRaster{nullptr, 0, -static_cast<double>(pixel_size)};
          }
        }
        block->glyphs.push_back(std::move(prepared));
      }
      return !block->glyphs.empty();
    };

    const auto block_width = [&](const PreparedBlock& block) {
      double width = 0;
      for (const PreparedGlyph& glyph : block.glyphs) {
        width += glyph.advance;
      }
      return block.glyphs.empty() ? 0.0 : width - style.kerning;
    };
    const auto place = [&](const PreparedBlock& prepared, double left,
                           double baseline) {
      RasterBlock block;
      block.width = block_width(prepared);
      block.layout_left = left;
      block.layout_baseline = baseline;
      block.layout_top = baseline - pixel_size - normal_top;
      block.layout_height = line_height;
      block.character_count = prepared.character_count;
      block.flags = prepared.flags;
      double pen = 0;
      for (const PreparedGlyph& glyph : prepared.glyphs) {
        GlyphRaster raster = glyph.raster;
        raster.left += left + pen;
        raster.top += baseline;
        block.glyphs.push_back(std::move(raster));
        pen += glyph.advance;
      }
      return block;
    };
    std::vector<PlacedBlock> current_line;
    current_line.reserve(message->current_line_block_ids.size() +
                         units.size());
    std::vector<uint64_t> valid_line_block_ids;
    valid_line_block_ids.reserve(message->current_line_block_ids.size());
    for (const uint64_t block_id : message->current_line_block_ids) {
      const auto block = std::find_if(
          message->blocks.begin(), message->blocks.end(),
          [&](const BlockState& candidate) {
            return candidate.id == block_id;
          });
      if (block != message->blocks.end() && !block->retiring) {
        valid_line_block_ids.push_back(block_id);
        current_line.push_back(
            PlacedBlock{block_id, 0, block->layout_left,
                        block->layout_baseline});
      }
    }
    message->current_line_block_ids = std::move(valid_line_block_ids);
    const auto existing_block =
        [&](const PlacedBlock& placed) -> BlockState* {
          if (placed.block_id == 0) return nullptr;
          const auto found = std::find_if(
              message->blocks.begin(), message->blocks.end(),
              [&](const BlockState& candidate) {
                return candidate.id == placed.block_id;
              });
          return found == message->blocks.end() ? nullptr : &*found;
        };
    const auto placed_width = [&](const PlacedBlock& placed) {
      if (BlockState* block = existing_block(placed)) {
        return block->layout_width;
      }
      return output->at(placed.output_index).width;
    };
    const auto placed_characters = [&](const PlacedBlock& placed) {
      if (BlockState* block = existing_block(placed)) {
        return block->character_count;
      }
      return output->at(placed.output_index).character_count;
    };
    const auto placed_flags = [&](const PlacedBlock& placed) {
      if (BlockState* block = existing_block(placed)) return block->flags;
      return output->at(placed.output_index).flags;
    };
    const auto move_placed = [&](PlacedBlock* placed, double left,
                                 double baseline) {
      if (placed == nullptr) return;
      if (BlockState* block = existing_block(*placed)) {
        const double delta_x =
            left - block->layout_left - block->alignment_shift;
        const double delta_y = baseline - block->layout_baseline;
        for (GlyphState& glyph : message->glyphs) {
          if (glyph.block_id != block->id) continue;
          glyph.raster.left += delta_x;
          glyph.raster.top += delta_y;
        }
        block->layout_left = left;
        block->layout_baseline = baseline;
        block->layout_top += delta_y;
        block->alignment_shift = 0;
        block->line_origin_x = 0;
        block->line_origin_y = 0;
        block->line_rotation = 0;
      } else {
        RasterBlock& pending = output->at(placed->output_index);
        const double delta_x =
            left - pending.layout_left - pending.alignment_shift;
        const double delta_y = baseline - pending.layout_baseline;
        for (GlyphRaster& raster : pending.glyphs) {
          raster.left += delta_x;
          raster.top += delta_y;
        }
        pending.layout_left = left;
        pending.layout_baseline = baseline;
        pending.layout_top += delta_y;
        pending.alignment_shift = 0;
        pending.line_origin_x = 0;
        pending.line_origin_y = 0;
        pending.line_rotation = 0;
      }
      placed->left = left;
      placed->baseline = baseline;
    };
    const auto set_line_active = [&](const PlacedBlock& placed,
                                     bool active) {
      if (placed.block_id == 0) {
        output->at(placed.output_index).active_line = active;
      }
    };
    const auto finalize_line = [&]() {
      if (current_line.empty()) return;
      const std::string alignment = Lower(style.align);
      const double remaining =
          static_cast<double>(image_width) - message->cursor_x;
      double leading = 0;
      double justify_gap = 0;
      if (alignment == "center") {
        leading = remaining * 0.5;
      } else if (alignment == "right") {
        leading = remaining;
      } else if (alignment == "equalize" || alignment == "justify" ||
                 alignment == "justified") {
        if (message->line_block_count > 1) {
          justify_gap =
              remaining / static_cast<double>(message->line_block_count - 1);
        }
      }
      const size_t justify_index =
          message->active_indent_offsets.empty() ? 0u : 1u;
      for (size_t index = 0; index < current_line.size(); ++index) {
        const PlacedBlock& placed = current_line[index];
        const double shift =
            leading + justify_gap * static_cast<double>(justify_index + index);
        if (BlockState* block = existing_block(placed)) {
          const double delta = shift - block->alignment_shift;
          for (GlyphState& glyph : message->glyphs) {
            if (glyph.block_id == block->id) glyph.raster.left += delta;
          }
          block->alignment_shift = shift;
          block->line_origin_x =
              style.vertical ? static_cast<double>(image_width) * 0.5 : 0;
          block->line_origin_y =
              style.vertical ? static_cast<double>(image_width) * 0.5 : 0;
          block->line_rotation = style.vertical ? 90 : 0;
        } else {
          RasterBlock& pending = output->at(placed.output_index);
          const double delta = shift - pending.alignment_shift;
          for (GlyphRaster& raster : pending.glyphs) raster.left += delta;
          pending.alignment_shift = shift;
          pending.line_origin_x =
              style.vertical ? static_cast<double>(image_width) * 0.5 : 0;
          pending.line_origin_y =
              style.vertical ? static_cast<double>(image_width) * 0.5 : 0;
          pending.line_rotation = style.vertical ? 90 : 0;
        }
      }
    };
    const auto linefeed = [&](bool logical) {
      message->current_width =
          std::max(message->current_width, message->cursor_x);
      message->cursor_x = message->active_indent_offsets.empty()
                              ? 0
                              : message->active_indent_offsets.back();
      message->cursor_y += line_height;
      message->current_height = std::max(
          message->current_height, message->cursor_y + block_bottom);
      message->line_character_count = 0;
      message->line_block_count =
          message->active_indent_offsets.empty() ? 0u : 1u;
      if (logical) message->logical_character_count = 0;
      message->current_line_block_ids.clear();
    };

    for (const std::vector<uint32_t>& unit : units) {
      if (unit.size() == 1 && unit.front() == '\n') {
        for (const PlacedBlock& placed : current_line) {
          set_line_active(placed, false);
        }
        finalize_line();
        linefeed(true);
        current_line.clear();
        continue;
      }
      PreparedBlock prepared;
      if (!prepare(unit, &prepared)) continue;
      const double width = block_width(prepared);
      // PushWithRuby returns -1 for a COneBlock wider than the text layer and
      // leaves the caller at that source position.  It is not a script error.
      if (width > image_width) break;
      // CTextLayer::Push permits a prohibit-head COneBlock to hang beyond the
      // right edge when CProperty::hung is enabled, but only while the current
      // line itself has not already crossed that edge.  This is the native
      // `(flags & 1) && hung && line_width <= layer_width` branch; the block
      // after a hanging punctuation mark therefore wraps normally.
      const bool hang_prohibit_head =
          style.hung && (prepared.flags & 1u) != 0 &&
          message->cursor_x <= image_width;
      if (message->cursor_x > 0 &&
          message->cursor_x + width > image_width &&
          !hang_prohibit_head) {
        std::vector<PlacedBlock> moved;
        while (message->line_block_count > 1 && !current_line.empty() &&
               (placed_flags(current_line.back()) & 2u) != 0) {
          const PlacedBlock placed = current_line.back();
          current_line.pop_back();
          message->cursor_x -= placed_width(placed);
          message->line_character_count -= placed_characters(placed);
          --message->line_block_count;
          moved.push_back(placed);
        }
        for (const PlacedBlock& placed : current_line) {
          set_line_active(placed, false);
        }
        finalize_line();
        linefeed(false);
        current_line.clear();
        for (auto iterator = moved.rbegin(); iterator != moved.rend();
             ++iterator) {
          move_placed(&*iterator, message->cursor_x, message->cursor_y);
          current_line.push_back(*iterator);
          if (iterator->block_id != 0) {
            message->current_line_block_ids.push_back(iterator->block_id);
          }
          message->cursor_x += placed_width(*iterator);
          message->line_character_count += placed_characters(*iterator);
          ++message->line_block_count;
        }
      }

      // CTextLayer::Push compares the next block's actual bottom against the
      // authored layer height. Negative `spacebottom` shortens the distance
      // to the next baseline, but never shortens the block for this test.
      if (message->cursor_y + block_bottom > style.height) break;

      const size_t output_index = output->size();
      output->push_back(place(prepared, message->cursor_x,
                              message->cursor_y));
      current_line.push_back(
          PlacedBlock{0, output_index, message->cursor_x,
                      message->cursor_y});
      message->cursor_x += width;
      message->line_character_count += prepared.character_count;
      message->logical_character_count += prepared.character_count;
      ++message->line_block_count;
      message->current_width =
          std::max(message->current_width, message->cursor_x);
      message->current_height = std::max(
          message->current_height, message->cursor_y + block_bottom);

      if ((prepared.flags & 4u) != 0) {
        const uint32_t range_position = message->indent_logical_range
                                            ? message->logical_character_count
                                            : message->line_character_count;
        if ((message->active_indent_closers.empty() ||
             message->indent_nest) &&
            (message->indent_range == 0 ||
             range_position <=
                 static_cast<uint32_t>(message->indent_range))) {
          message->active_indent_closers.push_back(
              message->indent_pairs.at(prepared.first));
          message->active_indent_offsets.push_back(message->cursor_x);
        }
      } else if ((prepared.flags & 8u) != 0 &&
                 !message->active_indent_closers.empty()) {
        message->active_indent_closers.pop_back();
        message->active_indent_offsets.pop_back();
      }
    }
    finalize_line();
    return true;
  }

 private:
  struct CachedGlyph {
    std::string face;
    std::array<uint32_t, 7> properties{};
    std::shared_ptr<RgbaImage> image;
  };

  struct FaceRecord {
    std::vector<uint8_t> bytes;
    FT_Face face = nullptr;
  };

  std::shared_ptr<RgbaImage> CachedSurface(
      const TextStyle& style, uint32_t pixel_size,
      uint32_t codepoint) const {
    if (codepoint > 0xffffu || style.underline || style.strikeout)
      return nullptr;
    const std::string requested = ArtemisTextRenderer::Lower(style.face);
    const CachedGlyph* best = nullptr;
    int best_score = std::numeric_limits<int>::min();
    for (const auto& glyph : cached_glyphs_) {
      if (glyph.properties[0] != pixel_size ||
          glyph.properties[1] != style.shadow ||
          glyph.properties[2] != style.outline ||
          (glyph.properties[6] & 0xffffu) != codepoint) {
        continue;
      }
      const std::string cached_face =
          ArtemisTextRenderer::Lower(glyph.face);
      if (!requested.empty() && !cached_face.empty() &&
          requested != cached_face) {
        continue;
      }
      // Font-cache colors use the same native RGB-word convention as
      // CFontProperty. Ignore the unused high byte when selecting an atlas
      // glyph so a restored 0x00RRGGBB style still matches 0xffRRGGBB.
      const uint32_t flags = glyph.properties[6] >> 16u;
      if ((glyph.properties[3] & 0x00ffffffu) !=
              (style.color & 0x00ffffffu) ||
          (glyph.properties[4] & 0x00ffffffu) !=
              (style.shadow_color & 0x00ffffffu) ||
          (glyph.properties[5] & 0x00ffffffu) !=
              (style.outline_color & 0x00ffffffu) ||
          (flags & 1u) != static_cast<uint32_t>(style.bold) ||
          ((flags >> 1u) & 1u) != static_cast<uint32_t>(style.italic))
        continue;
      const int score = requested == cached_face ? 1 : 0;
      if (score > best_score) {
        best = &glyph;
        best_score = score;
      }
    }
    return best != nullptr ? best->image : nullptr;
  }

  FaceRecord* Face(const std::string& requested, std::string* error) {
    if (library_ == nullptr || vfs_ == nullptr) {
      if (error != nullptr) *error = "FreeType or Artemis VFS is unavailable";
      return nullptr;
    }
    std::vector<std::string> candidates;
    if (!requested.empty()) candidates.push_back(requested);
    candidates.push_back("_data/font/NotoSerifJP-Regular.otf");
    candidates.push_back("_data/font/NotoSerifSC-Regular.otf");
    candidates.push_back("_data/font/mgenplus-2pp-regular.ttf");
    std::string path;
    for (std::string candidate : candidates) {
      std::replace(candidate.begin(), candidate.end(), '\\', '/');
      if (vfs_->Exists(candidate)) {
        path = std::move(candidate);
        break;
      }
    }
    if (path.empty()) {
      if (error != nullptr) *error = "Artemis font was not found: " + requested;
      return nullptr;
    }
    const std::string key = ArtemisTextRenderer::Lower(path);
    const auto cached = faces_.find(key);
    if (cached != faces_.end()) return cached->second.get();
    auto record = std::make_unique<FaceRecord>();
    storage::PfError storage_error;
    if (!vfs_->ReadAll(path, &record->bytes, &storage_error)) {
      if (error != nullptr) *error = storage_error.message;
      return nullptr;
    }
    if (FT_New_Memory_Face(library_, record->bytes.data(),
                           static_cast<FT_Long>(record->bytes.size()), 0,
                           &record->face) != 0) {
      if (error != nullptr) *error = "FreeType could not load: " + path;
      return nullptr;
    }
    FaceRecord* result = record.get();
    faces_[key] = std::move(record);
    return result;
  }

  storage::ArtemisVfs* vfs_ = nullptr;
  FT_Library library_ = nullptr;
  std::unordered_map<std::string, std::unique_ptr<FaceRecord>> faces_;
  std::vector<CachedGlyph> cached_glyphs_;
};

ArtemisTextRenderer::ArtemisTextRenderer(storage::ArtemisVfs* vfs)
    : vfs_(vfs), fonts_(std::make_unique<FontBackend>(vfs)) {}

ArtemisTextRenderer::~ArtemisTextRenderer() = default;

bool ArtemisTextRenderer::RestoreFontCache(
    const std::string& prefix, std::string* error) {
  return fonts_->RestoreCache(prefix, error);
}

std::shared_ptr<RgbaImage> ArtemisTextRenderer::RenderUiText(
    const std::string& text, uint32_t width, uint32_t height, double size,
    uint32_t color, std::string* error) {
  if (width == 0 || height == 0) return nullptr;
  MessageState message;
  message.style = default_style_;
  message.style.left = 0;
  message.style.top = 0;
  message.style.width = width;
  message.style.height = height;
  message.style.size = std::max(1.0, size);
  message.style.color = color;
  message.style.shadow = 0;
  message.style.outline = 0;
  message.style.entire_x_scale = 100;
  message.style.entire_y_scale = 100;
  EnsureSurface(&message, false);
  if (!Print(&message, text, error)) return nullptr;
  return message.surface.image;
}

std::string ArtemisTextRenderer::Lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

const Value* ArtemisTextRenderer::Attribute(const RuntimeTag& tag,
                                            const char* name) {
  const auto found = tag.attributes.find(name);
  return found != tag.attributes.end() ? &found->second : nullptr;
}

std::string ArtemisTextRenderer::StringAttribute(
    const RuntimeTag& tag, const char* name, const std::string& fallback) {
  const Value* value = Attribute(tag, name);
  return value != nullptr ? value->ToString() : fallback;
}

double ArtemisTextRenderer::NumberAttribute(const RuntimeTag& tag,
                                            const char* name,
                                            double fallback) {
  const Value* value = Attribute(tag, name);
  return value != nullptr ? value->ToNumber() : fallback;
}

uint32_t ArtemisTextRenderer::ParseColor(const std::string& source,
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
  // CFontProperty stores RGB in the low 24 bits. Its per-glyph opacity lives
  // in the separate `alpha` field, so the high byte of a serialized native
  // color is not an alpha channel. In particular, native saves commonly
  // restore white as 0x00ffffff; treating that leading zero as transparency
  // makes otherwise valid dialogue glyphs disappear after Load Game.
  return 0xff000000u | (static_cast<uint32_t>(parsed) & 0x00ffffffu);
}

double ArtemisTextRenderer::Ease(double progress, const std::string& source) {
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
  if (easing == "easeout_quad")
    return 1.0 - (1.0 - progress) * (1.0 - progress);
  if (easing == "easeinout_quad")
    return progress < 0.5 ? 2.0 * progress * progress
                          : 1.0 - std::pow(-2.0 * progress + 2.0, 2.0) / 2.0;
  if (easing == "easein_cubic") return progress * progress * progress;
  if (easing == "easeout_cubic")
    return 1.0 - std::pow(1.0 - progress, 3.0);
  if (easing == "easeinout_cubic")
    return progress < 0.5 ? 4.0 * progress * progress * progress
                          : 1.0 - std::pow(-2.0 * progress + 2.0, 3.0) / 2.0;
  if (easing == "easein_quart") return std::pow(progress, 4.0);
  if (easing == "easeout_quart")
    return 1.0 - std::pow(1.0 - progress, 4.0);
  if (easing == "easeinout_quart")
    return progress < 0.5 ? 8.0 * std::pow(progress, 4.0)
                          : 1.0 - std::pow(-2.0 * progress + 2.0, 4.0) / 2.0;
  if (easing == "easein_quint") return std::pow(progress, 5.0);
  if (easing == "easeout_quint")
    return 1.0 - std::pow(1.0 - progress, 5.0);
  if (easing == "easeinout_quint")
    return progress < 0.5 ? 16.0 * std::pow(progress, 5.0)
                          : 1.0 - std::pow(-2.0 * progress + 2.0, 5.0) / 2.0;
  if (easing == "easein_expo")
    return progress == 0.0 ? 0.0 : std::pow(2.0, 10.0 * progress - 10.0);
  if (easing == "easeout_expo")
    return progress == 1.0 ? 1.0 : 1.0 - std::pow(2.0, -10.0 * progress);
  if (easing == "easeinout_expo") {
    if (progress == 0.0 || progress == 1.0) return progress;
    return progress < 0.5
               ? std::pow(2.0, 20.0 * progress - 10.0) / 2.0
               : (2.0 - std::pow(2.0, -20.0 * progress + 10.0)) / 2.0;
  }
  if (easing == "easein_circ")
    return 1.0 - std::sqrt(1.0 - progress * progress);
  if (easing == "easeout_circ")
    return std::sqrt(1.0 - std::pow(progress - 1.0, 2.0));
  if (easing == "easeinout_circ")
    return progress < 0.5
               ? (1.0 - std::sqrt(1.0 - std::pow(2.0 * progress, 2.0))) /
                     2.0
               : (std::sqrt(1.0 -
                            std::pow(-2.0 * progress + 2.0, 2.0)) +
                  1.0) /
                     2.0;
  if (easing == "easein_sine")
    return 1.0 - std::cos(progress * pi / 2.0);
  if (easing == "easeout_sine") return std::sin(progress * pi / 2.0);
  if (easing == "easeinout_sine")
    return -(std::cos(pi * progress) - 1.0) / 2.0;
  constexpr double back = 1.70158005;
  if (easing == "easein_back")
    return (back + 1.0) * progress * progress * progress -
           back * progress * progress;
  if (easing == "easeout_back")
    return 1.0 + (back + 1.0) * std::pow(progress - 1.0, 3.0) +
           back * std::pow(progress - 1.0, 2.0);
  if (easing == "easeinout_back") {
    constexpr double c2 = back * 1.525;
    return progress < 0.5
               ? std::pow(2.0 * progress, 2.0) *
                     ((c2 + 1.0) * 2.0 * progress - c2) /
                     2.0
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
  if (easing == "easeinout_bounce")
    return progress < 0.5
               ? (1.0 - bounce_out(1.0 - 2.0 * progress)) / 2.0
               : (1.0 + bounce_out(2.0 * progress - 1.0)) / 2.0;
  return progress;
}

std::optional<ArtemisTextRenderer::TweenPresetKind>
ArtemisTextRenderer::ParsePresetKind(const std::string& source) {
  const std::string type = Lower(source);
  if (type == "in") return TweenPresetKind::kIn;
  if (type == "out") return TweenPresetKind::kOut;
  if (type == "show") return TweenPresetKind::kShow;
  if (type == "hide") return TweenPresetKind::kHide;
  if (type == "backlog_down_in") return TweenPresetKind::kBacklogDownIn;
  if (type == "backlog_down_out") return TweenPresetKind::kBacklogDownOut;
  if (type == "backlog_up_in") return TweenPresetKind::kBacklogUpIn;
  if (type == "backlog_up_out") return TweenPresetKind::kBacklogUpOut;
  return std::nullopt;
}

double ArtemisTextRenderer::GetProperty(const VisualState& state,
                                        TweenProperty property) {
  switch (property) {
    case TweenProperty::kLeft: return state.left;
    case TweenProperty::kTop: return state.top;
    case TweenProperty::kAlpha: return state.alpha;
    case TweenProperty::kScaleX: return state.scale_x;
    case TweenProperty::kScaleY: return state.scale_y;
    case TweenProperty::kRotate: return state.rotation;
  }
  return 0;
}

void ArtemisTextRenderer::SetProperty(VisualState* state,
                                      TweenProperty property, double value) {
  if (state == nullptr) return;
  switch (property) {
    case TweenProperty::kLeft: state->left = value; break;
    case TweenProperty::kTop: state->top = value; break;
    case TweenProperty::kAlpha: state->alpha = value; break;
    case TweenProperty::kScaleX: state->scale_x = value; break;
    case TweenProperty::kScaleY: state->scale_y = value; break;
    case TweenProperty::kRotate: state->rotation = value; break;
  }
}

bool ArtemisTextRenderer::IsDescendant(const std::string& candidate,
                                       const std::string& parent) {
  return candidate == parent ||
         (candidate.size() > parent.size() &&
          candidate.compare(0, parent.size(), parent) == 0 &&
          candidate[parent.size()] == '.');
}

bool ArtemisTextRenderer::Handles(const std::string& source) const {
  const std::string command = Lower(source);
  return command == "fontdefault" || command == "fontinit" ||
         command == "font" || command == "/font" || command == "chgmsg" ||
         command == "/chgmsg" ||
         command == "__aether_restore_message_state" ||
         command == "print" || command == "rt" ||
         command == "rp" || command == "locate" || command == "scetween" ||
         command == "scein" || command == "sceout" || command == "@" ||
         command == "wait" || command == "stop" || command == "ruby" ||
         command == "/ruby" || command == "voice" ||
         command == "/voice" || command == "backlog" ||
         command == "backloglayer" || command == "writebacklog" ||
         command == "wordparts" ||
         command == "prohibit" || command == "indent" ||
         command == "indentmodify" || command == "linkenable" ||
         command == "linkdisable" || command == "linkreset" ||
         command == "link" || command == "/link";
}

std::string ArtemisTextRenderer::SerializeScriptBlock(const RuntimeTag& tag) {
  std::map<std::string, std::string> ordered;
  for (const auto& attribute : tag.attributes) {
    ordered[attribute.first] = attribute.second.ToString();
  }
  if (Lower(tag.name) == "print" && ordered.find("data") == ordered.end()) {
    std::string data;
    for (const Value& positional : tag.positional) {
      data += positional.ToString();
    }
    ordered.emplace("data", std::move(data));
  }
  std::string result = Lower(tag.name);
  for (const auto& attribute : ordered) {
    std::string escaped;
    escaped.reserve(attribute.second.size());
    for (const char character : attribute.second) {
      if (character == ',') escaped.push_back('\\');
      escaped.push_back(character);
    }
    result += "," + attribute.first + "," + escaped;
  }
  return result;
}

RuntimeTag ArtemisTextRenderer::SaveFontProperty(const TextStyle& style) {
  RuntimeTag tag;
  tag.name = "font";
  const auto number = [&](const char* name, double value) {
    tag.attributes.emplace(name, Value(value));
  };
  const auto integer = [&](const char* name, uint32_t value) {
    tag.attributes.emplace(name, Value(static_cast<int64_t>(value)));
  };
  const auto color = [&](const char* name, uint32_t value) {
    std::ostringstream output;
    output << "0x" << std::uppercase << std::hex << value;
    tag.attributes.emplace(name, Value(output.str()));
  };
  number("left", style.left);
  number("top", style.top);
  number("width", style.width);
  number("height", style.height);
  number("entirealpha", style.entire_alpha);
  number("entireanchorx", style.entire_anchor_x);
  number("entireanchory", style.entire_anchor_y);
  number("entirerotate", style.entire_rotate);
  number("alpha", style.alpha);
  number("rotate", style.rotate);
  number("size", style.size);
  integer("shadow", style.shadow);
  integer("outline", style.outline);
  integer("rubysize", style.ruby_size);
  integer("rubyshadow", style.ruby_shadow);
  integer("rubyoutline", style.ruby_outline);
  number("spacetop", style.space_top);
  number("spacemiddle", style.space_middle);
  number("spacebottom", style.space_bottom);
  number("kerning", style.kerning);
  number("rubykerning", style.ruby_kerning);
  tag.attributes.emplace("overflow",
                         Value(static_cast<int64_t>(style.overflow)));
  number("entirexscale", style.entire_x_scale);
  number("entireyscale", style.entire_y_scale);
  number("xscale", style.x_scale);
  number("yscale", style.y_scale);
  color("color", style.color);
  color("shadowcolor", style.shadow_color);
  color("outlinecolor", style.outline_color);
  tag.attributes.emplace("face", Value(style.face));
  tag.attributes.emplace("rubyface", Value(style.ruby_face));
  tag.attributes.emplace("anchorcenter", Value(style.anchor_center));
  tag.attributes.emplace("visible", Value(style.visible));
  tag.attributes.emplace("vertical", Value(style.vertical));
  tag.attributes.emplace("hung", Value(style.hung));
  tag.attributes.emplace("layermode", Value(style.layer_mode));
  tag.attributes.emplace("align", Value(style.align));
  std::string decorations;
  const auto append = [&](const char* value, bool enabled) {
    if (!enabled) return;
    if (!decorations.empty()) decorations.push_back(',');
    decorations += value;
  };
  append("bold", style.bold);
  append("italic", style.italic);
  append("underline", style.underline);
  append("strikeout", style.strikeout);
  tag.attributes.emplace("style", Value(std::move(decorations)));
  return tag;
}

RuntimeTag ArtemisTextRenderer::SaveTweenInfo(const TweenInfo& tween,
                                              const char* type) {
  RuntimeTag tag;
  tag.name = "scetween";
  tag.attributes.emplace("mode", Value("add"));
  tag.attributes.emplace("type", Value(type == nullptr ? "" : type));
  std::string parameter = tween.entire ? "entire" : "";
  switch (tween.property) {
    case TweenProperty::kLeft: parameter += "left"; break;
    case TweenProperty::kTop: parameter += "top"; break;
    case TweenProperty::kAlpha: parameter += "alpha"; break;
    case TweenProperty::kScaleX: parameter += "xscale"; break;
    case TweenProperty::kScaleY: parameter += "yscale"; break;
    case TweenProperty::kRotate: parameter += "rotate"; break;
  }
  tag.attributes.emplace("param", Value(std::move(parameter)));
  double difference = tween.difference;
  if (tween.property == TweenProperty::kAlpha) {
    difference *= 255.0;
  } else if (tween.property == TweenProperty::kScaleX ||
             tween.property == TweenProperty::kScaleY) {
    difference *= 100.0;
  }
  tag.attributes.emplace("diff", Value(difference));
  tag.attributes.emplace(
      "time", Value(static_cast<int64_t>(tween.duration_ms)));
  tag.attributes.emplace(
      "delay", Value(static_cast<int64_t>(tween.delay_ms)));
  tag.attributes.emplace("randomdelay", Value(tween.random_delay));
  tag.attributes.emplace("ease", Value(tween.easing));
  return tag;
}

bool ArtemisTextRenderer::LoadTweenInfo(const RuntimeTag& tag,
                                        TweenInfo* output) {
  if (output == nullptr) return false;
  std::string parameter = Lower(StringAttribute(tag, "param"));
  TweenInfo info;
  if (parameter.rfind("entire", 0) == 0) {
    info.entire = true;
    parameter.erase(0, 6);
  }
  if (parameter == "left") info.property = TweenProperty::kLeft;
  else if (parameter == "top") info.property = TweenProperty::kTop;
  else if (parameter == "alpha") info.property = TweenProperty::kAlpha;
  else if (parameter == "xscale") info.property = TweenProperty::kScaleX;
  else if (parameter == "yscale") info.property = TweenProperty::kScaleY;
  else if (parameter == "rotate") info.property = TweenProperty::kRotate;
  else return false;
  info.easing = StringAttribute(tag, "ease");
  info.difference = NumberAttribute(tag, "diff");
  if (info.property == TweenProperty::kAlpha) {
    info.difference /= 255.0;
  } else if (info.property == TweenProperty::kScaleX ||
             info.property == TweenProperty::kScaleY) {
    info.difference /= 100.0;
  }
  const double duration = Attribute(tag, "time") != nullptr
                              ? NumberAttribute(tag, "time")
                              : NumberAttribute(tag, "msec");
  info.duration_ms = static_cast<uint64_t>(std::max(0.0, duration));
  info.delay_ms = static_cast<uint64_t>(
      std::max(0.0, NumberAttribute(tag, "delay")));
  info.random_delay = Attribute(tag, "randomdelay") != nullptr &&
                      Attribute(tag, "randomdelay")->ToBoolean();
  const std::string type = Lower(StringAttribute(tag, "type"));
  info.outgoing = type == "out" || type == "hide" ||
                  type == "backlog_down_out" ||
                  type == "backlog_up_out";
  *output = std::move(info);
  return true;
}

std::string ArtemisTextRenderer::SerializeFontProperty(
    const TextStyle& style) {
  const auto number = [](double value) {
    std::ostringstream output;
    // The standard/v2 engines store these fields as float and serialize them
    // through boost::lexical_cast. Converting to float here avoids exposing
    // precision that cannot exist in CFontProperty.
    output << std::setprecision(std::numeric_limits<float>::max_digits10)
           << static_cast<float>(value);
    return output.str();
  };
  const auto color = [](uint32_t value) {
    std::ostringstream output;
    output << "0x" << std::uppercase << std::hex << value;
    return output.str();
  };
  const auto boolean = [](bool value) { return value ? "1" : "0"; };
  // libartemis.so and libartemis-compatible-v2.so emit the same complete
  // CFontProperty command in this order. The old compatible library folds
  // shadow/outline into style instead; the target game has no compatibility
  // marker and therefore uses the standard form.
  std::string result = "font";
  result += ",left," + number(style.left);
  result += ",top," + number(style.top);
  result += ",width," + number(style.width);
  result += ",height," + number(style.height);
  result += ",entirealpha," + number(style.entire_alpha);
  result += ",entireanchorx," + number(style.entire_anchor_x);
  result += ",entireanchory," + number(style.entire_anchor_y);
  result += ",entirerotate," + number(style.entire_rotate);
  result += ",alpha," + number(style.alpha);
  result += ",rotate," + number(style.rotate);
  result += ",size," + number(style.size);
  result += ",shadow," + std::to_string(style.shadow);
  result += ",outline," + std::to_string(style.outline);
  result += ",rubysize," + std::to_string(style.ruby_size);
  result += ",rubyshadow," + std::to_string(style.ruby_shadow);
  result += ",rubyoutline," + std::to_string(style.ruby_outline);
  result += ",spacetop," + number(style.space_top);
  result += ",spacemiddle," + number(style.space_middle);
  result += ",spacebottom," + number(style.space_bottom);
  result += ",kerning," + number(style.kerning);
  result += ",rubykerning," + number(style.ruby_kerning);
  result += ",overflow," + std::to_string(style.overflow);
  result += ",entirexscale," + number(style.entire_x_scale);
  result += ",entireyscale," + number(style.entire_y_scale);
  result += ",xscale," + number(style.x_scale);
  result += ",yscale," + number(style.y_scale);
  result += ",color," + color(style.color);
  result += ",shadowcolor," + color(style.shadow_color);
  result += ",outlinecolor," + color(style.outline_color);
  result += ",face," + style.face;
  result += ",rubyface," + style.ruby_face;
  result += ",anchorcenter," + std::string(boolean(style.anchor_center));
  result += ",visible," + std::string(boolean(style.visible));
  result += ",vertical," + std::string(boolean(style.vertical));
  result += ",hung," + std::string(boolean(style.hung));
  if (style.layer_mode == "normal" || style.layer_mode == "add" ||
      style.layer_mode == "multiply" || style.layer_mode == "screen") {
    result += ",layermode," + style.layer_mode;
  }
  if (style.align == "left" || style.align == "center" ||
      style.align == "right" || style.align == "equalize") {
    result += ",align," + style.align;
  }
  result += ",style,";
  bool has_style = false;
  const auto append_style = [&](const char* name, bool enabled) {
    if (!enabled) return;
    if (has_style) result += "\\,";
    result += name;
    has_style = true;
  };
  append_style("bold", style.bold);
  append_style("italic", style.italic);
  append_style("underline", style.underline);
  append_style("strikeout", style.strikeout);
  return result;
}

std::vector<ArtemisTextRenderer::TextStyle>
ArtemisTextRenderer::ActiveFontProperties(const MessageState& message) {
  std::vector<TextStyle> result = message.font_stack;
  result.push_back(message.style);
  return result;
}

void ArtemisTextRenderer::RecordScriptBlock(MessageState* message,
                                             const RuntimeTag& tag) {
  if (message == nullptr) return;
  RuntimeTag recorded = tag;
  if (Lower(recorded.name) == "print" &&
      recorded.attributes.find("data") == recorded.attributes.end()) {
    // Native CommandPrint reads parameter["data"] before retaining the same
    // CScriptBlock. std::map::operator[] consequently leaves an empty data
    // entry even for a deliberately suppressed multilingual print. Preserve
    // that side effect: scenarioRePrint feeds get_message_tags back through
    // tagFilters.print, which requires data to be a string for a plain block.
    std::string data;
    for (const Value& positional : recorded.positional) {
      data += positional.ToString();
    }
    recorded.attributes.emplace("data", Value(std::move(data)));
  }
  message->script_blocks.push_back(std::move(recorded));
}

void ArtemisTextRenderer::AddBacklogPage(
    const MessageState& message, const VariableStore* variables) {
  const bool has_print = std::any_of(
      message.script_blocks.begin(), message.script_blocks.end(),
      [](const RuntimeTag& tag) { return Lower(tag.name) == "print"; });
  if (!has_print) return;
  // CBackLog::Add drops the oldest page when the pre-insert size is greater
  // than 100, leaving a maximum of 101 completed pages.
  if (backlog_.size() > 100u) backlog_.pop_front();
  BacklogPage page;
  page.font_properties = ActiveFontProperties(message);
  page.presets = message.presets;
  // CBackLog::Add stores the four raw float coordinates of the text-layer
  // drawing envelope in CPage fields 0..3. A message surface uses the same
  // local rectangle before its whole-layer transform is applied.
  page.left = static_cast<float>(message.style.left);
  page.top = static_cast<float>(message.style.top);
  page.right =
      static_cast<float>(message.style.left + message.style.width);
  page.bottom =
      static_cast<float>(message.style.top + message.style.height);
  page.height = message.current_height;
  if (variables != nullptr) {
    page.annotation = variables->Get("s.backlog.annotation").ToString();
  }
  if (backlog_include_font_) {
    page.script_blocks = message.script_blocks;
  } else {
    for (const RuntimeTag& tag : message.script_blocks) {
      const std::string command = Lower(tag.name);
      if (command != "fontinit" && command != "font" &&
          command != "/font") {
        page.script_blocks.push_back(tag);
      }
    }
  }
  backlog_.push_back(std::move(page));
}

void ArtemisTextRenderer::CaptureNativeBacklog(
    ArtemisStateSnapshot* snapshot) const {
  if (snapshot == nullptr) return;
  snapshot->native_backlog_present = true;
  snapshot->native_backlog_pages.clear();
  for (auto& tweens : snapshot->native_backlog_tweens) tweens.clear();
  snapshot->native_backlog_pages.reserve(backlog_.size());
  for (const BacklogPage& page : backlog_) {
    ArtemisSavedBacklogPage saved;
    saved.left = page.left;
    saved.top = page.top;
    saved.right = page.right;
    saved.bottom = page.bottom;
    saved.annotation = page.annotation;
    saved.script_blocks = page.script_blocks;
    saved.font_properties.reserve(page.font_properties.size());
    for (const TextStyle& style : page.font_properties) {
      saved.font_properties.push_back(SaveFontProperty(style));
    }
    snapshot->native_backlog_pages.push_back(std::move(saved));
  }

  const std::array<TweenPresetKind, 4> kinds = {
      TweenPresetKind::kBacklogDownIn,
      TweenPresetKind::kBacklogDownOut,
      TweenPresetKind::kBacklogUpIn,
      TweenPresetKind::kBacklogUpOut};
  static constexpr std::array<const char*, 4> kTypes = {
      "backlog_down_in", "backlog_down_out", "backlog_up_in",
      "backlog_up_out"};
  const MessageState* source = nullptr;
  if (const auto bound = messages_.find(backlog_layer_id_);
      bound != messages_.end()) {
    source = &bound->second;
  }
  for (size_t index = 0; index < kinds.size(); ++index) {
    const std::vector<TweenInfo>* values = nullptr;
    if (source != nullptr) {
      values = &source->presets[static_cast<size_t>(kinds[index])];
    } else if (!backlog_.empty()) {
      values = &backlog_.back().presets[static_cast<size_t>(kinds[index])];
    }
    if (values == nullptr) continue;
    auto& saved = snapshot->native_backlog_tweens[index];
    saved.reserve(values->size());
    for (const TweenInfo& tween : *values) {
      saved.push_back(SaveTweenInfo(tween, kTypes[index]));
    }
  }
}

bool ArtemisTextRenderer::RestoreNativeBacklog(
    const ArtemisStateSnapshot& snapshot, std::string* error) {
  if (!snapshot.native_backlog_present) return true;
  if (snapshot.native_backlog_pages.size() > 101u) {
    if (error != nullptr) {
      *error = "native Artemis backlog contains too many pages";
    }
    return false;
  }
  std::array<std::vector<TweenInfo>, 4> shared_tweens;
  for (size_t index = 0; index < shared_tweens.size(); ++index) {
    for (const RuntimeTag& tag : snapshot.native_backlog_tweens[index]) {
      TweenInfo tween;
      if (!LoadTweenInfo(tag, &tween)) {
        if (error != nullptr) {
          *error = "native Artemis backlog tween is malformed";
        }
        return false;
      }
      shared_tweens[index].push_back(std::move(tween));
    }
  }

  std::deque<BacklogPage> restored;
  for (const ArtemisSavedBacklogPage& saved :
       snapshot.native_backlog_pages) {
    BacklogPage page;
    page.left = saved.left;
    page.top = saved.top;
    page.right = saved.right;
    page.bottom = saved.bottom;
    page.height = std::max<double>(0, saved.bottom - saved.top);
    page.annotation = saved.annotation;
    page.script_blocks = saved.script_blocks;
    page.font_properties.reserve(saved.font_properties.size());
    TextStyle style = default_style_;
    for (const RuntimeTag& property : saved.font_properties) {
      ApplyStyle(&style, property);
      page.font_properties.push_back(style);
    }
    if (page.font_properties.empty()) {
      page.font_properties.push_back(default_style_);
    }
    const std::array<TweenPresetKind, 4> kinds = {
        TweenPresetKind::kBacklogDownIn,
        TweenPresetKind::kBacklogDownOut,
        TweenPresetKind::kBacklogUpIn,
        TweenPresetKind::kBacklogUpOut};
    for (size_t index = 0; index < kinds.size(); ++index) {
      page.presets[static_cast<size_t>(kinds[index])] =
          shared_tweens[index];
    }
    restored.push_back(std::move(page));
  }
  backlog_ = std::move(restored);
  return true;
}

bool ArtemisTextRenderer::BuildBacklogLayer(size_t page,
                                            std::string* changed_id,
                                            std::string* error) {
  if (page >= backlog_.size() || backlog_layer_id_.empty()) return true;
  const std::string previous_message = current_message_;
  const std::vector<std::string> previous_stack = message_stack_;
  const std::string page_id =
      backlog_layer_id_ + ".__artemis_backlog_page_" +
      std::to_string(page);
  messages_.erase(page_id);
  current_message_ = page_id;
  MessageState& message = CurrentMessage();
  // CBackLog::Enter installs every generated page under the bound backlog
  // layer even though it restores the scenario's current message pointer
  // after construction.
  message.layered = true;
  const BacklogPage& entry = backlog_[page];
  message.presets = entry.presets;
  if (const auto bound = messages_.find(backlog_layer_id_);
      bound != messages_.end()) {
    // CBackLog::Enter copies the four backlog tween vectors from the bound
    // CLinkableTextLayer. Pages are freshly constructed text layers, so they
    // would otherwise lose the presets authored on that layer.
    for (TweenPresetKind kind : {
             TweenPresetKind::kBacklogDownIn,
             TweenPresetKind::kBacklogDownOut,
             TweenPresetKind::kBacklogUpIn,
             TweenPresetKind::kBacklogUpOut}) {
      message.presets[static_cast<size_t>(kind)] =
          bound->second.presets[static_cast<size_t>(kind)];
    }
  }
  if (!entry.font_properties.empty()) {
    message.style = entry.font_properties.back();
    message.font_stack.assign(entry.font_properties.begin(),
                              entry.font_properties.end() - 1);
    EnsureSurface(&message, true);
  }
  int excluded_font_depth = 0;
  bool voice_link_open = false;
  for (const RuntimeTag& block : entry.script_blocks) {
    const std::string command = Lower(block.name);
    if (command == "chgmsg" || command == "/chgmsg" || command == "rp" ||
        command == "backlog" || command == "backloglayer" ||
        command == "writebacklog") {
      continue;
    }
    if (command == "font" && Attribute(block, "exclude_backlog") != nullptr &&
        Attribute(block, "exclude_backlog")->ToString() != "0") {
      ++excluded_font_depth;
      continue;
    }
    if (excluded_font_depth > 0) {
      if (command == "font") ++excluded_font_depth;
      if (command == "/font") --excluded_font_depth;
      continue;
    }
    if (command == "rt" && Attribute(block, "omitblankline") != nullptr &&
        Attribute(block, "omitblankline")->ToString() != "0" &&
        message.line_character_count == 0) {
      continue;
    }
    if (command == "voice") {
      RuntimeTag link;
      link.name = "link";
      link.attributes = block.attributes;
      link.attributes["handler"] = Value("seplay");
      link.attributes.erase("type");
      std::string ignored;
      if (!Execute(link, nullptr, &ignored, error)) {
        current_message_ = previous_message;
        message_stack_ = previous_stack;
        return false;
      }
      voice_link_open = true;
      continue;
    }
    if (command == "/voice") {
      if (!voice_link_open) continue;
      RuntimeTag close;
      close.name = "/link";
      std::string ignored;
      if (!Execute(close, nullptr, &ignored, error)) {
        current_message_ = previous_message;
        message_stack_ = previous_stack;
        return false;
      }
      voice_link_open = false;
      continue;
    }
    std::string ignored;
    if (!Execute(block, nullptr, &ignored, error)) {
      current_message_ = previous_message;
      message_stack_ = previous_stack;
      return false;
    }
  }
  if (voice_link_open) message.active_link_id = 0;
  if (backlog_incoming_preset_.has_value() &&
      static_cast<int64_t>(page) == backlog_current_page_) {
    std::vector<uint64_t> glyph_ids;
    std::vector<uint64_t> block_ids;
    glyph_ids.reserve(message.glyphs.size());
    block_ids.reserve(message.blocks.size());
    for (const GlyphState& glyph : message.glyphs) {
      glyph_ids.push_back(glyph.id);
    }
    for (const BlockState& block : message.blocks) {
      block_ids.push_back(block.id);
    }
    ApplyPreset(&message, *backlog_incoming_preset_, glyph_ids, block_ids);
    RebuildSurface(&message);
  }
  message.surface.top += entry.offset - backlog_scroll_top_;
  current_message_ = previous_message;
  message_stack_ = previous_stack;
  if (changed_id != nullptr) *changed_id = backlog_layer_id_;
  return true;
}

bool ArtemisTextRenderer::BuildBacklogViewport(std::string* changed_id,
                                               std::string* error) {
  if (!backlog_bound_ || backlog_layer_id_.empty() || backlog_.empty()) {
    return true;
  }
  if (backlog_view_height_ <= 0) {
    const auto bound = messages_.find(backlog_layer_id_);
    if (bound != messages_.end()) {
      backlog_view_height_ = bound->second.style.height;
    } else if (!backlog_.back().font_properties.empty()) {
      backlog_view_height_ =
          backlog_.back().font_properties.back().height;
    } else {
      backlog_view_height_ = default_style_.height;
    }
  }
  backlog_view_height_ = std::max(1.0, backlog_view_height_);

  double offset = backlog_margin_top_;
  for (BacklogPage& entry : backlog_) {
    entry.offset = offset;
    offset += std::max(1.0, entry.height + 1.0) +
              backlog_margin_middle_;
  }
  const double content_bottom = offset + backlog_margin_bottom_;
  // CBackLog stores the signed lower SetTop bound at +892. It is negative
  // when content is taller than the bound viewport and is returned verbatim
  // by CommandBackloglayer/get_scroll_max.
  backlog_scroll_max_ = backlog_view_height_ - content_bottom;
  const double maximum_scroll = std::max(0.0, -backlog_scroll_max_);
  backlog_scroll_top_ =
      std::clamp(backlog_scroll_top_, 0.0, maximum_scroll);

  const std::string page_prefix =
      backlog_layer_id_ + ".__artemis_backlog_page_";
  for (auto iterator = messages_.begin(); iterator != messages_.end();) {
    if (iterator->first.rfind(page_prefix, 0) == 0) {
      iterator = messages_.erase(iterator);
    } else {
      ++iterator;
    }
  }

  backlog_displayed_page_min_ = -1;
  backlog_displayed_page_max_ = -1;
  const double view_top = backlog_scroll_top_;
  const double view_bottom = view_top + backlog_view_height_;
  for (size_t page = 0; page < backlog_.size(); ++page) {
    const BacklogPage& entry = backlog_[page];
    const double page_bottom =
        entry.offset + std::max(1.0, entry.height + 1.0);
    if (page_bottom < view_top || entry.offset > view_bottom) continue;
    if (backlog_displayed_page_min_ < 0) {
      backlog_displayed_page_min_ = static_cast<int64_t>(page);
    }
    backlog_displayed_page_max_ = static_cast<int64_t>(page);
    if (!BuildBacklogLayer(page, changed_id, error)) return false;
  }
  if (changed_id != nullptr) *changed_id = backlog_layer_id_;
  return true;
}

bool ArtemisTextRenderer::NavigateBacklog(bool toward_older,
                                          std::string* changed_id,
                                          std::string* error) {
  if (changed_id != nullptr) changed_id->clear();
  if (error != nullptr) error->clear();
  if (!backlog_bound_ || backlog_.empty()) return true;
  if (backlog_current_page_ < 0 ||
      static_cast<size_t>(backlog_current_page_) >= backlog_.size()) {
    backlog_current_page_ = static_cast<int64_t>(backlog_.size() - 1u);
  }
  const int64_t previous_page = backlog_current_page_;
  if (toward_older) {
    if (backlog_current_page_ == 0) return true;
    --backlog_current_page_;
  } else {
    if (static_cast<size_t>(backlog_current_page_ + 1) >= backlog_.size()) {
      return true;
    }
    ++backlog_current_page_;
  }

  const TweenPresetKind outgoing_kind =
      toward_older ? TweenPresetKind::kBacklogDownOut
                   : TweenPresetKind::kBacklogUpOut;
  const TweenPresetKind incoming_kind =
      toward_older ? TweenPresetKind::kBacklogDownIn
                   : TweenPresetKind::kBacklogUpIn;
  const std::string previous_id =
      backlog_layer_id_ + ".__artemis_backlog_page_" +
      std::to_string(previous_page);
  if (const auto previous = messages_.find(previous_id);
      previous != messages_.end() &&
      !previous->second
           .presets[static_cast<size_t>(outgoing_kind)]
           .empty()) {
    MessageState outgoing = previous->second;
    if (outgoing.surface.image != nullptr) {
      outgoing.surface.image =
          std::make_shared<RgbaImage>(*outgoing.surface.image);
    }
    const std::string transition_id =
        backlog_layer_id_ + ".__artemis_backlog_transition_" +
        std::to_string(next_backlog_transition_id_++);
    outgoing.surface.id = transition_id;
    std::vector<uint64_t> glyph_ids;
    std::vector<uint64_t> block_ids;
    glyph_ids.reserve(outgoing.glyphs.size());
    block_ids.reserve(outgoing.blocks.size());
    for (GlyphState& glyph : outgoing.glyphs) {
      glyph.retiring = true;
      glyph_ids.push_back(glyph.id);
    }
    for (BlockState& block : outgoing.blocks) {
      block.retiring = true;
      block_ids.push_back(block.id);
    }
    ApplyPreset(&outgoing, outgoing_kind, glyph_ids, block_ids);
    if (!outgoing.tweens.empty()) {
      backlog_transition_messages_.insert(transition_id);
      messages_.insert_or_assign(transition_id, std::move(outgoing));
    }
  }
  const double maximum_scroll = std::max(0.0, -backlog_scroll_max_);
  backlog_scroll_top_ = std::clamp(
      backlog_[static_cast<size_t>(backlog_current_page_)].offset,
      0.0, maximum_scroll);
  backlog_incoming_preset_ = incoming_kind;
  const bool result = BuildBacklogViewport(changed_id, error);
  backlog_incoming_preset_.reset();
  return result;
}

bool ArtemisTextRenderer::QuerySystemVariable(const RuntimeTag& tag,
                                              VariableStore* variables) {
  if (variables == nullptr) return false;
  const std::string system = Lower(StringAttribute(tag, "system"));
  const std::string name = StringAttribute(tag, "name");
  const bool local = (Attribute(tag, "local") != nullptr &&
                      Attribute(tag, "local")->ToBoolean()) ||
                     (Attribute(tag, "writelocal") != nullptr &&
                      Attribute(tag, "writelocal")->ToBoolean());
  const auto set = [&](const std::string& variable, Value value) {
    variables->Set(variable, std::move(value), local);
  };
  if (system == "get_message_layer_width" ||
      system == "get_message_layer_height" ||
      system == "get_message_layer_line_width" ||
      system == "get_message_layer_indent_nest") {
    const MessageState& message = CurrentMessage();
    double value = message.current_width;
    if (system == "get_message_layer_height") value = message.current_height;
    if (system == "get_message_layer_line_width") value = message.cursor_x;
    if (system == "get_message_layer_indent_nest") {
      value = static_cast<double>(message.active_indent_closers.size());
    }
    set(name, Value(static_cast<int64_t>(value)));
    return true;
  }
  if (system == "get_message_size") {
    size_t count = 0;
    for (const auto& item : messages_) {
      if (!item.second.script_blocks.empty()) ++count;
    }
    set(name, Value(static_cast<int64_t>(count)));
    return true;
  }
  if (system == "get_message_tags") {
    const auto found = messages_.find(StringAttribute(tag, "id"));
    if (found == messages_.end()) return true;
    size_t index = 0;
    if (Attribute(tag, "allfont") != nullptr &&
        Attribute(tag, "allfont")->ToBoolean()) {
      for (const TextStyle& style : ActiveFontProperties(found->second)) {
        set(name + "." + std::to_string(index++),
            Value(SerializeFontProperty(style)));
      }
    }
    for (const RuntimeTag& block : found->second.script_blocks) {
      set(name + "." + std::to_string(index++),
          Value(SerializeScriptBlock(block)));
    }
    set(name + ".size", Value(static_cast<int64_t>(index)));
    return true;
  }
  if (system == "get_backlog_size") {
    set(name, Value(static_cast<int64_t>(backlog_.size())));
    return true;
  }
  if (system == "get_backlog_tags") {
    const int64_t page = static_cast<int64_t>(NumberAttribute(tag, "page"));
    if (page < 0 || static_cast<size_t>(page) >= backlog_.size()) return true;
    const BacklogPage& entry = backlog_[static_cast<size_t>(page)];
    size_t index = 0;
    if (Attribute(tag, "allfont") != nullptr &&
        Attribute(tag, "allfont")->ToBoolean()) {
      for (const TextStyle& style : entry.font_properties) {
        set(name + "." + std::to_string(index++),
            Value(SerializeFontProperty(style)));
      }
    }
    for (const RuntimeTag& block : entry.script_blocks) {
      set(name + "." + std::to_string(index++),
          Value(SerializeScriptBlock(block)));
    }
    set(name + ".size", Value(static_cast<int64_t>(index)));
    return true;
  }
  return false;
}

ArtemisTextRenderer::MessageState& ArtemisTextRenderer::GetMessage(
    const std::string& requested) {
  const std::string id = requested.empty() ? "message" : requested;
  auto [iterator, inserted] = messages_.try_emplace(id);
  if (inserted) {
    iterator->second.surface.id = id;
    iterator->second.style = default_style_;
    EnsureSurface(&iterator->second, false);
  }
  return iterator->second;
}

ArtemisTextRenderer::MessageState& ArtemisTextRenderer::CurrentMessage() {
  return GetMessage(current_message_);
}

void ArtemisTextRenderer::ApplyStyle(TextStyle* style,
                                     const RuntimeTag& tag) {
  if (style == nullptr) return;
  const auto unsigned_attribute = [&](const char* name, uint32_t fallback) {
    if (Attribute(tag, name) == nullptr) return fallback;
    return static_cast<uint32_t>(std::clamp<double>(
        std::lround(NumberAttribute(tag, name)), 0,
        std::numeric_limits<uint32_t>::max()));
  };
  if (Attribute(tag, "face") != nullptr)
    style->face = StringAttribute(tag, "face");
  if (Attribute(tag, "rubyface") != nullptr)
    style->ruby_face = StringAttribute(tag, "rubyface");
  if (Attribute(tag, "left") != nullptr)
    style->left = NumberAttribute(tag, "left");
  if (Attribute(tag, "top") != nullptr)
    style->top = NumberAttribute(tag, "top");
  if (Attribute(tag, "width") != nullptr)
    style->width = NumberAttribute(tag, "width");
  if (Attribute(tag, "height") != nullptr)
    style->height = NumberAttribute(tag, "height");
  if (Attribute(tag, "entirealpha") != nullptr)
    style->entire_alpha = NumberAttribute(tag, "entirealpha");
  if (Attribute(tag, "entireanchorx") != nullptr)
    style->entire_anchor_x = NumberAttribute(tag, "entireanchorx");
  if (Attribute(tag, "entireanchory") != nullptr)
    style->entire_anchor_y = NumberAttribute(tag, "entireanchory");
  if (Attribute(tag, "entirerotate") != nullptr)
    style->entire_rotate = NumberAttribute(tag, "entirerotate");
  if (Attribute(tag, "alpha") != nullptr)
    style->alpha = NumberAttribute(tag, "alpha");
  if (Attribute(tag, "rotate") != nullptr)
    style->rotate = NumberAttribute(tag, "rotate");
  if (Attribute(tag, "size") != nullptr)
    style->size = NumberAttribute(tag, "size");
  style->shadow = unsigned_attribute("shadow", style->shadow);
  style->outline = unsigned_attribute("outline", style->outline);
  style->ruby_size = unsigned_attribute("rubysize", style->ruby_size);
  style->ruby_shadow =
      unsigned_attribute("rubyshadow", style->ruby_shadow);
  style->ruby_outline =
      unsigned_attribute("rubyoutline", style->ruby_outline);
  if (Attribute(tag, "entirexscale") != nullptr)
    style->entire_x_scale = NumberAttribute(tag, "entirexscale", 100);
  if (Attribute(tag, "entireyscale") != nullptr)
    style->entire_y_scale = NumberAttribute(tag, "entireyscale", 100);
  if (Attribute(tag, "xscale") != nullptr)
    style->x_scale = NumberAttribute(tag, "xscale", 100);
  if (Attribute(tag, "yscale") != nullptr)
    style->y_scale = NumberAttribute(tag, "yscale", 100);
  if (Attribute(tag, "spacetop") != nullptr)
    style->space_top = NumberAttribute(tag, "spacetop");
  if (Attribute(tag, "spacemiddle") != nullptr)
    style->space_middle = NumberAttribute(tag, "spacemiddle");
  if (Attribute(tag, "spacebottom") != nullptr)
    style->space_bottom = NumberAttribute(tag, "spacebottom");
  if (Attribute(tag, "kerning") != nullptr)
    style->kerning = NumberAttribute(tag, "kerning");
  if (Attribute(tag, "rubykerning") != nullptr)
    style->ruby_kerning = NumberAttribute(tag, "rubykerning");
  if (Attribute(tag, "overflow") != nullptr) {
    style->overflow = static_cast<int32_t>(NumberAttribute(tag, "overflow"));
  }
  if (Attribute(tag, "color") != nullptr)
    style->color = ParseColor(StringAttribute(tag, "color"), style->color);
  if (Attribute(tag, "shadowcolor") != nullptr) {
    style->shadow_color =
        ParseColor(StringAttribute(tag, "shadowcolor"), style->shadow_color);
  }
  if (Attribute(tag, "outlinecolor") != nullptr) {
    style->outline_color =
        ParseColor(StringAttribute(tag, "outlinecolor"), style->outline_color);
  }
  if (Attribute(tag, "anchorcenter") != nullptr)
    style->anchor_center = Attribute(tag, "anchorcenter")->ToBoolean();
  if (Attribute(tag, "visible") != nullptr)
    style->visible = Attribute(tag, "visible")->ToBoolean();
  if (Attribute(tag, "vertical") != nullptr)
    style->vertical = Attribute(tag, "vertical")->ToBoolean();
  if (Attribute(tag, "hung") != nullptr)
    style->hung = Attribute(tag, "hung")->ToBoolean();
  if (Attribute(tag, "layermode") != nullptr)
    style->layer_mode = Lower(StringAttribute(tag, "layermode"));
  if (Attribute(tag, "align") != nullptr)
    style->align = Lower(StringAttribute(tag, "align"));
  if (Attribute(tag, "style") != nullptr) {
    style->bold = false;
    style->italic = false;
    style->underline = false;
    style->strikeout = false;
    std::string decorations = Lower(StringAttribute(tag, "style"));
    for (char& character : decorations) {
      if (character == '|' || character == ';' ||
          std::isspace(static_cast<unsigned char>(character))) {
        character = ',';
      }
    }
    size_t begin = 0;
    while (begin <= decorations.size()) {
      const size_t end = decorations.find(',', begin);
      const std::string item = decorations.substr(
          begin, end == std::string::npos ? std::string::npos : end - begin);
      if (item == "bold") style->bold = true;
      else if (item == "italic") style->italic = true;
      else if (item == "underline") style->underline = true;
      else if (item == "strikeout") style->strikeout = true;
      else if (item == "shadow") style->shadow = std::max(1u, style->shadow);
      else if (item == "outline")
        style->outline = std::max(1u, style->outline);
      else if (item == "outline_shadow") {
        style->shadow = std::max(1u, style->shadow);
        style->outline = std::max(1u, style->outline);
      }
      if (end == std::string::npos) break;
      begin = end + 1;
    }
  }
}

void ArtemisTextRenderer::EnsureSurface(MessageState* message,
                                        bool preserve) {
  if (message == nullptr) return;
  double surface_left = message->style.left;
  double surface_top = message->style.top;
  double surface_right = message->style.left + message->style.width;
  double surface_bottom = message->style.top + message->style.height;
  if (preserve && !message->blocks.empty() &&
      message->surface.image != nullptr &&
      message->surface.image->valid()) {
    surface_left = std::min(surface_left, message->surface.left);
    surface_top = std::min(surface_top, message->surface.top);
    surface_right = std::max(
        surface_right,
        message->surface.left + message->surface.image->width);
    surface_bottom = std::max(
        surface_bottom,
        message->surface.top + message->surface.image->height);
  }
  const uint32_t width = static_cast<uint32_t>(std::clamp<double>(
      std::ceil(surface_right - surface_left), 1, 16384));
  const uint32_t height = static_cast<uint32_t>(std::clamp<double>(
      std::ceil(surface_bottom - surface_top), 1, 16384));
  if (message->surface.image != nullptr &&
      message->surface.image->width == width &&
      message->surface.image->height == height &&
      message->surface.left == surface_left &&
      message->surface.top == surface_top) {
    message->surface.visible = message->style.visible;
    message->surface.layer_mode = message->style.layer_mode;
    return;
  }
  auto image = std::make_shared<RgbaImage>();
  image->width = width;
  image->height = height;
  image->pixels.assign(static_cast<size_t>(width) * height * 4u, 0);
  message->surface.image = std::move(image);
  message->surface.left = surface_left;
  message->surface.top = surface_top;
  message->surface.visible = message->style.visible;
  message->surface.layer_mode = message->style.layer_mode;
  if (preserve) RebuildSurface(message);
}

void ArtemisTextRenderer::ClearMessage(MessageState* message) {
  if (message == nullptr) return;
  message->glyphs.clear();
  message->blocks.clear();
  message->tweens.clear();
  message->links.clear();
  message->active_link_id = 0;
  message->ruby_active = false;
  message->ruby_base.clear();
  message->ruby_text.clear();
  message->pending_glyph_ids.clear();
  message->pending_block_ids.clear();
  EnsureSurface(message, false);
  std::fill(message->surface.image->pixels.begin(),
            message->surface.image->pixels.end(), 0);
  // CTextLayer::Clear recreates its first COneLine and immediately inserts an
  // empty COneBlock whose width is the current indent-stack top.  Indent state
  // itself survives rp/clear until its matching closer or indentmodify.
  message->cursor_x = message->active_indent_offsets.empty()
                          ? 0
                          : message->active_indent_offsets.back();
  message->cursor_y = 0;
  message->current_width = message->cursor_x;
  message->current_height = 0;
  message->line_character_count = 0;
  message->logical_character_count = 0;
  message->line_block_count =
      message->active_indent_offsets.empty() ? 0u : 1u;
  message->current_line_block_ids.clear();
  message->script_blocks.clear();
}

void ArtemisTextRenderer::UpdateBlockOrigins(MessageState* message) {
  if (message == nullptr || message->blocks.empty()) return;

  double origin_x = message->style.entire_anchor_x;
  double origin_y = message->style.entire_anchor_y;
  if (message->style.anchor_center) {
    // CTextLayer::Ready computes one CProperty anchor for the complete text
    // layer. COneLine::Ready then stores `anchor - block_position` on every
    // COneBlock, so all blocks transform around the same layer-local point.
    // CJK characters may be separate layout blocks, but must not each scale
    // around their own glyph bounds.
    const double text_width = std::max(0.0, message->current_width);
    const double layer_width = std::max(0.0, message->style.width);
    const std::string alignment = Lower(message->style.align);
    if (alignment == "right") {
      origin_x = layer_width - text_width * 0.5;
    } else if (alignment == "center" || alignment == "equalize" ||
               alignment == "justify" || alignment == "justified") {
      origin_x = layer_width * 0.5;
    } else {
      origin_x = text_width * 0.5;
    }
    origin_y = std::max(0.0, message->current_height) * 0.5;
  }

  for (BlockState& block : message->blocks) {
    block.origin_x = origin_x;
    block.origin_y = origin_y;
  }
}

void ArtemisTextRenderer::RebuildSurface(MessageState* message) {
  if (message == nullptr || message->surface.image == nullptr ||
      !message->surface.image->valid()) {
    return;
  }
  RgbaImage* destination = message->surface.image.get();
  std::fill(destination->pixels.begin(), destination->pixels.end(), 0);
  for (const GlyphState& glyph : message->glyphs) {
    if (!glyph.raster.image || !glyph.raster.image->valid()) continue;
    const auto block = std::find_if(
        message->blocks.begin(), message->blocks.end(),
        [&](const BlockState& candidate) {
          return candidate.id == glyph.block_id;
        });
    if (block == message->blocks.end()) continue;
    const auto link = std::find_if(
        message->links.begin(), message->links.end(),
        [&](const LinkState& candidate) {
          return candidate.id == glyph.link_id;
        });
    const TextMatrix line_matrix = Multiply(
        Multiply(Translation(block->line_origin_x, block->line_origin_y),
                 ScaleRotate(1, 1, block->line_rotation)),
        Translation(-block->line_origin_x, -block->line_origin_y));
    const double glyph_anchor_x = glyph.raster.image->width * 0.5;
    const double glyph_anchor_y = glyph.raster.image->height * 0.5;
    const TextMatrix glyph_matrix = Multiply(
        Multiply(
            Translation(glyph.raster.left + glyph.visual.left +
                            glyph_anchor_x,
                        glyph.raster.top + glyph.visual.top +
                            glyph_anchor_y),
            ScaleRotate(glyph.visual.scale_x, glyph.visual.scale_y,
                        glyph.visual.rotation)),
        Translation(-glyph_anchor_x, -glyph_anchor_y));
    const TextMatrix block_matrix = Multiply(
        Translation(block->stage_left - message->surface.left,
                    block->stage_top - message->surface.top),
        Multiply(
            line_matrix,
            Multiply(
                Multiply(Translation(block->origin_x + block->visual.left,
                                     block->origin_y + block->visual.top),
                         ScaleRotate(block->visual.scale_x,
                                     block->visual.scale_y,
                                     block->visual.rotation)),
                Multiply(Translation(-block->origin_x, -block->origin_y),
                         glyph_matrix))));
    TextMatrix inverse;
    if (!Invert(block_matrix, &inverse)) continue;
    const double opacity =
        std::clamp(block->visual.alpha * glyph.visual.alpha, 0.0, 1.0);
    if (opacity <= 0) continue;
    const std::array<std::pair<double, double>, 4> corners = {{
        Transform(block_matrix, 0, 0),
        Transform(block_matrix, glyph.raster.image->width, 0),
        Transform(block_matrix, 0, glyph.raster.image->height),
        Transform(block_matrix, glyph.raster.image->width,
                  glyph.raster.image->height),
    }};
    double minimum_x = std::numeric_limits<double>::max();
    double minimum_y = std::numeric_limits<double>::max();
    double maximum_x = std::numeric_limits<double>::lowest();
    double maximum_y = std::numeric_limits<double>::lowest();
    for (const auto& corner : corners) {
      minimum_x = std::min(minimum_x, corner.first);
      minimum_y = std::min(minimum_y, corner.second);
      maximum_x = std::max(maximum_x, corner.first);
      maximum_y = std::max(maximum_y, corner.second);
    }
    const int begin_x =
        std::max(0, static_cast<int>(std::floor(minimum_x)));
    const int begin_y =
        std::max(0, static_cast<int>(std::floor(minimum_y)));
    const int end_x = std::min<int>(
        destination->width, static_cast<int>(std::ceil(maximum_x)));
    const int end_y = std::min<int>(
        destination->height, static_cast<int>(std::ceil(maximum_y)));
    const uint8_t visual_alpha = static_cast<uint8_t>(
        std::clamp(std::lround(opacity * 255.0), 0l, 255l));
    for (int y = begin_y; y < end_y; ++y) {
      for (int x = begin_x; x < end_x; ++x) {
        const auto source_point = Transform(
            inverse, static_cast<double>(x) + 0.5,
            static_cast<double>(y) + 0.5);
        if (source_point.first < 0 || source_point.second < 0 ||
            source_point.first >= glyph.raster.image->width ||
            source_point.second >= glyph.raster.image->height) {
          continue;
        }
        const uint32_t source_x =
            static_cast<uint32_t>(std::floor(source_point.first));
        const uint32_t source_y =
            static_cast<uint32_t>(std::floor(source_point.second));
        const uint8_t* source = glyph.raster.image->pixels.data() +
            (static_cast<size_t>(source_y) * glyph.raster.image->width +
             source_x) *
                4u;
        const uint32_t color =
            (static_cast<uint32_t>(visual_alpha) << 24u) |
            (static_cast<uint32_t>(source[0]) << 16u) |
            (static_cast<uint32_t>(source[1]) << 8u) | source[2];
        BlendPixel(destination, x, y, color, source[3]);
        if (link != message->links.end() && link->color_link &&
            link->emphasis_alpha > 0 &&
            glyph.emphasis_raster.image &&
            glyph.emphasis_raster.image->valid() &&
            source_x < glyph.emphasis_raster.image->width &&
            source_y < glyph.emphasis_raster.image->height) {
          const uint8_t* emphasis =
              glyph.emphasis_raster.image->pixels.data() +
              (static_cast<size_t>(source_y) *
                   glyph.emphasis_raster.image->width +
               source_x) *
                  4u;
          const uint8_t emphasis_visual_alpha = static_cast<uint8_t>(
              std::clamp(std::lround(
                             opacity * link->emphasis_alpha * 255.0),
                         0l, 255l));
          const uint32_t emphasis_color =
              (static_cast<uint32_t>(emphasis_visual_alpha) << 24u) |
              (static_cast<uint32_t>(emphasis[0]) << 16u) |
              (static_cast<uint32_t>(emphasis[1]) << 8u) | emphasis[2];
          BlendPixel(destination, x, y, emphasis_color, emphasis[3]);
        }
      }
    }
  }
}

void ArtemisTextRenderer::ApplyPreset(
    MessageState* message, TweenPresetKind kind,
    const std::vector<uint64_t>& glyph_ids,
    const std::vector<uint64_t>& block_ids) {
  if (message == nullptr) return;
  const auto& preset = message->presets[static_cast<size_t>(kind)];
  for (const TweenInfo& info : preset) {
    const std::vector<uint64_t>& targets =
        info.entire ? block_ids : glyph_ids;
    if (targets.empty()) continue;
    std::vector<uint64_t> delay_slots;
    delay_slots.reserve(targets.size());
    if (!info.entire) {
      for (size_t index = 0; index < targets.size(); ++index) {
        delay_slots.push_back(index);
      }
    } else {
      for (const uint64_t block_id : targets) {
        uint64_t first = 0;
        for (size_t index = 0; index < glyph_ids.size(); ++index) {
          const auto glyph = std::find_if(
              message->glyphs.begin(), message->glyphs.end(),
              [&](const GlyphState& candidate) {
                return candidate.id == glyph_ids[index];
              });
          if (glyph != message->glyphs.end() &&
              glyph->block_id == block_id) {
            first = index;
            break;
          }
        }
        delay_slots.push_back(first);
      }
    }
    if (info.random_delay) {
      std::shuffle(delay_slots.begin(), delay_slots.end(), random_);
    }
    for (size_t index = 0; index < targets.size(); ++index) {
      VisualState* visual = nullptr;
      if (info.entire) {
        const auto found = std::find_if(
            message->blocks.begin(), message->blocks.end(),
            [&](const BlockState& candidate) {
              return candidate.id == targets[index];
            });
        if (found != message->blocks.end()) visual = &found->visual;
      } else {
        const auto found = std::find_if(
            message->glyphs.begin(), message->glyphs.end(),
            [&](const GlyphState& candidate) {
              return candidate.id == targets[index];
            });
        if (found != message->glyphs.end()) visual = &found->visual;
      }
      if (visual == nullptr) continue;
      const double current = GetProperty(*visual, info.property);
      ActiveTween tween;
      tween.entire = info.entire;
      tween.target_id = targets[index];
      tween.property = info.property;
      tween.duration_ms = info.duration_ms;
      tween.start_ms = tween_clock_ms_ +
                       info.delay_ms * delay_slots[index];
      tween.easing = info.easing;
      if (info.outgoing) {
        tween.from = current;
        tween.to = current + info.difference;
      } else {
        tween.from = current + info.difference;
        tween.to = current;
        SetProperty(visual, info.property, tween.from);
      }
      message->tweens.push_back(std::move(tween));
    }
  }
}

void ArtemisTextRenderer::FinishTweens(MessageState* message) {
  if (message == nullptr) return;
  for (const ActiveTween& tween : message->tweens) {
    VisualState* visual = nullptr;
    if (tween.entire) {
      const auto found = std::find_if(
          message->blocks.begin(), message->blocks.end(),
          [&](const BlockState& block) { return block.id == tween.target_id; });
      if (found != message->blocks.end()) visual = &found->visual;
    } else {
      const auto found = std::find_if(
          message->glyphs.begin(), message->glyphs.end(),
          [&](const GlyphState& glyph) { return glyph.id == tween.target_id; });
      if (found != message->glyphs.end()) visual = &found->visual;
    }
    SetProperty(visual, tween.property, tween.to);
  }
  message->tweens.clear();
  RemoveRetiredVisuals(message);
}

void ArtemisTextRenderer::TriggerIncoming(MessageState* message) {
  if (message == nullptr) return;
  ApplyPreset(message, TweenPresetKind::kIn, message->pending_glyph_ids,
              message->pending_block_ids);
  message->pending_glyph_ids.clear();
  message->pending_block_ids.clear();
  RebuildSurface(message);
}

void ArtemisTextRenderer::ApplyWholeLayerPreset(MessageState* message,
                                                 TweenPresetKind kind) {
  if (message == nullptr) return;
  // CommandScein/CommandSceout first call CTextLayer::FinishTween, then call
  // AssignTween(preset, false). The false branch resets the native marker to
  // zero and advances it to the current end, so later @ does not re-animate
  // text that was already covered here.
  FinishTweens(message);
  if (kind == TweenPresetKind::kShow) {
    // A completed hide tween leaves its delta in the live CProperty values.
    // Native AssignTween(show, false) starts from the text layer's authored
    // baseline, not from that hidden endpoint. Without this reset, the common
    // sceout -> menu -> scein sequence applies the negative delta twice and
    // can leave text transparent or displaced after loading from a menu.
    for (GlyphState& glyph : message->glyphs) {
      if (!glyph.retiring) glyph.visual = VisualState{};
    }
    for (BlockState& block : message->blocks) {
      if (!block.retiring) block.visual = VisualState{};
    }
  }
  std::vector<uint64_t> glyph_ids;
  std::vector<uint64_t> block_ids;
  glyph_ids.reserve(message->glyphs.size());
  block_ids.reserve(message->blocks.size());
  for (const GlyphState& glyph : message->glyphs) {
    if (!glyph.retiring) glyph_ids.push_back(glyph.id);
  }
  for (const BlockState& block : message->blocks) {
    if (!block.retiring) block_ids.push_back(block.id);
  }
  ApplyPreset(message, kind, glyph_ids, block_ids);
  message->pending_glyph_ids.clear();
  message->pending_block_ids.clear();
  RebuildSurface(message);
}

void ArtemisTextRenderer::RemoveRetiredVisuals(MessageState* message) {
  if (message == nullptr) return;
  const auto target_active = [&](bool entire, uint64_t id) {
    return std::any_of(message->tweens.begin(), message->tweens.end(),
                       [&](const ActiveTween& tween) {
                         return tween.entire == entire &&
                                tween.target_id == id;
                       });
  };
  message->glyphs.erase(
      std::remove_if(message->glyphs.begin(), message->glyphs.end(),
                     [&](const GlyphState& glyph) {
                       return glyph.retiring &&
                              !target_active(false, glyph.id) &&
                              !target_active(true, glyph.block_id);
                     }),
      message->glyphs.end());
  message->blocks.erase(
      std::remove_if(message->blocks.begin(), message->blocks.end(),
                     [&](const BlockState& block) {
                       if (!block.retiring || target_active(true, block.id)) {
                         return false;
                       }
                       return std::none_of(
                           message->glyphs.begin(), message->glyphs.end(),
                           [&](const GlyphState& glyph) {
                             return glyph.block_id == block.id;
                           });
                     }),
      message->blocks.end());
  if (message->blocks.empty()) EnsureSurface(message, false);
}

bool ArtemisTextRenderer::Print(MessageState* message, const std::string& text,
                                std::string* error) {
  if (message == nullptr) return false;
  EnsureSurface(message, true);
  if (text.empty()) return true;
  std::string translated_text;
  const std::string& render_text =
      aetherinternal::translation::TransformText(
          "artemis", text, &translated_text)
          ? translated_text
          : text;
  const uint32_t layout_width = static_cast<uint32_t>(std::clamp<double>(
      std::ceil(message->style.width), 1, 16384));
  std::vector<RasterBlock> emphasis_blocks;
  const auto active_link = std::find_if(
      message->links.begin(), message->links.end(),
      [&](const LinkState& candidate) {
        return candidate.id == message->active_link_id;
      });
  if (active_link != message->links.end() && active_link->color_link) {
    // BeginColorLink asks CFontRenderer for a second surface using the same
    // geometry and only substitutes the three colors. Drawing against a
    // copied layout state produces that surface without advancing the real
    // message cursor twice.
    MessageState emphasis_message = *message;
    emphasis_message.style.color = active_link->color;
    emphasis_message.style.shadow_color = active_link->shadow_color;
    emphasis_message.style.outline_color = active_link->outline_color;
    std::string ignored_error;
    if (!fonts_->Draw(&emphasis_message, layout_width, render_text,
                      &emphasis_blocks, &ignored_error)) {
      emphasis_blocks.clear();
    }
  }
  std::vector<RasterBlock> raster_blocks;
  if (!fonts_->Draw(message, layout_width, render_text,
                    &raster_blocks, error)) {
    return false;
  }
  for (size_t block_index = 0; block_index < raster_blocks.size();
       ++block_index) {
    RasterBlock& raster_block = raster_blocks[block_index];
    if (raster_block.glyphs.empty()) continue;
    BlockState block;
    block.id = message->next_visual_id++;
    block.stage_left = message->style.left;
    block.stage_top = message->style.top;
    block.line_origin_x = raster_block.line_origin_x;
    block.line_origin_y = raster_block.line_origin_y;
    block.line_rotation = raster_block.line_rotation;
    block.layout_left = raster_block.layout_left;
    block.layout_baseline = raster_block.layout_baseline;
    block.layout_top = raster_block.layout_top;
    block.layout_height = raster_block.layout_height;
    block.layout_width = raster_block.width;
    block.alignment_shift = raster_block.alignment_shift;
    block.character_count = raster_block.character_count;
    block.flags = raster_block.flags;
    block.visual.alpha =
        std::clamp(message->style.entire_alpha / 255.0, 0.0, 1.0);
    block.visual.scale_x = message->style.entire_x_scale / 100.0;
    block.visual.scale_y = message->style.entire_y_scale / 100.0;
    block.visual.rotation = message->style.entire_rotate;
    const uint64_t block_id = block.id;
    message->blocks.push_back(std::move(block));
    for (size_t glyph_index = 0; glyph_index < raster_block.glyphs.size();
         ++glyph_index) {
      GlyphRaster& raster = raster_block.glyphs[glyph_index];
      GlyphState glyph;
      glyph.id = message->next_visual_id++;
      glyph.block_id = block_id;
      glyph.link_id = message->active_link_id;
      glyph.raster = std::move(raster);
      glyph.visual.alpha =
          std::clamp(message->style.alpha / 255.0, 0.0, 1.0);
      glyph.visual.scale_x = message->style.x_scale / 100.0;
      glyph.visual.scale_y = message->style.y_scale / 100.0;
      glyph.visual.rotation = message->style.rotate;
      if (block_index < emphasis_blocks.size() &&
          glyph_index < emphasis_blocks[block_index].glyphs.size()) {
        glyph.emphasis_raster =
            std::move(emphasis_blocks[block_index].glyphs[glyph_index]);
      }
      message->pending_glyph_ids.push_back(glyph.id);
      message->glyphs.push_back(std::move(glyph));
    }
    message->pending_block_ids.push_back(block_id);
    if (raster_block.active_line) {
      message->current_line_block_ids.push_back(block_id);
    }
  }
  UpdateBlockOrigins(message);
  RebuildSurface(message);
  return true;
}

bool ArtemisTextRenderer::PrintRuby(MessageState* message,
                                    const std::string& base,
                                    const std::string& ruby,
                                    std::string* error) {
  std::string translated_base;
  if (aetherinternal::translation::TransformText(
          "artemis", base, &translated_base)) {
    // The authored ruby no longer maps to the translated glyphs. Render the
    // translated base normally instead of attaching a misleading annotation.
    return Print(message, translated_base, error);
  }
  if (message == nullptr) return false;
  const size_t first_base_glyph = message->glyphs.size();
  if (!Print(message, base, error)) return false;
  if (ruby.empty() || message->glyphs.size() == first_base_glyph) return true;

  double base_left = std::numeric_limits<double>::max();
  double base_top = std::numeric_limits<double>::max();
  double base_right = std::numeric_limits<double>::lowest();
  for (size_t index = first_base_glyph; index < message->glyphs.size();
       ++index) {
    const GlyphRaster& raster = message->glyphs[index].raster;
    if (raster.image == nullptr || !raster.image->valid()) continue;
    base_left = std::min(base_left, raster.left);
    base_top = std::min(base_top, raster.top);
    base_right =
        std::max(base_right, raster.left + raster.image->width);
  }
  if (base_left == std::numeric_limits<double>::max()) return true;

  // CTextLayer::PushWithRuby rasterizes the annotation with the ruby fields
  // from the active CFontProperty, then centers that surface over the base
  // block without advancing the ordinary caret a second time.
  MessageState ruby_message = *message;
  ruby_message.cursor_x = 0;
  ruby_message.cursor_y = 0;
  ruby_message.current_width = 0;
  ruby_message.current_height = 0;
  ruby_message.line_character_count = 0;
  ruby_message.logical_character_count = 0;
  ruby_message.line_block_count = 0;
  ruby_message.current_line_block_ids.clear();
  ruby_message.style.face = message->style.ruby_face.empty()
                                ? message->style.face
                                : message->style.ruby_face;
  ruby_message.style.size = std::max(1.0,
      static_cast<double>(message->style.ruby_size));
  ruby_message.style.shadow = message->style.ruby_shadow;
  ruby_message.style.outline = message->style.ruby_outline;
  ruby_message.style.kerning = message->style.ruby_kerning;
  ruby_message.style.x_scale = 100;
  ruby_message.style.y_scale = 100;

  std::vector<RasterBlock> ruby_blocks;
  const uint32_t ruby_layout_width =
      static_cast<uint32_t>(std::clamp<double>(
          std::ceil(message->style.width), 1, 16384));
  if (!fonts_->Draw(&ruby_message, ruby_layout_width, ruby,
                    &ruby_blocks, error)) {
    return false;
  }
  double ruby_left = std::numeric_limits<double>::max();
  double ruby_top = std::numeric_limits<double>::max();
  double ruby_right = std::numeric_limits<double>::lowest();
  double ruby_bottom = std::numeric_limits<double>::lowest();
  for (const RasterBlock& block : ruby_blocks) {
    for (const GlyphRaster& raster : block.glyphs) {
      if (raster.image == nullptr || !raster.image->valid()) continue;
      ruby_left = std::min(ruby_left, raster.left);
      ruby_top = std::min(ruby_top, raster.top);
      ruby_right = std::max(ruby_right, raster.left + raster.image->width);
      ruby_bottom =
          std::max(ruby_bottom, raster.top + raster.image->height);
    }
  }
  if (ruby_left == std::numeric_limits<double>::max()) return true;
  const double ruby_width = ruby_right - ruby_left;
  const double ruby_height = ruby_bottom - ruby_top;
  const double shift_x =
      base_left + ((base_right - base_left) - ruby_width) * 0.5 - ruby_left;
  const double shift_y = base_top - ruby_height - ruby_top;

  for (RasterBlock& raster_block : ruby_blocks) {
    if (raster_block.glyphs.empty()) continue;
    BlockState block;
    block.id = message->next_visual_id++;
    block.stage_left = message->style.left;
    block.stage_top = message->style.top;
    block.line_origin_x = raster_block.line_origin_x + shift_x;
    block.line_origin_y = raster_block.line_origin_y + shift_y;
    block.line_rotation = raster_block.line_rotation;
    block.visual.alpha =
        std::clamp(message->style.entire_alpha / 255.0, 0.0, 1.0);
    block.visual.scale_x = message->style.entire_x_scale / 100.0;
    block.visual.scale_y = message->style.entire_y_scale / 100.0;
    block.visual.rotation = message->style.entire_rotate;
    for (GlyphRaster& raster : raster_block.glyphs) {
      raster.left += shift_x;
      raster.top += shift_y;
    }
    const uint64_t block_id = block.id;
    message->blocks.push_back(std::move(block));
    for (GlyphRaster& raster : raster_block.glyphs) {
      GlyphState glyph;
      glyph.id = message->next_visual_id++;
      glyph.block_id = block_id;
      glyph.link_id = message->active_link_id;
      glyph.raster = std::move(raster);
      glyph.visual.alpha =
          std::clamp(message->style.alpha / 255.0, 0.0, 1.0);
      glyph.visual.scale_x = message->style.x_scale / 100.0;
      glyph.visual.scale_y = message->style.y_scale / 100.0;
      glyph.visual.rotation = message->style.rotate;
      message->pending_glyph_ids.push_back(glyph.id);
      message->glyphs.push_back(std::move(glyph));
    }
    message->pending_block_ids.push_back(block_id);
  }
  message->current_height =
      std::max(message->current_height, base_top + ruby_height);
  UpdateBlockOrigins(message);
  RebuildSurface(message);
  return true;
}

bool ArtemisTextRenderer::Execute(const RuntimeTag& tag,
                                  VariableStore* variables,
                                  std::string* changed_id,
                                  std::string* error) {
  if (changed_id != nullptr) changed_id->clear();
  if (error != nullptr) error->clear();
  const std::string command = Lower(tag.name);
  if (command == "linkenable" || command == "linkdisable" ||
      command == "linkreset") {
    // These are direct CLinkableTextLayer::EnableLink/DisableLink calls in
    // main and compatible-v2.  The compatible build expands EnableLink over
    // every existing character listener, yielding the same global state.
    links_enabled_ = command != "linkdisable";
    if (!links_enabled_) {
      for (auto& item : messages_) {
        bool rebuild = false;
        for (LinkState& link : item.second.links) {
          rebuild = rebuild || link.emphasis_alpha > 0;
          link.hover_count = 0;
          link.emphasis_alpha = 0;
          link.emphasis_direction = 1;
        }
        if (rebuild) {
          RebuildSurface(&item.second);
          if (changed_id != nullptr) *changed_id = item.second.surface.id;
        }
      }
    }
    return true;
  }
  if (command == "fontdefault") {
    ApplyStyle(&default_style_, tag);
    return true;
  }
  if (command == "backlog") {
    // CommandBacklog treats a missing allow attribute as enabled because the
    // native map operator creates an empty value, which differs from "0".
    backlog_allowed_ = Attribute(tag, "allow") == nullptr ||
                       Attribute(tag, "allow")->ToBoolean();
    if (Attribute(tag, "includefont") != nullptr) {
      backlog_include_font_ = Attribute(tag, "includefont")->ToBoolean();
    }
    if (Attribute(tag, "clear") != nullptr &&
        Attribute(tag, "clear")->ToBoolean()) {
      backlog_.clear();
    }
    return true;
  }
  if (command == "backloglayer") {
    // CommandBackloglayer is identical in the three native builds.  Besides
    // binding a CLinkableTextLayer, it doubles as a query/setter command: the
    // value of every get_* attribute is the destination variable name.
    if (const Value* id = Attribute(tag, "id")) {
      backlog_layer_id_ = id->ToString();
    }
    if (const Value* write = Attribute(tag, "write")) {
      const std::string value = write->ToString();
      write_backlog_ = !value.empty() && value != "0";
    }
    if (const Value* include_font = Attribute(tag, "includefont")) {
      const std::string value = include_font->ToString();
      backlog_include_font_ = !value.empty() && value != "0";
    }
    const auto set_query = [&](const char* attribute, Value value) {
      if (variables == nullptr) return;
      if (const Value* destination = Attribute(tag, attribute)) {
        variables->Set(destination->ToString(), std::move(value));
      }
    };
    set_query("get_page_size",
              Value(static_cast<int64_t>(backlog_.size())));
    set_query("get_displayed_page_min",
              Value(backlog_displayed_page_min_));
    set_query("get_displayed_page_max",
              Value(backlog_displayed_page_max_));
    set_query("get_scroll_max",
              Value(static_cast<int64_t>(backlog_scroll_max_)));
    if (const Value* page_value = Attribute(tag, "page")) {
      const int64_t page = static_cast<int64_t>(page_value->ToNumber());
      if (page >= 0 && static_cast<size_t>(page) < backlog_.size()) {
        set_query("get_page_annotation",
                  Value(backlog_[static_cast<size_t>(page)].annotation));
        set_query("get_page_offset",
                  Value(static_cast<int64_t>(
                      backlog_[static_cast<size_t>(page)].offset)));
      }
    }
    if (const Value* margin = Attribute(tag, "set_margin_top")) {
      backlog_margin_top_ = margin->ToNumber();
    }
    if (const Value* margin = Attribute(tag, "set_margin_middle")) {
      backlog_margin_middle_ = margin->ToNumber();
    }
    if (const Value* margin = Attribute(tag, "set_margin_bottom")) {
      backlog_margin_bottom_ = margin->ToNumber();
    }
    if (Attribute(tag, "clear") != nullptr &&
        backlog_displayed_page_min_ == -1) {
      backlog_.clear();
    }
    if (const Value* bind = Attribute(tag, "bind")) {
      const std::string value = bind->ToString();
      const bool should_bind = !value.empty() && value != "0";
      if (!should_bind) {
        const std::string removed_id = backlog_layer_id_;
        backlog_bound_ = false;
        backlog_displayed_page_min_ = -1;
        backlog_displayed_page_max_ = -1;
        backlog_current_page_ = -1;
        backlog_scroll_max_ = 0;
        backlog_scroll_top_ = 0;
        backlog_view_height_ = 0;
        if (!removed_id.empty()) {
          const std::string page_prefix =
              removed_id + ".__artemis_backlog_page_";
          const std::string transition_prefix =
              removed_id + ".__artemis_backlog_transition_";
          for (auto iterator = messages_.begin();
               iterator != messages_.end();) {
            if (iterator->first.rfind(page_prefix, 0) == 0 ||
                iterator->first.rfind(transition_prefix, 0) == 0) {
              backlog_transition_messages_.erase(iterator->first);
              iterator = messages_.erase(iterator);
            } else {
              ++iterator;
            }
          }
          if (changed_id != nullptr) *changed_id = removed_id;
        }
      } else if (!backlog_.empty() && !backlog_layer_id_.empty()) {
        backlog_bound_ = true;
        backlog_current_page_ =
            static_cast<int64_t>(backlog_.size() - 1u);
        backlog_view_height_ = 0;
        // ExecuteInner lays out every CPage before setting the initial top to
        // the signed lower bound, making the newest page visible first.
        backlog_scroll_top_ = std::numeric_limits<double>::max();
        if (!BuildBacklogViewport(changed_id, error)) return false;
      }
    }
    return true;
  }
  if (command == "writebacklog") {
    // All three CommandWritebacklog implementations require `mode`; a
    // missing attribute disables writing, while every value except the
    // literal one-byte string "0" enables it.
    const Value* mode = Attribute(tag, "mode");
    write_backlog_ = mode != nullptr && mode->ToString() != "0";
    return true;
  }
  if (command == "chgmsg") {
    // CommandChgmsg in libartemis.so, libartemis-compatible.so and
    // libartemis-compatible-v2.so pushes the current (possibly empty) ID
    // unless stack is the literal string "0".  An omitted id creates a
    // temporary numeric layer rather than reselecting the current one.
    const Value* stack = Attribute(tag, "stack");
    if (stack == nullptr || stack->ToString() != "0") {
      message_stack_.push_back(current_message_);
    }
    if (const Value* id = Attribute(tag, "id")) {
      current_message_ = id->ToString();
    } else {
      current_message_ = std::to_string(
          std::uniform_int_distribution<int32_t>{0,
              std::numeric_limits<int32_t>::max()}(random_));
    }
    MessageState& selected = GetMessage(current_message_);
    if (const Value* layered = Attribute(tag, "layered")) {
      // CommandChgmsg compares the literal string with "0".  Values such as
      // "false" therefore still install the layer in the native stage.
      selected.layered = layered->ToString() != "0";
    }
    if (changed_id != nullptr) *changed_id = selected.surface.id;
    if (variables != nullptr)
      variables->Set("s.current_message_layer", Value(current_message_));
    return true;
  }
  if (command == "/chgmsg") {
    if (!message_stack_.empty()) {
      current_message_ = message_stack_.back();
      message_stack_.pop_back();
    }
    if (variables != nullptr)
      variables->Set("s.current_message_layer", Value(current_message_));
    if (changed_id != nullptr) {
      *changed_id = GetMessage(current_message_).surface.id;
    }
    return true;
  }
  if (command == "__aether_restore_message_state") {
    // Native CSaveData fields 11/12 are authoritative.  The ordinary field
    // maps are replayed through chgmsg stack=0 while loading and therefore
    // cannot reconstruct an in-progress nested message selection by
    // themselves.
    current_message_ = StringAttribute(tag, "current");
    message_stack_.clear();
    const size_t count = static_cast<size_t>(
        std::max<double>(0, NumberAttribute(tag, "stack_size")));
    message_stack_.reserve(count);
    for (size_t index = 0; index < count; ++index) {
      message_stack_.push_back(
          StringAttribute(tag, ("stack." + std::to_string(index)).c_str()));
    }
    GetMessage(current_message_);
    if (changed_id != nullptr) {
      *changed_id = GetMessage(current_message_).surface.id;
    }
    if (variables != nullptr) {
      variables->Set("s.current_message_layer", Value(current_message_));
    }
    return true;
  }
  if (command == "@" || command == "stop") {
    const auto found = messages_.find(current_message_);
    if (found != messages_.end()) {
      TriggerIncoming(&found->second);
      if (changed_id != nullptr) *changed_id = found->second.surface.id;
    }
    return true;
  }
  if (command == "wait") {
    // Native CommandWait does not start the scenario text tween for sound or
    // video waits, nor for scenario=2. Timed/input waits and scenario=1 do.
    const bool media_wait = Attribute(tag, "se") != nullptr ||
                            Attribute(tag, "video") != nullptr;
    const int scenario = static_cast<int>(NumberAttribute(tag, "scenario"));
    const auto found = messages_.find(current_message_);
    if (found != messages_.end()) {
      if (!media_wait && scenario != 2) TriggerIncoming(&found->second);
      if (changed_id != nullptr) *changed_id = found->second.surface.id;
    }
    return true;
  }
  if (command == "scein" || command == "sceout") {
    const std::string id =
        current_message_.empty() ? "message" : current_message_;
    const auto found = messages_.find(id);
    if (found != messages_.end()) {
      ApplyWholeLayerPreset(&found->second, command == "scein"
                                                ? TweenPresetKind::kShow
                                                : TweenPresetKind::kHide);
      if (Attribute(tag, "__aether_restore_finish") != nullptr &&
          Attribute(tag, "__aether_restore_finish")->ToBoolean()) {
        FinishTweens(&found->second);
        RebuildSurface(&found->second);
      }
      if (changed_id != nullptr) *changed_id = found->second.surface.id;
    }
    return true;
  }
  MessageState& message = CurrentMessage();
  if (command == "link") {
    LinkState link;
    link.id = next_link_id_++;
    link.event = tag;
    link.color_link = StringAttribute(tag, "type") == "1";
    if (link.color_link) {
      link.color =
          ParseColor(StringAttribute(tag, "color"), message.style.color);
      link.shadow_color = ParseColor(StringAttribute(tag, "shadowcolor"),
                                     message.style.shadow_color);
      link.outline_color = ParseColor(StringAttribute(tag, "outlinecolor"),
                                      message.style.outline_color);
    }
    message.active_link_id = link.id;
    message.links.push_back(std::move(link));
    RecordScriptBlock(&message, tag);
    return true;
  }
  if (command == "/link") {
    message.active_link_id = 0;
    RecordScriptBlock(&message, tag);
    return true;
  }
  if (command == "wordparts") {
    message.word_parts.clear();
    for (const uint32_t codepoint :
         DecodeUtf8(StringAttribute(tag, "parts"))) {
      message.word_parts.insert(codepoint);
    }
    message.word_parts_configured = true;
    RecordScriptBlock(&message, tag);
    return true;
  }
  if (command == "prohibit") {
    message.prohibit_head.clear();
    message.prohibit_foot.clear();
    for (const uint32_t codepoint :
         DecodeUtf8(StringAttribute(tag, "head"))) {
      message.prohibit_head.insert(codepoint);
    }
    for (const uint32_t codepoint :
         DecodeUtf8(StringAttribute(tag, "foot"))) {
      message.prohibit_foot.insert(codepoint);
    }
    RecordScriptBlock(&message, tag);
    return true;
  }
  if (command == "indent") {
    message.indent_pairs.clear();
    const std::vector<uint32_t> pairs =
        DecodeUtf8(StringAttribute(tag, "pair"));
    for (size_t index = 0; index + 1 < pairs.size(); index += 2) {
      message.indent_pairs[pairs[index]] = pairs[index + 1];
    }
    message.indent_range = static_cast<int>(NumberAttribute(tag, "range"));
    const Value* logical_range = Attribute(tag, "logicalrange");
    message.indent_logical_range =
        logical_range != nullptr && logical_range->ToString() != "0";
    const Value* nest = Attribute(tag, "nest");
    message.indent_nest = nest != nullptr && nest->ToString() != "0";
    RecordScriptBlock(&message, tag);
    return true;
  }
  if (command == "indentmodify") {
    const Value* unindent = Attribute(tag, "unindent");
    if (unindent != nullptr) {
      const int count = static_cast<int>(unindent->ToNumber());
      if (count < 0) {
        message.active_indent_closers.clear();
        message.active_indent_offsets.clear();
      } else {
        for (int index = 0;
             index < count && !message.active_indent_closers.empty();
             ++index) {
          message.active_indent_closers.pop_back();
          message.active_indent_offsets.pop_back();
        }
      }
    }
    RecordScriptBlock(&message, tag);
    return true;
  }
  if (command == "scetween") {
    const auto kind = ParsePresetKind(StringAttribute(tag, "type"));
    if (!kind.has_value()) return true;
    const std::string mode = Lower(StringAttribute(tag, "mode"));
    auto& preset = message.presets[static_cast<size_t>(*kind)];
    if (mode == "init") {
      preset.clear();
      return true;
    }
    if (mode != "add") return true;

    std::string parameter = Lower(StringAttribute(tag, "param"));
    TweenInfo info;
    if (parameter.rfind("entire", 0) == 0) {
      info.entire = true;
      parameter.erase(0, 6);
    }
    if (parameter == "left") info.property = TweenProperty::kLeft;
    else if (parameter == "top") info.property = TweenProperty::kTop;
    else if (parameter == "alpha") info.property = TweenProperty::kAlpha;
    else if (parameter == "xscale") info.property = TweenProperty::kScaleX;
    else if (parameter == "yscale") info.property = TweenProperty::kScaleY;
    else if (parameter == "rotate") info.property = TweenProperty::kRotate;
    else return true;
    info.easing = StringAttribute(tag, "ease");
    info.difference = NumberAttribute(tag, "diff");
    if (info.property == TweenProperty::kAlpha) {
      info.difference /= 255.0;
    } else if (info.property == TweenProperty::kScaleX ||
               info.property == TweenProperty::kScaleY) {
      info.difference /= 100.0;
    }
    const double duration = Attribute(tag, "time") != nullptr
                                ? NumberAttribute(tag, "time")
                                : NumberAttribute(tag, "msec");
    info.duration_ms = static_cast<uint64_t>(std::max(0.0, duration));
    info.delay_ms = static_cast<uint64_t>(
        std::max(0.0, NumberAttribute(tag, "delay")));
    info.random_delay = Attribute(tag, "randomdelay") != nullptr &&
                        Attribute(tag, "randomdelay")->ToBoolean();
    info.outgoing = *kind == TweenPresetKind::kOut ||
                    *kind == TweenPresetKind::kHide ||
                    *kind == TweenPresetKind::kBacklogDownOut ||
                    *kind == TweenPresetKind::kBacklogUpOut;
    preset.push_back(std::move(info));
    return true;
  }
  if (command == "fontinit") {
    message.style = default_style_;
    message.font_stack.clear();
    EnsureSurface(&message, true);
    if (Attribute(tag, "__aether_restore_font_state") == nullptr) {
      RecordScriptBlock(&message, tag);
    }
    if (changed_id != nullptr) *changed_id = message.surface.id;
    return true;
  }
  if (command == "font") {
    const Value* stack = Attribute(tag, "stack");
    if (stack == nullptr || stack->ToBoolean()) {
      message.font_stack.push_back(message.style);
    }
    ApplyStyle(&message.style, tag);
    EnsureSurface(&message, true);
    if (Attribute(tag, "__aether_restore_font_state") == nullptr) {
      RecordScriptBlock(&message, tag);
    }
    if (changed_id != nullptr) *changed_id = message.surface.id;
    return true;
  }
  if (command == "/font") {
    if (!message.font_stack.empty()) {
      message.style = message.font_stack.back();
      message.font_stack.pop_back();
      EnsureSurface(&message, true);
    }
    if (Attribute(tag, "__aether_restore_font_state") == nullptr) {
      RecordScriptBlock(&message, tag);
    }
    if (changed_id != nullptr) *changed_id = message.surface.id;
    return true;
  }
  if (command == "rp") {
    const bool add_to_backlog = Attribute(tag, "backlog") == nullptr ||
                                Attribute(tag, "backlog")->ToString() != "0";
    if (add_to_backlog && write_backlog_) {
      AddBacklogPage(message, variables);
    }
    FinishTweens(&message);
    message.pending_glyph_ids.clear();
    message.pending_block_ids.clear();
    const auto& out =
        message.presets[static_cast<size_t>(TweenPresetKind::kOut)];
    if (out.empty()) {
      ClearMessage(&message);
    } else {
      std::vector<uint64_t> glyph_ids;
      std::vector<uint64_t> block_ids;
      for (GlyphState& glyph : message.glyphs) {
        if (glyph.retiring) continue;
        glyph.retiring = true;
        glyph_ids.push_back(glyph.id);
      }
      for (BlockState& block : message.blocks) {
        if (block.retiring) continue;
        block.retiring = true;
        block_ids.push_back(block.id);
      }
      ApplyPreset(&message, TweenPresetKind::kOut, glyph_ids, block_ids);
      message.cursor_x = message.active_indent_offsets.empty()
                             ? 0
                             : message.active_indent_offsets.back();
      message.cursor_y = 0;
      message.line_character_count = 0;
      message.logical_character_count = 0;
      message.line_block_count =
          message.active_indent_offsets.empty() ? 0u : 1u;
      RemoveRetiredVisuals(&message);
      RebuildSurface(&message);
      message.current_width = message.cursor_x;
      message.current_height = 0;
      message.script_blocks.clear();
    }
    if (changed_id != nullptr) *changed_id = message.surface.id;
    return true;
  }
  if (command == "locate") {
    if (Attribute(tag, "x") != nullptr || Attribute(tag, "left") != nullptr) {
      message.cursor_x = Attribute(tag, "x") != nullptr
                             ? NumberAttribute(tag, "x")
                             : NumberAttribute(tag, "left");
    }
    if (Attribute(tag, "y") != nullptr || Attribute(tag, "top") != nullptr) {
      message.cursor_y = Attribute(tag, "y") != nullptr
                             ? NumberAttribute(tag, "y")
                             : NumberAttribute(tag, "top");
    }
    message.current_width = std::max(message.current_width, message.cursor_x);
    message.current_height = std::max(message.current_height, message.cursor_y);
    return true;
  }
  if (command == "voice" || command == "/voice") {
    // Sound playback is owned by ArtemisAudioEngine. CArtemis nevertheless
    // appends both inline tags to the current CScriptBlock list so CBackLog
    // can rebuild the span as a PlayVoice link.
    RecordScriptBlock(&message, tag);
    return true;
  }
  if (command == "ruby") {
    if (!message.ruby_active) {
      message.ruby_active = true;
      message.ruby_base.clear();
      message.ruby_text = StringAttribute(tag, "text");
    }
    RecordScriptBlock(&message, tag);
    return true;
  }
  if (command == "/ruby") {
    if (message.ruby_active) {
      const std::string base = std::move(message.ruby_base);
      const std::string ruby = std::move(message.ruby_text);
      message.ruby_active = false;
      if (!PrintRuby(&message, base, ruby, error)) return false;
      if (changed_id != nullptr) *changed_id = message.surface.id;
    }
    RecordScriptBlock(&message, tag);
    return true;
  }
  std::string text;
  if (command == "rt") {
    text = "\n";
  } else {
    text = StringAttribute(tag, "data");
    if (text.empty()) {
      for (const Value& positional : tag.positional) text += positional.ToString();
    }
  }
  if (message.ruby_active) {
    message.ruby_base += text;
    RecordScriptBlock(&message, tag);
    return true;
  }
  if (!Print(&message, text, error)) return false;
  RecordScriptBlock(&message, tag);
  if (changed_id != nullptr) *changed_id = message.surface.id;
  return true;
}

std::vector<std::string> ArtemisTextRenderer::Update(uint32_t delta_ms) {
  tween_clock_ms_ += delta_ms;
  std::vector<std::string> changed;
  for (auto& item : messages_) {
    MessageState& message = item.second;
    bool surface_changed = false;
    for (LinkState& link : message.links) {
      if (!link.color_link ||
          (link.hover_count == 0 && link.emphasis_alpha <= 0)) {
        continue;
      }
      double remaining = static_cast<double>(delta_ms) / 1000.0;
      const double previous_alpha = link.emphasis_alpha;
      while (remaining > 0) {
        const double target = link.emphasis_direction > 0 ? 0.5 : 0.0;
        const double distance = std::abs(target - link.emphasis_alpha);
        if (distance > remaining) {
          link.emphasis_alpha +=
              static_cast<double>(link.emphasis_direction) * remaining;
          remaining = 0;
          break;
        }
        link.emphasis_alpha = target;
        remaining -= distance;
        if (link.emphasis_direction > 0) {
          link.emphasis_direction = -1;
        } else if (link.hover_count > 0) {
          link.emphasis_direction = 1;
        } else {
          break;
        }
        // A zero-distance boundary can otherwise spin when delta_ms lands
        // exactly at a half-cycle.
        if (distance == 0 && remaining > 0) {
          const double nudge = std::min(remaining, 1e-9);
          link.emphasis_alpha +=
              static_cast<double>(link.emphasis_direction) * nudge;
          remaining -= nudge;
        }
      }
      surface_changed =
          surface_changed || link.emphasis_alpha != previous_alpha;
    }
    for (auto iterator = message.tweens.begin();
         iterator != message.tweens.end();) {
      VisualState* visual = nullptr;
      if (iterator->entire) {
        const auto found = std::find_if(
            message.blocks.begin(), message.blocks.end(),
            [&](const BlockState& block) {
              return block.id == iterator->target_id;
            });
        if (found != message.blocks.end()) visual = &found->visual;
      } else {
        const auto found = std::find_if(
            message.glyphs.begin(), message.glyphs.end(),
            [&](const GlyphState& glyph) {
              return glyph.id == iterator->target_id;
            });
        if (found != message.glyphs.end()) visual = &found->visual;
      }
      if (visual == nullptr) {
        iterator = message.tweens.erase(iterator);
        continue;
      }
      if (tween_clock_ms_ < iterator->start_ms) {
        ++iterator;
        continue;
      }
      const double progress = iterator->duration_ms == 0
                                  ? 1.0
                                  : std::clamp(
                                        static_cast<double>(
                                            tween_clock_ms_ -
                                            iterator->start_ms) /
                                            iterator->duration_ms,
                                        0.0, 1.0);
      SetProperty(visual, iterator->property,
                  iterator->from + (iterator->to - iterator->from) *
                                       Ease(progress, iterator->easing));
      surface_changed = true;
      if (progress >= 1.0) {
        iterator = message.tweens.erase(iterator);
      } else {
        ++iterator;
      }
    }
    const size_t glyph_count = message.glyphs.size();
    const size_t block_count = message.blocks.size();
    RemoveRetiredVisuals(&message);
    surface_changed = surface_changed || glyph_count != message.glyphs.size() ||
                      block_count != message.blocks.size();
    if (surface_changed) {
      RebuildSurface(&message);
      changed.push_back(message.surface.id);
    }
  }
  for (auto iterator = backlog_transition_messages_.begin();
       iterator != backlog_transition_messages_.end();) {
    const auto message = messages_.find(*iterator);
    if (message != messages_.end() && !message->second.tweens.empty()) {
      ++iterator;
      continue;
    }
    const std::string id = *iterator;
    if (message != messages_.end()) messages_.erase(message);
    iterator = backlog_transition_messages_.erase(iterator);
    // The renderer uses a missing changed surface as a signal to prune the
    // corresponding transient message layer.
    changed.push_back(id);
  }
  return changed;
}

const ArtemisMessageSurface* ArtemisTextRenderer::FindSurface(
    const std::string& id) const {
  const auto found = messages_.find(id);
  return found != messages_.end() ? &found->second.surface : nullptr;
}

bool ArtemisTextRenderer::GetContentSize(const std::string& id, double* width,
                                        double* height) const {
  const auto found = messages_.find(id);
  if (found == messages_.end()) return false;
  if (width != nullptr) *width = found->second.current_width;
  if (height != nullptr) *height = found->second.current_height;
  return true;
}

std::optional<ArtemisWaitIconPlacement>
ArtemisTextRenderer::WaitIconPlacement(const std::string& id,
                                       double icon_width) const {
  const auto found = messages_.find(id.empty() ? "message" : id);
  if (found == messages_.end()) return std::nullopt;
  const MessageState& message = found->second;
  const BlockState* first = nullptr;
  const BlockState* last = nullptr;
  for (const uint64_t block_id : message.current_line_block_ids) {
    const auto block = std::find_if(message.blocks.begin(), message.blocks.end(),
        [&](const BlockState& candidate) {
          return candidate.id == block_id && !candidate.retiring;
        });
    if (block == message.blocks.end()) continue;
    if (first == nullptr) first = &*block;
    last = &*block;
  }
  ArtemisWaitIconPlacement placement;
  placement.visible = message.surface.visible;
  if (last == nullptr) {
    // SetWaitIcon creates an empty block when the current line is empty.
    placement.transform[4] = message.style.left - message.surface.left +
                             message.cursor_x;
    const double normal_top = message.style.space_top +
        message.style.ruby_size + message.style.ruby_shadow +
        message.style.ruby_outline * 2.0 + message.style.space_middle;
    placement.transform[5] = message.style.top - message.surface.top +
        std::max(0.0, message.cursor_y - message.style.size - normal_top);
    return placement;
  }
  // CTextLayer::SetWaitIcon appends to the last COneBlock. If it would
  // overflow, the first block hosts it one block-height below the line.
  const bool wrap = message.cursor_x +
      (message.style.hung ? 0 : icon_width) > message.style.width;
  const BlockState& block = wrap ? *first : *last;
  const double left = block.layout_left + block.alignment_shift +
                      (wrap ? 0 : block.layout_width);
  const double top = block.layout_top + (wrap ? block.layout_height : 0);
  const TextMatrix line_matrix = Multiply(
      Multiply(Translation(block.line_origin_x, block.line_origin_y),
               ScaleRotate(1, 1, block.line_rotation)),
      Translation(-block.line_origin_x, -block.line_origin_y));
  const TextMatrix matrix = Multiply(
      Translation(block.stage_left - message.surface.left,
                  block.stage_top - message.surface.top),
      Multiply(line_matrix,
          Multiply(Multiply(Translation(block.origin_x + block.visual.left,
                                        block.origin_y + block.visual.top),
                            ScaleRotate(block.visual.scale_x,
                                        block.visual.scale_y,
                                        block.visual.rotation)),
                   Translation(left - block.origin_x, top - block.origin_y))));
  placement.transform = {matrix.a, matrix.b, matrix.c, matrix.d,
                         matrix.tx, matrix.ty};
  placement.alpha = std::clamp(block.visual.alpha, 0.0, 1.0);
  return placement;
}

bool ArtemisTextRenderer::IsSurfaceLayered(const std::string& id) const {
  const auto found = messages_.find(id);
  return found != messages_.end() && found->second.layered;
}

std::vector<RuntimeTag> ArtemisTextRenderer::MessageScriptBlocks(
    const std::string& id) const {
  const std::string normalized = id.empty() ? "message" : id;
  const auto found = messages_.find(normalized);
  return found == messages_.end() ? std::vector<RuntimeTag>{}
                                 : found->second.script_blocks;
}

std::vector<std::string> ArtemisTextRenderer::SurfaceIdsUnder(
    const std::string& id) const {
  std::vector<std::string> result;
  for (const auto& item : messages_) {
    if (IsDescendant(item.first, id)) result.push_back(item.first);
  }
  std::sort(result.begin(), result.end());
  return result;
}

bool ArtemisTextRenderer::HasActiveTweens(const std::string& id) const {
  const auto found = messages_.find(id);
  return found != messages_.end() && !found->second.tweens.empty();
}

bool ArtemisTextRenderer::FinishActiveTweens(const std::string& id) {
  const auto found = messages_.find(id);
  if (found == messages_.end() || found->second.tweens.empty()) return false;
  FinishTweens(&found->second);
  RebuildSurface(&found->second);
  return true;
}

std::optional<ArtemisTextLinkHit> ArtemisTextRenderer::FindLink(
    const std::string& id, double x, double y) const {
  if (!links_enabled_) return std::nullopt;
  const auto message_iterator = messages_.find(id);
  if (message_iterator == messages_.end()) return std::nullopt;
  const MessageState& message = message_iterator->second;
  for (auto glyph = message.glyphs.rbegin(); glyph != message.glyphs.rend();
       ++glyph) {
    if (glyph->link_id == 0 || glyph->retiring || !glyph->raster.image ||
        !glyph->raster.image->valid()) {
      continue;
    }
    const auto block = std::find_if(
        message.blocks.begin(), message.blocks.end(),
        [&](const BlockState& candidate) {
          return candidate.id == glyph->block_id;
        });
    if (block == message.blocks.end() || block->retiring) continue;
    const TextMatrix line_matrix = Multiply(
        Multiply(Translation(block->line_origin_x, block->line_origin_y),
                 ScaleRotate(1, 1, block->line_rotation)),
        Translation(-block->line_origin_x, -block->line_origin_y));
    const double glyph_anchor_x = glyph->raster.image->width * 0.5;
    const double glyph_anchor_y = glyph->raster.image->height * 0.5;
    const TextMatrix glyph_matrix = Multiply(
        Multiply(
            Translation(glyph->raster.left + glyph->visual.left +
                            glyph_anchor_x,
                        glyph->raster.top + glyph->visual.top +
                            glyph_anchor_y),
            ScaleRotate(glyph->visual.scale_x, glyph->visual.scale_y,
                        glyph->visual.rotation)),
        Translation(-glyph_anchor_x, -glyph_anchor_y));
    const TextMatrix matrix = Multiply(
        line_matrix,
        Multiply(
            Multiply(Translation(block->origin_x + block->visual.left,
                                 block->origin_y + block->visual.top),
                     ScaleRotate(block->visual.scale_x, block->visual.scale_y,
                                 block->visual.rotation)),
            Multiply(Translation(-block->origin_x, -block->origin_y),
                     glyph_matrix)));
    TextMatrix inverse;
    if (!Invert(matrix, &inverse)) continue;
    const auto point = Transform(inverse, x, y);
    if (point.first < 0 || point.second < 0 ||
        point.first >= glyph->raster.image->width ||
        point.second >= glyph->raster.image->height) {
      continue;
    }
    const auto link = std::find_if(
        message.links.begin(), message.links.end(),
        [&](const LinkState& candidate) {
          return candidate.id == glyph->link_id;
        });
    if (link != message.links.end()) {
      return ArtemisTextLinkHit{link->id, link->event};
    }
  }
  return std::nullopt;
}

bool ArtemisTextRenderer::SetLinkHovered(uint64_t id, bool hovered) {
  for (auto& item : messages_) {
    MessageState& message = item.second;
    const auto link = std::find_if(
        message.links.begin(), message.links.end(),
        [&](const LinkState& candidate) { return candidate.id == id; });
    if (link == message.links.end()) continue;
    if (hovered) {
      ++link->hover_count;
      if (link->hover_count == 1 && link->emphasis_alpha <= 0) {
        link->emphasis_direction = 1;
      }
    } else if (link->hover_count > 0) {
      --link->hover_count;
    }
    return link->color_link;
  }
  return false;
}

void ArtemisTextRenderer::DeleteSurfaceTree(const std::string& id) {
  for (auto& item : messages_) {
    if (!IsDescendant(item.first, id)) continue;
    // CLayerSet::Delete removes the staged surface, but CLua's named
    // CTextLayer registry keeps the layer's font/layout configuration.  The
    // commercial UI templates initialize those named text layers once,
    // delete their visual parent, and later chgmsg back to the same IDs
    // without reissuing fontinit/font.  Drop the rendered contents while
    // retaining that configuration so the next selection rebuilds the layer
    // with its authored geometry and colors.
    ClearMessage(&item.second);
  }
}

void ArtemisTextRenderer::RenameSurfaceTree(const std::string& id,
                                            const std::string& to) {
  if (id.empty() || to.empty() || id == to) return;
  const auto renamed = [&](const std::string& value) {
    return IsDescendant(value, id) ? to + value.substr(id.size()) : value;
  };
  std::vector<std::pair<std::string, MessageState>> moved;
  for (auto iterator = messages_.begin(); iterator != messages_.end();) {
    if (!IsDescendant(iterator->first, id)) {
      ++iterator;
      continue;
    }
    std::string next = renamed(iterator->first);
    MessageState message = std::move(iterator->second);
    iterator = messages_.erase(iterator);
    message.surface.id = next;
    moved.emplace_back(std::move(next), std::move(message));
  }
  for (auto& item : moved) {
    messages_.insert_or_assign(std::move(item.first), std::move(item.second));
  }
  current_message_ = renamed(current_message_);
  for (std::string& message : message_stack_) message = renamed(message);
}

void ArtemisTextRenderer::Clear() {
  messages_.clear();
  message_stack_.clear();
  backlog_.clear();
  backlog_include_font_ = true;
  backlog_allowed_ = false;
  write_backlog_ = true;
  backlog_layer_id_.clear();
  backlog_bound_ = false;
  backlog_displayed_page_min_ = -1;
  backlog_displayed_page_max_ = -1;
  backlog_current_page_ = -1;
  backlog_scroll_max_ = 0;
  backlog_scroll_top_ = 0;
  backlog_view_height_ = 0;
  backlog_margin_top_ = 0;
  backlog_margin_middle_ = 0;
  backlog_margin_bottom_ = 0;
  backlog_incoming_preset_.reset();
  backlog_transition_messages_.clear();
  next_backlog_transition_id_ = 1;
  links_enabled_ = true;
  next_link_id_ = 1;
  current_message_.clear();
}

}  // namespace aetherinternal::artemis::runtime
