#include "Sha1.h"

#include <algorithm>
#include <cstring>

namespace aetherinternal::artemis::storage {
namespace {

uint32_t RotateLeft(uint32_t value, uint32_t count) {
  return (value << count) | (value >> (32u - count));
}

uint32_t ReadBigEndian32(const uint8_t* value) {
  return (static_cast<uint32_t>(value[0]) << 24u) |
         (static_cast<uint32_t>(value[1]) << 16u) |
         (static_cast<uint32_t>(value[2]) << 8u) |
         static_cast<uint32_t>(value[3]);
}

void WriteBigEndian32(uint32_t value, uint8_t* output) {
  output[0] = static_cast<uint8_t>(value >> 24u);
  output[1] = static_cast<uint8_t>(value >> 16u);
  output[2] = static_cast<uint8_t>(value >> 8u);
  output[3] = static_cast<uint8_t>(value);
}

}  // namespace

Sha1::Sha1()
    : state_{0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u,
             0xc3d2e1f0u} {}

void Sha1::ProcessBlock(const uint8_t* block) {
  uint32_t words[80]{};
  for (size_t i = 0; i < 16; ++i) {
    words[i] = ReadBigEndian32(block + i * 4u);
  }
  for (size_t i = 16; i < 80; ++i) {
    words[i] = RotateLeft(words[i - 3] ^ words[i - 8] ^ words[i - 14] ^
                              words[i - 16],
                          1);
  }

  uint32_t a = state_[0];
  uint32_t b = state_[1];
  uint32_t c = state_[2];
  uint32_t d = state_[3];
  uint32_t e = state_[4];
  for (size_t i = 0; i < 80; ++i) {
    uint32_t function = 0;
    uint32_t constant = 0;
    if (i < 20) {
      function = (b & c) | ((~b) & d);
      constant = 0x5a827999u;
    } else if (i < 40) {
      function = b ^ c ^ d;
      constant = 0x6ed9eba1u;
    } else if (i < 60) {
      function = (b & c) | (b & d) | (c & d);
      constant = 0x8f1bbcdcu;
    } else {
      function = b ^ c ^ d;
      constant = 0xca62c1d6u;
    }
    const uint32_t next = RotateLeft(a, 5) + function + e + constant + words[i];
    e = d;
    d = c;
    c = RotateLeft(b, 30);
    b = a;
    a = next;
  }
  state_[0] += a;
  state_[1] += b;
  state_[2] += c;
  state_[3] += d;
  state_[4] += e;
}

void Sha1::Update(const void* data, size_t size) {
  if (finalized_ || size == 0) return;
  const auto* bytes = static_cast<const uint8_t*>(data);
  total_size_ += size;

  if (buffered_size_ != 0) {
    const size_t copied = std::min(size, buffer_.size() - buffered_size_);
    std::memcpy(buffer_.data() + buffered_size_, bytes, copied);
    buffered_size_ += copied;
    bytes += copied;
    size -= copied;
    if (buffered_size_ == buffer_.size()) {
      ProcessBlock(buffer_.data());
      buffered_size_ = 0;
    }
  }
  while (size >= buffer_.size()) {
    ProcessBlock(bytes);
    bytes += buffer_.size();
    size -= buffer_.size();
  }
  if (size != 0) {
    std::memcpy(buffer_.data(), bytes, size);
    buffered_size_ = size;
  }
}

std::array<uint8_t, 20> Sha1::Finalize() {
  if (!finalized_) {
    const uint64_t bit_count = total_size_ * 8u;
    buffer_[buffered_size_++] = 0x80u;
    if (buffered_size_ > 56u) {
      std::fill(buffer_.begin() + buffered_size_, buffer_.end(), 0u);
      ProcessBlock(buffer_.data());
      buffered_size_ = 0;
    }
    std::fill(buffer_.begin() + buffered_size_, buffer_.begin() + 56, 0u);
    for (size_t i = 0; i < 8; ++i) {
      buffer_[56u + i] =
          static_cast<uint8_t>(bit_count >> ((7u - i) * 8u));
    }
    ProcessBlock(buffer_.data());
    buffered_size_ = 0;
    finalized_ = true;
  }

  std::array<uint8_t, 20> result{};
  for (size_t i = 0; i < state_.size(); ++i) {
    WriteBigEndian32(state_[i], result.data() + i * 4u);
  }
  return result;
}

std::array<uint8_t, 20> ComputeSha1(const void* data, size_t size) {
  Sha1 sha1;
  sha1.Update(data, size);
  return sha1.Finalize();
}

}  // namespace aetherinternal::artemis::storage
