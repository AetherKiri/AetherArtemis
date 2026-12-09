#include "ImageDecoder.h"

#include <algorithm>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include <jpeglib.h>
#include <png.h>

namespace aetherinternal::artemis::runtime {
namespace {

void SetError(std::string* error, std::string message) {
  if (error != nullptr) *error = std::move(message);
}

bool IsPng(const uint8_t* data, size_t size) {
  return size >= 8u && png_sig_cmp(const_cast<png_bytep>(data), 0, 8) == 0;
}

bool IsPsd(const uint8_t* data, size_t size) {
  return size >= 4u && std::memcmp(data, "8BPS", 4u) == 0;
}

class PsdReader {
 public:
  PsdReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

  bool Skip(size_t count) {
    if (count > size_ - position_) return false;
    position_ += count;
    return true;
  }

  bool ReadU8(uint8_t* value) {
    if (position_ == size_) return false;
    *value = data_[position_++];
    return true;
  }

  bool ReadBe16(uint16_t* value) {
    if (size_ - position_ < 2u) return false;
    *value = static_cast<uint16_t>(
        (static_cast<uint16_t>(data_[position_]) << 8u) |
        static_cast<uint16_t>(data_[position_ + 1u]));
    position_ += 2u;
    return true;
  }

  bool ReadBe32(uint32_t* value) {
    if (size_ - position_ < 4u) return false;
    *value = (static_cast<uint32_t>(data_[position_]) << 24u) |
             (static_cast<uint32_t>(data_[position_ + 1u]) << 16u) |
             (static_cast<uint32_t>(data_[position_ + 2u]) << 8u) |
             static_cast<uint32_t>(data_[position_ + 3u]);
    position_ += 4u;
    return true;
  }

  const uint8_t* current() const { return data_ + position_; }
  size_t remaining() const { return size_ - position_; }

