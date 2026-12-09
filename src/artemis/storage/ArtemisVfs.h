#ifndef AETHERARTEMIS_STORAGE_ARTEMIS_VFS_H_
#define AETHERARTEMIS_STORAGE_ARTEMIS_VFS_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <ctime>
#include <unordered_map>
#include <vector>

#include "PfArchive.h"

namespace aetherinternal::artemis::storage {

class VfsStream {
 public:
  virtual ~VfsStream() = default;
  virtual uint64_t size() const = 0;
  virtual uint64_t position() const = 0;
  virtual bool Read(void* output, size_t requested_size, size_t* bytes_read,
                    PfError* error = nullptr) = 0;
  virtual bool Seek(int64_t offset, PfSeekOrigin origin,
                    PfError* error = nullptr) = 0;
};

class ArtemisVfs {
 public:
  // Installs a writable, highest-priority overlay. Writes remain Artemis
  // logical paths. Reads also accept native absolute paths contained by the
  // game or writable root, without exposing unrelated host files.
  void SetWritableRoot(const std::filesystem::path& writable_root);
  // Mirrors CArtemisPackFile::SetMagicPath. A non-empty path installs or
  // replaces an alias; an empty path removes it. Read paths in the form
  // ":alias/file" are expanded before normal VFS lookup.
  void SetMagicPath(const std::string& alias, const std::string& path);
  bool Mount(const std::filesystem::path& game_root,
             const PfArchiveOptions& options = {}, PfError* error = nullptr);

  const std::filesystem::path& root() const { return root_; }
  const std::filesystem::path& writable_root() const { return writable_root_; }
  const std::vector<std::shared_ptr<PfArchive>>& archives() const {
    return archives_;
  }

  // Expands an Artemis magic-path alias without touching the filesystem.
  // Callers that enumerate mounted archive entries need the resolved prefix,
  // while Open/ReadAll continue to accept the original aliased path.
  bool ResolvePath(const std::string& path, std::string* output) const;

  bool Exists(const std::string& path) const;
  std::unique_ptr<VfsStream> Open(const std::string& path,
                                  PfError* error = nullptr) const;
  bool ReadAll(const std::string& path, std::vector<uint8_t>* output,
               PfError* error = nullptr) const;
  bool WriteAll(const std::string& path, const void* data, size_t size,
                PfError* error = nullptr);
  bool WriteAll(const std::string& path, const std::vector<uint8_t>& data,
                PfError* error = nullptr) {
    return WriteAll(path, data.data(), data.size(), error);
  }
  bool Copy(const std::string& source, const std::string& destination,
            PfError* error = nullptr);
  bool Delete(const std::string& path, PfError* error = nullptr);
  bool LastWriteTime(const std::string& path, std::time_t* output,
                     PfError* error = nullptr) const;

 private:
  bool ResolveMagicPath(const std::string& path, std::string* output) const;
  std::filesystem::path ResolveAbsoluteReadPath(
      const std::string& path) const;
  std::filesystem::path ResolveLoosePath(const std::string& path) const;
  std::filesystem::path ResolveWritablePath(const std::string& path) const;

  std::filesystem::path root_;
  std::filesystem::path writable_root_;
  std::vector<std::shared_ptr<PfArchive>> archives_;
  std::unordered_map<std::string, std::string> magic_paths_;
};

}  // namespace aetherinternal::artemis::storage

#endif  // AETHERARTEMIS_STORAGE_ARTEMIS_VFS_H_
