#include "ArtemisVfs.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <limits>
#include <system_error>
#include <utility>

namespace aetherinternal::artemis::storage {
namespace {

void SetError(PfError* error, PfErrorCode code, std::string message) {
  if (error == nullptr) return;
  error->code = code;
  error->message = std::move(message);
}

void ClearError(PfError* error) {
  if (error == nullptr) return;
  error->code = PfErrorCode::kNone;
  error->message.clear();
}

bool NormalizeRelativePath(const std::string& input,
                           std::filesystem::path* output) {
  output->clear();
  std::string segment;
  auto flush = [&]() {
    if (segment.empty() || segment == ".") {
      segment.clear();
      return true;
    }
    if (segment == "..") return false;
    *output /= std::filesystem::u8path(segment);
    segment.clear();
    return true;
  };
  if (input.empty() || input.front() == '/' || input.front() == '\\') return false;
  for (const char c : input) {
    if (c == '\0') return false;
    if (c == '/' || c == '\\') {
      if (!flush()) return false;
    } else {
      segment.push_back(c);
    }
  }
  return flush() && !output->empty();
}

bool IsPfArchiveName(const std::filesystem::path& path) {
  std::string name = path.filename().string();
  std::transform(name.begin(), name.end(), name.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  const size_t marker = name.find(".pfs");
  if (marker == std::string::npos) return false;
  const size_t suffix = marker + 4u;
  if (suffix == name.size()) return true;
  if (name[suffix] != '.') return false;
  return std::all_of(name.begin() + static_cast<std::ptrdiff_t>(suffix + 1u),
                     name.end(), [](unsigned char c) {
                       return std::isalnum(c) != 0 || c == '-' || c == '_';
                     });
}

bool HasPfArchiveMagic(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  std::array<char, 3> magic{};
  if (!input.read(magic.data(), static_cast<std::streamsize>(magic.size()))) {
    return false;
  }
  return magic == std::array<char, 3>{'p', 'f', '6'} ||
         magic == std::array<char, 3>{'p', 'f', '8'};
}

bool IsVirtualPatch(const std::filesystem::path& path) {
  auto extension = path.extension().u8string();
  std::transform(extension.begin(), extension.end(), extension.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (extension != ".xp3") return false;
  std::ifstream input(path, std::ios::binary);
  std::array<char, 4> magic{};
  return input.read(magic.data(), magic.size()) &&
         magic == std::array<char, 4>{'E', 'V', 'B', 0};
}

class PfVfsStream final : public VfsStream {
 public:
  explicit PfVfsStream(std::unique_ptr<PfEntryStream> stream)
      : stream_(std::move(stream)) {}
  uint64_t size() const override { return stream_->size(); }
  uint64_t position() const override { return stream_->position(); }
  bool Read(void* output, size_t requested_size, size_t* bytes_read,
            PfError* error) override {
    return stream_->Read(output, requested_size, bytes_read, error);
  }
  bool Seek(int64_t offset, PfSeekOrigin origin, PfError* error) override {
    return stream_->Seek(offset, origin, error);
  }

 private:
  std::unique_ptr<PfEntryStream> stream_;
};

class LooseVfsStream final : public VfsStream {
 public:
  static std::unique_ptr<LooseVfsStream> Open(const std::filesystem::path& path,
                                              PfError* error) {
    auto result = std::unique_ptr<LooseVfsStream>(new LooseVfsStream());
    result->stream_.open(path, std::ios::binary);
    if (!result->stream_) {
      SetError(error, PfErrorCode::kIo,
               "unable to open loose Artemis file: " + path.string());
      return nullptr;
    }
    result->stream_.seekg(0, std::ios::end);
    const std::streamoff end = result->stream_.tellg();
    if (end < 0) {
      SetError(error, PfErrorCode::kIo,
               "unable to determine loose Artemis file size");
      return nullptr;
    }
    result->size_ = static_cast<uint64_t>(end);
    result->stream_.seekg(0, std::ios::beg);
    ClearError(error);
    return result;
  }

  uint64_t size() const override { return size_; }
  uint64_t position() const override { return position_; }

  bool Read(void* output, size_t requested_size, size_t* bytes_read,
            PfError* error) override {
    if (bytes_read == nullptr || (output == nullptr && requested_size != 0)) {
      SetError(error, PfErrorCode::kOutOfRange, "invalid loose file read arguments");
      return false;
    }
    *bytes_read = 0;
    const size_t read_size = static_cast<size_t>(std::min<uint64_t>(
        size_ - position_, static_cast<uint64_t>(requested_size)));
    if (read_size == 0) {
      ClearError(error);
      return true;
    }
    stream_.clear();
    stream_.seekg(static_cast<std::streamoff>(position_), std::ios::beg);
    stream_.read(static_cast<char*>(output), static_cast<std::streamsize>(read_size));
    if (static_cast<size_t>(stream_.gcount()) != read_size) {
      SetError(error, PfErrorCode::kIo, "short read from loose Artemis file");
      return false;
    }
    position_ += read_size;
    *bytes_read = read_size;
    ClearError(error);
    return true;
  }

  bool Seek(int64_t offset, PfSeekOrigin origin, PfError* error) override {
    uint64_t base = origin == PfSeekOrigin::kCurrent
                        ? position_
                        : (origin == PfSeekOrigin::kEnd ? size_ : 0u);
    uint64_t next = 0;
    if (offset < 0) {
      const uint64_t magnitude = static_cast<uint64_t>(-(offset + 1)) + 1u;
      if (magnitude > base) {
        SetError(error, PfErrorCode::kOutOfRange,
                 "loose file seek would move before start");
        return false;
      }
      next = base - magnitude;
    } else {
      if (static_cast<uint64_t>(offset) >
              std::numeric_limits<uint64_t>::max() - base ||
          (next = base + static_cast<uint64_t>(offset)) > size_) {
        SetError(error, PfErrorCode::kOutOfRange,
                 "loose file seek would move beyond end");
        return false;
      }
    }
    position_ = next;
    ClearError(error);
    return true;
  }

 private:
  LooseVfsStream() = default;
  std::ifstream stream_;
  uint64_t size_ = 0;
  uint64_t position_ = 0;
};

}  // namespace

void ArtemisVfs::SetWritableRoot(
    const std::filesystem::path& writable_root) {
  writable_root_.clear();
  if (writable_root.empty()) return;
  std::error_code error;
  auto absolute = std::filesystem::absolute(writable_root, error);
  if (error) return;
  std::filesystem::create_directories(absolute, error);
  if (error) return;
  writable_root_ = std::filesystem::weakly_canonical(absolute, error);
  if (error) writable_root_ = absolute.lexically_normal();
}

void ArtemisVfs::SetMagicPath(const std::string& alias,
                              const std::string& path) {
  if (path.empty()) {
    magic_paths_.erase(alias);
  } else {
    magic_paths_[alias] = path;
  }
}

bool ArtemisVfs::ResolveMagicPath(const std::string& path,
                                  std::string* output) const {
  if (output == nullptr) return false;
  if (path.empty() || path.front() != ':') {
    *output = path;
    return true;
  }

  // Both compatible engines scan from the byte after ':' to the first slash,
  // backslash, or NUL. The separator is kept and appended to the mapped base.
  size_t separator = 1;
  while (separator < path.size() && path[separator] != '/' &&
         path[separator] != '\\') {
    ++separator;
  }
  if (separator == 1) return false;
  const auto mapping = magic_paths_.find(path.substr(1, separator - 1));
  if (mapping == magic_paths_.end()) return false;
  *output = mapping->second + path.substr(separator);
  return true;
}

bool ArtemisVfs::ResolvePath(const std::string& path,
                             std::string* output) const {
  return ResolveMagicPath(path, output);
}

bool ArtemisVfs::Mount(const std::filesystem::path& game_root,
                       const PfArchiveOptions& options, PfError* error) {
  ClearError(error);
  archives_.clear();
  std::error_code filesystem_error;
  std::filesystem::path requested = std::filesystem::absolute(game_root, filesystem_error);
  if (filesystem_error) {
    SetError(error, PfErrorCode::kIo, "unable to resolve Artemis game path");
    return false;
  }

  std::vector<std::filesystem::path> archive_paths;
  std::filesystem::path patch;
  if (std::filesystem::is_regular_file(requested, filesystem_error) &&
      IsVirtualPatch(requested))
    requested = requested.parent_path();
  if (std::filesystem::is_regular_file(requested, filesystem_error)) {
    if (!IsPfArchiveName(requested) || !HasPfArchiveMagic(requested)) {
      SetError(error, PfErrorCode::kUnsupportedVersion,
               "Artemis game file is not a PF archive");
      return false;
    }
    root_ = requested.parent_path();
    archive_paths.push_back(requested);
  } else if (std::filesystem::is_directory(requested, filesystem_error)) {
    root_ = std::filesystem::weakly_canonical(requested, filesystem_error);
    if (filesystem_error) root_ = requested.lexically_normal();
    for (std::filesystem::directory_iterator iterator(root_, filesystem_error), end;
         !filesystem_error && iterator != end; iterator.increment(filesystem_error)) {
      if (!iterator->is_regular_file(filesystem_error)) continue;
      if (IsVirtualPatch(iterator->path())) {
        if (!patch.empty()) {
          SetError(error, PfErrorCode::kDuplicatePath, "Multiple Artemis virtual patches");
          return false;
        }
        patch = iterator->path();
      } else if (IsPfArchiveName(iterator->path()) &&
          HasPfArchiveMagic(iterator->path())) {
        archive_paths.push_back(iterator->path());
      }
    }
    if (filesystem_error) {
      SetError(error, PfErrorCode::kIo,
               "unable to enumerate Artemis game directory");
      return false;
    }
  } else {
    SetError(error, PfErrorCode::kNotFound,
             "Artemis game root does not exist or is not accessible");
    return false;
  }

  std::sort(archive_paths.begin(), archive_paths.end());
  // The virtual files overlay the base game and numbered PF updates.
  if (!patch.empty() && !archive_paths.empty()) archive_paths.push_back(patch);
  for (const auto& archive_path : archive_paths) {
    auto archive = PfArchive::Open(archive_path, options, error);
    if (archive == nullptr) return false;
    archives_.push_back(std::move(archive));
  }
  if (archives_.empty() && !Exists("system/first.iet")) {
    SetError(error, PfErrorCode::kNotFound,
             "Artemis root has neither PF archives nor system/first.iet");
    return false;
  }
  ClearError(error);
  return true;
}

std::filesystem::path ArtemisVfs::ResolveLoosePath(const std::string& path) const {
  std::filesystem::path relative;
  if (root_.empty() || !NormalizeRelativePath(path, &relative)) return {};
  std::error_code error;
  const std::filesystem::path candidate =
      std::filesystem::weakly_canonical(root_ / relative, error);
  if (error) return {};
  const auto root_text = root_.lexically_normal().generic_u8string();
  const auto candidate_text = candidate.lexically_normal().generic_u8string();
  if (candidate_text != root_text &&
      (candidate_text.size() <= root_text.size() ||
       candidate_text.compare(0, root_text.size(), root_text) != 0 ||
       candidate_text[root_text.size()] != '/')) {
    return {};
  }
  return candidate;
}

std::filesystem::path ArtemisVfs::ResolveWritablePath(
    const std::string& path) const {
  std::filesystem::path relative;
  if (writable_root_.empty() || !NormalizeRelativePath(path, &relative)) {
    return {};
  }
  // NormalizeRelativePath rejects every parent component. A lexical join is
  // deliberate here: weakly_canonical would fail for a not-yet-created file.
  const auto candidate = (writable_root_ / relative).lexically_normal();
  const auto root_text = writable_root_.lexically_normal().generic_u8string();
  const auto candidate_text = candidate.generic_u8string();
  if (candidate_text.size() <= root_text.size() ||
      candidate_text.compare(0, root_text.size(), root_text) != 0 ||
      candidate_text[root_text.size()] != '/') {
    return {};
  }
  return candidate;
}

std::filesystem::path ArtemisVfs::ResolveAbsoluteReadPath(
    const std::string& path) const {
  std::filesystem::path candidate =
      std::filesystem::u8path(path).lexically_normal();
  if (!candidate.is_absolute()) return {};

  std::error_code error;
  candidate = std::filesystem::weakly_canonical(candidate, error);
  if (error) return {};
  const auto is_within = [&](const std::filesystem::path& root) {
    if (root.empty()) return false;
    std::error_code root_error;
    std::filesystem::path clean_root =
        std::filesystem::weakly_canonical(root, root_error);
    if (root_error) clean_root = root.lexically_normal();
    const std::filesystem::path relative =
        candidate.lexically_relative(clean_root);
    if (relative.empty() || relative.is_absolute()) return false;
    const std::string text = relative.generic_u8string();
    return text != ".." && text.rfind("../", 0) != 0;
  };
  return is_within(writable_root_) || is_within(root_) ? candidate
                                                       : std::filesystem::path{};
}

bool ArtemisVfs::Exists(const std::string& path) const {
  std::string resolved;
  if (!ResolveMagicPath(path, &resolved)) return false;
  const auto absolute = ResolveAbsoluteReadPath(resolved);
  std::error_code absolute_error;
  if (!absolute.empty()) {
    return std::filesystem::is_regular_file(absolute, absolute_error);
  }
  if (std::filesystem::u8path(resolved).is_absolute()) return false;
  const auto writable = ResolveWritablePath(resolved);
  std::error_code writable_error;
  if (!writable.empty() &&
      std::filesystem::is_regular_file(writable, writable_error)) {
    return true;
  }
  const auto loose = ResolveLoosePath(resolved);
  std::error_code error;
  if (!loose.empty() && std::filesystem::is_regular_file(loose, error)) return true;
  for (auto archive = archives_.rbegin(); archive != archives_.rend(); ++archive) {
    if ((*archive)->Find(resolved) != nullptr) return true;
  }
  return false;
}

std::unique_ptr<VfsStream> ArtemisVfs::Open(const std::string& path,
                                            PfError* error) const {
  ClearError(error);
  std::string resolved;
  if (!ResolveMagicPath(path, &resolved)) {
    SetError(error, PfErrorCode::kNotFound,
             "Artemis magic path was not found: " + path);
    return nullptr;
  }
  const auto absolute = ResolveAbsoluteReadPath(resolved);
  std::error_code absolute_error;
  if (!absolute.empty() &&
      std::filesystem::is_regular_file(absolute, absolute_error)) {
    return LooseVfsStream::Open(absolute, error);
  }
  if (std::filesystem::u8path(resolved).is_absolute()) {
    SetError(error, PfErrorCode::kNotFound,
             "Artemis absolute read path is outside the game roots: " +
                 resolved);
    return nullptr;
  }
  const auto writable = ResolveWritablePath(resolved);
  std::error_code writable_error;
  if (!writable.empty() &&
      std::filesystem::is_regular_file(writable, writable_error)) {
    return LooseVfsStream::Open(writable, error);
  }
  const auto loose = ResolveLoosePath(resolved);
  std::error_code filesystem_error;
  if (!loose.empty() &&
      std::filesystem::is_regular_file(loose, filesystem_error)) {
    return LooseVfsStream::Open(loose, error);
  }
  for (auto archive = archives_.rbegin(); archive != archives_.rend(); ++archive) {
    if ((*archive)->Find(resolved) != nullptr) {
      auto stream = (*archive)->OpenFile(resolved, error);
      return stream != nullptr
                 ? std::unique_ptr<VfsStream>(new PfVfsStream(std::move(stream)))
                 : nullptr;
    }
  }
  SetError(error, PfErrorCode::kNotFound,
           "Artemis VFS entry was not found: " + resolved);
  return nullptr;
}

bool ArtemisVfs::ReadAll(const std::string& path, std::vector<uint8_t>* output,
                         PfError* error) const {
  if (output == nullptr) {
    SetError(error, PfErrorCode::kOutOfRange, "Artemis VFS output is null");
    return false;
  }
  auto stream = Open(path, error);
  if (stream == nullptr) return false;
  if (stream->size() > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
    SetError(error, PfErrorCode::kOutOfRange,
             "Artemis VFS file is too large for this process");
    return false;
  }
  output->resize(static_cast<size_t>(stream->size()));
  size_t bytes_read = 0;
  if (!stream->Read(output->data(), output->size(), &bytes_read, error) ||
      bytes_read != output->size()) {
    output->clear();
    return false;
  }
  return true;
}

bool ArtemisVfs::WriteAll(const std::string& path, const void* data,
                          size_t size, PfError* error) {
  ClearError(error);
  if (data == nullptr && size != 0) {
    SetError(error, PfErrorCode::kOutOfRange,
             "Artemis writable VFS input is null");
    return false;
  }
  const auto destination = ResolveWritablePath(path);
  if (destination.empty()) {
    SetError(error, PfErrorCode::kIo,
             writable_root_.empty()
                 ? "Artemis writable directory is not configured"
                 : "unsafe Artemis writable path: " + path);
    return false;
  }
  std::error_code filesystem_error;
  std::filesystem::create_directories(destination.parent_path(),
                                      filesystem_error);
  if (filesystem_error) {
    SetError(error, PfErrorCode::kIo,
             "unable to create Artemis writable directory: " +
                 filesystem_error.message());
    return false;
  }
  const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto temporary = destination.parent_path() /
      (destination.filename().string() + ".aether-tmp-" +
       std::to_string(nonce));
  {
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) {
      SetError(error, PfErrorCode::kIo,
               "unable to create temporary Artemis writable file");
      return false;
    }
    if (size != 0) {
      output.write(static_cast<const char*>(data),
                   static_cast<std::streamsize>(size));
    }
    output.flush();
    if (!output) {
      output.close();
      std::filesystem::remove(temporary, filesystem_error);
      SetError(error, PfErrorCode::kIo,
               "unable to write complete Artemis writable file");
      return false;
    }
  }
  std::filesystem::rename(temporary, destination, filesystem_error);
  if (filesystem_error) {
    // std::filesystem::rename does not replace on Windows. The temporary file
    // still prevents a partial destination if the process dies while writing.
    std::error_code remove_error;
    std::filesystem::remove(destination, remove_error);
    filesystem_error.clear();
    std::filesystem::rename(temporary, destination, filesystem_error);
  }
  if (filesystem_error) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    SetError(error, PfErrorCode::kIo,
             "unable to publish Artemis writable file: " +
                 filesystem_error.message());
    return false;
  }
  ClearError(error);
  return true;
}

bool ArtemisVfs::Copy(const std::string& source,
                      const std::string& destination, PfError* error) {
  std::vector<uint8_t> bytes;
  if (!ReadAll(source, &bytes, error)) return false;
  return WriteAll(destination, bytes, error);
}

bool ArtemisVfs::Delete(const std::string& path, PfError* error) {
  ClearError(error);
  const auto target = ResolveWritablePath(path);
  if (target.empty()) {
    SetError(error, PfErrorCode::kIo,
             writable_root_.empty()
                 ? "Artemis writable directory is not configured"
                 : "unsafe Artemis writable path: " + path);
    return false;
  }
  std::error_code filesystem_error;
  if (std::filesystem::exists(target, filesystem_error)) {
    if (!std::filesystem::is_regular_file(target, filesystem_error) ||
        !std::filesystem::remove(target, filesystem_error)) {
      SetError(error, PfErrorCode::kIo,
               "unable to delete Artemis writable file: " +
                   filesystem_error.message());
      return false;
    }
  }
  ClearError(error);
  return true;
}

bool ArtemisVfs::LastWriteTime(const std::string& path, std::time_t* output,
                               PfError* error) const {
  ClearError(error);
  if (output == nullptr) {
    SetError(error, PfErrorCode::kOutOfRange,
             "Artemis last-write-time output is null");
    return false;
  }
  std::filesystem::path physical = ResolveAbsoluteReadPath(path);
  std::error_code filesystem_error;
  if (physical.empty() ||
      !std::filesystem::is_regular_file(physical, filesystem_error)) {
    physical = ResolveWritablePath(path);
  }
  if (physical.empty() ||
      !std::filesystem::is_regular_file(physical, filesystem_error)) {
    physical = ResolveLoosePath(path);
  }
  if (physical.empty() ||
      !std::filesystem::is_regular_file(physical, filesystem_error)) {
    SetError(error, PfErrorCode::kNotFound,
             "Artemis file timestamp was not found: " + path);
    return false;
  }
  const auto file_time = std::filesystem::last_write_time(physical,
                                                          filesystem_error);
  if (filesystem_error) {
    SetError(error, PfErrorCode::kIo,
             "unable to read Artemis file timestamp: " +
                 filesystem_error.message());
    return false;
  }
  const auto system_time = std::chrono::time_point_cast<
      std::chrono::system_clock::duration>(
      file_time - decltype(file_time)::clock::now() +
      std::chrono::system_clock::now());
  *output = std::chrono::system_clock::to_time_t(system_time);
  return true;
}

}  // namespace aetherinternal::artemis::storage