 private:
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  size_t position_ = 0;
};

bool DecodePackBitsRow(const uint8_t* encoded, size_t encoded_size,
                       uint32_t width, uint8_t channel, RgbaImage* output,
                       size_t row) {
  size_t input = 0;
  uint32_t x = 0;
  while (input < encoded_size) {
    const int control =
        static_cast<int>(static_cast<int8_t>(encoded[input++]));
    if (control >= 0) {
      const size_t count = static_cast<size_t>(control) + 1u;
      if (count > encoded_size - input || count > width - x) return false;
      for (size_t index = 0; index < count; ++index) {
        output->pixels[(row * width + x++) * 4u + channel] =
            encoded[input++];
      }
    } else if (control != -128) {
      if (input == encoded_size) return false;
      const uint32_t count = static_cast<uint32_t>(1 - control);
      if (count > width - x) return false;
      const uint8_t value = encoded[input++];
      for (uint32_t index = 0; index < count; ++index) {
        output->pixels[(row * width + x++) * 4u + channel] = value;
      }
    }
  }
  return x == width;
}

bool DecodePsd(const uint8_t* data, size_t size, RgbaImage* output,
               std::string* error) {
  PsdReader reader(data, size);
  if (!reader.Skip(12u)) {
    SetError(error, "truncated PSD header");
    return false;
  }

  uint16_t channels = 0;
  uint32_t height = 0;
  uint32_t width = 0;
  uint16_t depth = 0;
  uint16_t color_mode = 0;
  if (!reader.ReadBe16(&channels) || !reader.ReadBe32(&height) ||
      !reader.ReadBe32(&width) || !reader.ReadBe16(&depth) ||
      !reader.ReadBe16(&color_mode)) {
    SetError(error, "truncated PSD image header");
    return false;
  }
  // CPsdLoader::Load accepts precisely RGB/RGBA 8-bit composite images.
  if ((channels != 3u && channels != 4u) || depth != 8u ||
      color_mode != 3u) {
    SetError(error, "unsupported Artemis PSD color format");
    return false;
  }
  if (width == 0u || height == 0u ||
      static_cast<uint64_t>(width) * height >
          std::numeric_limits<size_t>::max() / 4u) {
    SetError(error, "PSD dimensions exceed process limits");
    return false;
  }

  for (int section = 0; section < 3; ++section) {
    uint32_t section_size = 0;
    if (!reader.ReadBe32(&section_size) || !reader.Skip(section_size)) {
      SetError(error, "truncated PSD metadata section");
      return false;
    }
  }

  uint16_t compression = 0;
  if (!reader.ReadBe16(&compression) || compression > 1u) {
    SetError(error, "unsupported Artemis PSD compression");
    return false;
  }

  const size_t pixel_count = static_cast<size_t>(width) * height;
  output->width = width;
  output->height = height;
  output->pixels.assign(pixel_count * 4u, 0u);

  if (compression == 0u) {
    if (pixel_count > std::numeric_limits<size_t>::max() / channels ||
        reader.remaining() < pixel_count * channels) {
      SetError(error, "truncated raw PSD image data");
      *output = {};
      return false;
    }
    const uint8_t* planar = reader.current();
    for (uint16_t channel = 0; channel < channels; ++channel) {
      const uint8_t* source = planar + pixel_count * channel;
      for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
        output->pixels[pixel * 4u + channel] = source[pixel];
      }
    }
  } else {
    const size_t row_count = static_cast<size_t>(channels) * height;
    if (row_count > std::numeric_limits<size_t>::max() / 2u) {
      SetError(error, "PSD row table exceeds process limits");
      *output = {};
      return false;
    }
    std::vector<uint16_t> row_sizes(row_count);
    for (uint16_t& row_size : row_sizes) {
      if (!reader.ReadBe16(&row_size)) {
        SetError(error, "truncated PSD row table");
        *output = {};
        return false;
      }
    }
    size_t row_index = 0;
    for (uint16_t channel = 0; channel < channels; ++channel) {
      for (uint32_t row = 0; row < height; ++row, ++row_index) {
        const size_t encoded_size = row_sizes[row_index];
        if (reader.remaining() < encoded_size ||
            !DecodePackBitsRow(reader.current(), encoded_size, width,
                               static_cast<uint8_t>(channel), output, row) ||
            !reader.Skip(encoded_size)) {
          SetError(error, "invalid PackBits PSD image row");
          *output = {};
          return false;
        }
      }
    }
  }

  if (channels == 3u) {
    for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
      output->pixels[pixel * 4u + 3u] = 255u;
    }
    return true;
  }

  bool has_nonzero_alpha = false;
  for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
    uint8_t* rgba = output->pixels.data() + pixel * 4u;
    const int alpha = rgba[3];
    if (alpha == 0) continue;
    has_nonzero_alpha = true;
    if (alpha == 255) continue;
    // Photoshop's merged RGB channels use white-matte transparency.  This is
    // the same integer unmatting formula in CPsdLoader::Load.
    for (size_t channel = 0; channel < 3u; ++channel) {
      const int correction =
          (static_cast<int>(rgba[channel]) - 255) * 256 / alpha;
      rgba[channel] =
          static_cast<uint8_t>(std::max(0, 255 + correction));
    }
  }
  // Native Artemis treats an all-zero fourth plane as a missing alpha plane.
  if (!has_nonzero_alpha) {
    for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
      output->pixels[pixel * 4u + 3u] = 255u;
    }
  }
  return true;
}

bool DecodePng(const uint8_t* data, size_t size, RgbaImage* output,
               std::string* error) {
  png_image image{};
  image.version = PNG_IMAGE_VERSION;
  if (!png_image_begin_read_from_memory(&image, data, size)) {
    SetError(error, image.message);
    return false;
  }
  image.format = PNG_FORMAT_RGBA;
  const png_alloc_size_t bytes = PNG_IMAGE_SIZE(image);
  if (image.width == 0 || image.height == 0 ||
      bytes > std::numeric_limits<size_t>::max()) {
    png_image_free(&image);
    SetError(error, "PNG dimensions exceed process limits");
    return false;
  }
  output->width = image.width;
  output->height = image.height;
  output->pixels.resize(static_cast<size_t>(bytes));
  if (!png_image_finish_read(&image, nullptr, output->pixels.data(), 0, nullptr)) {
    SetError(error, image.message);
    png_image_free(&image);
    *output = {};
    return false;
  }
  png_image_free(&image);
  return true;
}

