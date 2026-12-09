#ifndef AETHERARTEMIS_STORAGE_SHA1_H_
#define AETHERARTEMIS_STORAGE_SHA1_H_

#include <array>
#include <cstddef>
#include <cstdint>

namespace aetherinternal::artemis::storage {

class Sha1 {
 public:
  Sha1();

  void Update(const void* data, size_t size);
  std::array<uint8_t, 20> Finalize();

 private:
  void ProcessBlock(const uint8_t* block);

  std::array<uint32_t, 5> state_{};
  std::array<uint8_t, 64> buffer_{};
  uint64_t total_size_ = 0;
  size_t buffered_size_ = 0;
  bool finalized_ = false;
};

std::array<uint8_t, 20> ComputeSha1(const void* data, size_t size);

}  // namespace aetherinternal::artemis::storage

#endif  // AETHERARTEMIS_STORAGE_SHA1_H_
