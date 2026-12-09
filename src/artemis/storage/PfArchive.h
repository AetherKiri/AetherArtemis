#ifndef AETHERARTEMIS_STORAGE_PF_ARCHIVE_H_
#define AETHERARTEMIS_STORAGE_PF_ARCHIVE_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace aetherinternal::artemis::storage {

enum class PfVersion { kPf6, kPf8, kEvb };

enum class PfErrorCode {
  kNone,
  kIo,
  kUnsupportedVersion,
  kMalformedIndex,
  kUnsafePath,
  kDuplicatePath,
  kNotFound,
  kOutOfRange,
};

struct PfError {
  PfErrorCode code = PfErrorCode::kNone;
  std::string message;

  explicit operator bool() const { return code != PfErrorCode::kNone; }
};

struct PfArchiveOptions {
  uint64_t maximum_index_size = 512u * 1024u * 1024u;
  uint32_t maximum_entry_count = 4u * 1024u * 1024u;
  std::unordered_set<std::string> unencrypted_extensions = {"mp4", "flv"};
  std::function<std::string(const uint8_t*, size_t)> filename_decoder;
};

struct PfEntry {
  std::string path;
  std::string raw_name;
  uint64_t offset = 0;
  uint64_t size = 0;
  bool encrypted = false;
};

class PfEntryStream;

class PfArchive : public std::enable_shared_from_this<PfArchive> {
 public:
  static std::shared_ptr<PfArchive> Open(
      const std::filesystem::path& archive_path,
      const PfArchiveOptions& options = {}, PfError* error = nullptr);

  PfVersion version() const { return version_; }
  uint64_t archive_size() const { return archive_size_; }
  uint32_t index_size() const { return index_size_; }
  const std::array<uint8_t, 20>& encryption_key() const {
    return encryption_key_;
  }
  const std::vector<PfEntry>& entries() const { return entries_; }

  const PfEntry* Find(const std::string& path) const;
  std::unique_ptr<PfEntryStream> OpenFile(const std::string& path,
                                          PfError* error = nullptr);
  bool Read(const PfEntry& entry, uint64_t relative_offset, void* output,
            size_t requested_size, size_t* bytes_read,
            PfError* error = nullptr) const;
  bool ReadAll(const std::string& path, std::vector<uint8_t>* output,
               PfError* error = nullptr) const;

 private:
  PfArchive() = default;

  bool Initialize(const std::filesystem::path& archive_path,
                  const PfArchiveOptions& options, PfError* error);
  bool InitializeEvb(const PfArchiveOptions& options, PfError* error);

  PfVersion version_ = PfVersion::kPf6;
  uint64_t archive_size_ = 0;
  uint32_t index_size_ = 0;
  std::array<uint8_t, 20> encryption_key_{};
  std::vector<PfEntry> entries_;
  std::unordered_map<std::string, size_t> lookup_;
  mutable std::ifstream stream_;
  mutable std::mutex stream_mutex_;
};

enum class PfSeekOrigin { kBegin, kCurrent, kEnd };

class PfEntryStream {
 public:
  uint64_t size() const { return entry_.size; }
  uint64_t position() const { return position_; }

  bool Read(void* output, size_t requested_size, size_t* bytes_read,
            PfError* error = nullptr);
  bool Seek(int64_t offset, PfSeekOrigin origin, PfError* error = nullptr);

 private:
  friend class PfArchive;
  PfEntryStream(std::shared_ptr<const PfArchive> archive, PfEntry entry)
      : archive_(std::move(archive)), entry_(std::move(entry)) {}

  std::shared_ptr<const PfArchive> archive_;
  PfEntry entry_;
  uint64_t position_ = 0;
};

}  // namespace aetherinternal::artemis::storage

#endif  // AETHERARTEMIS_STORAGE_PF_ARCHIVE_H_