struct JpegErrorManager {
  jpeg_error_mgr base{};
  std::jmp_buf jump{};
  char message[JMSG_LENGTH_MAX]{};
};

void JpegErrorExit(j_common_ptr info) {
  auto* manager = reinterpret_cast<JpegErrorManager*>(info->err);
  (*info->err->format_message)(info, manager->message);
  std::longjmp(manager->jump, 1);
}

bool DecodeJpeg(const uint8_t* data, size_t size, RgbaImage* output,
                std::string* error) {
  jpeg_decompress_struct decoder{};
  JpegErrorManager manager{};
  decoder.err = jpeg_std_error(&manager.base);
  manager.base.error_exit = JpegErrorExit;
  if (setjmp(manager.jump) != 0) {
    jpeg_destroy_decompress(&decoder);
    SetError(error, manager.message);
    *output = {};
    return false;
  }
  jpeg_create_decompress(&decoder);
  jpeg_mem_src(&decoder, data, static_cast<unsigned long>(size));
  jpeg_read_header(&decoder, TRUE);
  decoder.out_color_space = JCS_RGB;
  jpeg_start_decompress(&decoder);
  if (decoder.output_width == 0 || decoder.output_height == 0 ||
      static_cast<uint64_t>(decoder.output_width) * decoder.output_height * 4u >
          std::numeric_limits<size_t>::max()) {
    jpeg_destroy_decompress(&decoder);
    SetError(error, "JPEG dimensions exceed process limits");
    return false;
  }
  output->width = decoder.output_width;
  output->height = decoder.output_height;
  output->pixels.resize(static_cast<size_t>(output->width) * output->height * 4u);
  std::vector<uint8_t> row(static_cast<size_t>(output->width) * 3u);
  while (decoder.output_scanline < decoder.output_height) {
    JSAMPROW row_pointer = row.data();
    jpeg_read_scanlines(&decoder, &row_pointer, 1);
    const size_t y = decoder.output_scanline - 1u;
    uint8_t* destination = output->pixels.data() + y * output->width * 4u;
    for (uint32_t x = 0; x < output->width; ++x) {
      destination[x * 4u + 0u] = row[x * 3u + 0u];
      destination[x * 4u + 1u] = row[x * 3u + 1u];
      destination[x * 4u + 2u] = row[x * 3u + 2u];
      destination[x * 4u + 3u] = 255;
    }
  }
  jpeg_finish_decompress(&decoder);
  jpeg_destroy_decompress(&decoder);
  return true;
}

}  // namespace

bool ImageDecoder::Decode(const uint8_t* data, size_t size,
                          const std::string& path_hint, RgbaImage* output,
                          std::string* error) {
  if (error != nullptr) error->clear();
  if (output == nullptr || data == nullptr || size == 0) {
    SetError(error, "invalid encoded image input");
    return false;
  }
  *output = {};
  bool decoded = false;
  if (IsPng(data, size)) {
    decoded = DecodePng(data, size, output, error);
  } else if (IsPsd(data, size)) {
    decoded = DecodePsd(data, size, output, error);
  } else if (size >= 2u && data[0] == 0xffu && data[1] == 0xd8u) {
    decoded = DecodeJpeg(data, size, output, error);
  } else {
    SetError(error, "unsupported Artemis image format: " + path_hint);
    return false;
  }
  if (decoded) output->AnalyzeAlpha();
  return decoded;
}

}  // namespace aetherinternal::artemis::runtime
