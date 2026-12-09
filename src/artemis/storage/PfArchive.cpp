#include "PfArchive.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <sstream>
#include <utility>

#include "Sha1.h"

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

uint32_t ReadLe32(const uint8_t* data) {
  return static_cast<uint32_t>(data[0]) |
         (static_cast<uint32_t>(data[1]) << 8u) |
         (static_cast<uint32_t>(data[2]) << 16u) |
         (static_cast<uint32_t>(data[3]) << 24u);
}

bool CheckedAdd(uint64_t left, uint64_t right, uint64_t* output) {
  if (right > std::numeric_limits<uint64_t>::max() - left) return false;
  *output = left + right;
  return true;
}

bool ResolveEntryOffset(uint32_t stored_offset, uint64_t size,
                        uint64_t index_end, uint64_t archive_size,
                        bool has_previous_entry, uint64_t previous_entry_end,
                        uint64_t* resolved_offset,
                        uint64_t* resolved_end) {
  constexpr uint64_t kOffsetWrap = uint64_t{1} << 32u;
  bool found = false;
  uint64_t selected_offset = 0;
  uint64_t selected_end = 0;
  for (uint64_t candidate = stored_offset;;) {
    uint64_t candidate_end = 0;
    if (candidate >= index_end && CheckedAdd(candidate, size, &candidate_end) &&
        candidate_end <= archive_size) {
      if (!found) {
        found = true;
        selected_offset = candidate;
        selected_end = candidate_end;
      }
      // PF6/PF8 keep offsets in 32 bits even when an archive grows past 4
      // GiB. Payload runs remain contiguous across that wrap. Prefer the
      // candidate that starts where the preceding index entry ended, while
      // retaining the lowest valid candidate when the index starts a new run.
      if (has_previous_entry && candidate == previous_entry_end) {
        selected_offset = candidate;
        selected_end = candidate_end;
        break;
      }
    }
    if (candidate > archive_size ||
        archive_size - candidate < kOffsetWrap) {
      break;
    }
    candidate += kOffsetWrap;
  }
  if (!found) return false;
  *resolved_offset = selected_offset;
  *resolved_end = selected_end;
  return true;
}

bool IsValidUtf8(const uint8_t* data, size_t size) {
  size_t cursor = 0;
  while (cursor < size) {
    const uint8_t first = data[cursor++];
    if (first <= 0x7fu) continue;
    size_t continuation_count = 0;
    uint32_t value = 0;
    if (first >= 0xc2u && first <= 0xdfu) {
      continuation_count = 1;
      value = first & 0x1fu;
    } else if (first >= 0xe0u && first <= 0xefu) {
      continuation_count = 2;
      value = first & 0x0fu;
    } else if (first >= 0xf0u && first <= 0xf4u) {
      continuation_count = 3;
      value = first & 0x07u;
    } else {
      return false;
    }
    if (continuation_count > size - cursor) return false;
    for (size_t i = 0; i < continuation_count; ++i) {
      const uint8_t continuation = data[cursor++];
      if ((continuation & 0xc0u) != 0x80u) return false;
      value = (value << 6u) | (continuation & 0x3fu);
    }
    if ((continuation_count == 2 && value < 0x800u) ||
        (continuation_count == 3 && value < 0x10000u) ||
        value > 0x10ffffu || (value >= 0xd800u && value <= 0xdfffu)) {
      return false;
    }
  }
  return true;
}

std::string DecodeName(const uint8_t* data, size_t size,
                       const PfArchiveOptions& options) {
  if (options.filename_decoder) return options.filename_decoder(data, size);
  // PF stores byte strings and does not carry an encoding field. Preserve the
  // exact bytes when an older title uses a non-UTF-8 code page so a caller can
  // still address the entry through raw_name or install a decoder.
  (void)IsValidUtf8(data, size);
  return std::string(reinterpret_cast<const char*>(data), size);
}

bool NormalizePath(const std::string& input, std::string* output) {
  output->clear();
  std::string segment;
  auto append_segment = [&]() -> bool {
    if (segment.empty() || segment == ".") {
      segment.clear();
      return true;
    }
    if (segment == "..") return false;
    if (!output->empty()) output->push_back('/');
    for (const unsigned char c : segment) {
      output->push_back(static_cast<char>(c < 0x80u ? std::tolower(c) : c));
    }
    segment.clear();
    return true;
  };

  if (!input.empty() && (input.front() == '/' || input.front() == '\\')) {
    return false;
  }
  for (const char c : input) {
    if (c == '\0') return false;
    if (c == '/' || c == '\\') {
      if (!append_segment()) return false;
    } else {
      segment.push_back(c);
    }
  }
  return append_segment() && !output->empty();
}

std::string LowerExtension(const std::string& path) {
  const size_t slash = path.find_last_of("/\\");
  const size_t dot = path.find_last_of('.');
  if (dot == std::string::npos || dot + 1u == path.size() ||
      (slash != std::string::npos && dot < slash)) {
    return {};
  }
  std::string extension = path.substr(dot + 1u);
  std::transform(extension.begin(), extension.end(), extension.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return extension;
}

bool ReadExact(std::ifstream* stream, void* output, size_t size) {
  if (size == 0) return true;
  stream->read(static_cast<char*>(output), static_cast<std::streamsize>(size));
  return stream->good() || static_cast<size_t>(stream->gcount()) == size;
}

}  // namespace

std::shared_ptr<PfArchive> PfArchive::Open(
    const std::filesystem::path& archive_path, const PfArchiveOptions& options,
    PfError* error) {
  auto archive = std::shared_ptr<PfArchive>(new PfArchive());
  if (!archive->Initialize(archive_path, options, error)) return nullptr;
  return archive;
}

// Some archives expose a named virtual folder inside another package. Keep
// offsets in the shared archive stream so mounting reads only the directory.
// Files are served verbatim without extracting or loading native plug-ins.
bool PfArchive::InitializeEvb(const PfArchiveOptions& options, PfError* error) {
  auto invalid = [&]() {
    SetError(error, PfErrorCode::kMalformedIndex, "Invalid or unsupported Artemis EVB directory");
    return false;
  };
  auto read64 = [](const uint8_t* p) {
    return ReadLe32(p) | (uint64_t(ReadLe32(p + 4)) << 32);
  };
  uint8_t head[68]{};
  if (!ReadExact(&stream_, head, sizeof(head)) ||
      std::memcmp(head, "EVB\0", 4) || ReadLe32(head + 4) != 64 ||
      read64(head + 24) != 64) return invalid();
  const uint64_t block_size = read64(head + 32);
  index_size_ = ReadLe32(head + 64);
  if (block_size > archive_size_ - 64 || block_size < 4 ||
      index_size_ < 15 || index_size_ > block_size - 4 ||
      index_size_ > options.maximum_index_size || index_size_ > 4 * 1024 * 1024)
    return invalid();
  std::vector<uint8_t> index(index_size_);
  if (!ReadExact(&stream_, index.data(), index.size())) return invalid();
  const uint64_t data = 68u + index_size_, payload = block_size - 4 - index_size_;
  size_t cursor = 15;
  uint32_t ordinal = 0;
  uint64_t next = 0;
  const auto take = [&](size_t length) -> const uint8_t* {
    if (length > index.size() - cursor) return nullptr;
    const auto* result = index.data() + cursor;
    cursor += length;
    return result;
  };
  std::unordered_set<std::string> paths;
  auto node = [&](auto&& visit, const std::string& parent, uint32_t depth) -> bool {
    const auto* record = take(12);
    if (!record || depth > 32 || ++ordinal > options.maximum_entry_count ||
        ReadLe32(record) != ordinal || ReadLe32(record + 4) != depth) return false;
    const uint32_t children = ReadLe32(record + 8);
    std::u16string component;
    for (;;) {
      const auto* unit = take(2);
      if (!unit) return false;
      const auto ch = char16_t(unit[0] | (unit[1] << 8));
      if (!ch) break;
      if (ch < 32 || ch == u'/' || ch == u'\\' || ch == u':' || component.size() >= 255)
        return false;
      component.push_back(ch);
    }
    if (component.empty() || component == u"." || component == u".." ||
        cursor == index.size()) return false;
    const auto type = index[cursor];
    std::string path, key;
    if (depth == 1) {
      if (component != u"%DEFAULT FOLDER%" || type != 3) return false;
    } else {
      try {
        path = parent + std::filesystem::path(component).u8string();
      } catch (const std::exception&) {
        return false;
      }
      if (path.size() > 1024 || !NormalizePath(path, &key) || !paths.insert(key).second)
        return false;
    }
    if (type == 3) {
      if (!take(30) || children > options.maximum_entry_count - ordinal) return false;
      if (depth > 1) path += "/";
      for (uint32_t i = 0; i < children; ++i)
        if (!visit(visit, path, depth + 1)) return false;
      return true;
    }
    const auto* file = take(58);
    if (!file || type != 2 || children != 0) return false;
    const uint64_t offset = read64(file + 42), size = read64(file + 50);
    if (size != read64(file + 3) || offset != next || size > payload - next)
      return false;
    next += size;
    const auto extension = LowerExtension(path);
    if (extension != "dll" && extension != "exe") {
      lookup_.emplace(key, entries_.size());
      entries_.push_back({path, path, data + offset, size, false});
    }
    return true;
  };
  if (!node(node, "", 1) || cursor != index.size() || next != payload ||
      !lookup_.count("system.ini")) return invalid();
  version_ = PfVersion::kEvb;
  return true;
}

bool PfArchive::Initialize(const std::filesystem::path& archive_path,
                           const PfArchiveOptions& options, PfError* error) {
  ClearError(error);
  stream_.open(archive_path, std::ios::binary);
  if (!stream_) {
    SetError(error, PfErrorCode::kIo,
             "unable to open PF archive: " + archive_path.string());
    return false;
  }
  stream_.seekg(0, std::ios::end);
  const std::streamoff end = stream_.tellg();
  if (end < 11) {
    SetError(error, PfErrorCode::kMalformedIndex,
             "PF archive is smaller than the fixed header");
    return false;
  }
  archive_size_ = static_cast<uint64_t>(end);
  stream_.seekg(0, std::ios::beg);

  if (LowerExtension(archive_path.u8string()) == "xp3")
    return InitializeEvb(options, error);

  uint8_t header[7]{};
  if (!ReadExact(&stream_, header, sizeof(header))) {
    SetError(error, PfErrorCode::kIo, "failed to read PF header");
    return false;
  }
  if (std::memcmp(header, "pf6", 3) == 0) {
    version_ = PfVersion::kPf6;
  } else if (std::memcmp(header, "pf8", 3) == 0) {
    version_ = PfVersion::kPf8;
  } else {
    SetError(error, PfErrorCode::kUnsupportedVersion,
             "archive magic is neither pf6 nor pf8");
    return false;
  }
  index_size_ = ReadLe32(header + 3);
  uint64_t index_end = 0;
  if (index_size_ < 4u || index_size_ > options.maximum_index_size ||
      !CheckedAdd(7u, index_size_, &index_end) || index_end > archive_size_) {
    SetError(error, PfErrorCode::kMalformedIndex,
             "PF index size is invalid or exceeds the archive");
    return false;
  }

  std::vector<uint8_t> index(index_size_);
  if (!ReadExact(&stream_, index.data(), index.size())) {
    SetError(error, PfErrorCode::kIo, "failed to read complete PF index");
    return false;
  }
  if (version_ == PfVersion::kPf8) {
    encryption_key_ = ComputeSha1(index.data(), index.size());
  }

  size_t cursor = 0;
  const uint32_t entry_count = ReadLe32(index.data());
  cursor += 4;
  if (entry_count > options.maximum_entry_count) {
    SetError(error, PfErrorCode::kMalformedIndex,
             "PF entry count exceeds configured safety limit");
    return false;
  }
  entries_.reserve(entry_count);
  lookup_.reserve(entry_count);
  bool has_previous_entry = false;
  uint64_t previous_entry_end = 0;
  for (uint32_t entry_index = 0; entry_index < entry_count; ++entry_index) {
    if (index.size() - cursor < 4u) {
      SetError(error, PfErrorCode::kMalformedIndex,
               "PF index ended before filename length");
      return false;
    }
    const uint32_t name_size = ReadLe32(index.data() + cursor);
    cursor += 4;
    if (name_size > index.size() - cursor ||
        index.size() - cursor - name_size < 12u) {
      SetError(error, PfErrorCode::kMalformedIndex,
               "PF filename or entry record exceeds index boundary");
      return false;
    }
    const uint8_t* name_bytes = index.data() + cursor;
    std::string raw_name(reinterpret_cast<const char*>(name_bytes), name_size);
    std::string decoded_name = DecodeName(name_bytes, name_size, options);
    cursor += name_size;
    cursor += 4;  // reserved/hash field
    const uint32_t stored_offset = ReadLe32(index.data() + cursor);
    cursor += 4;
    const uint64_t size = ReadLe32(index.data() + cursor);
    cursor += 4;

    uint64_t offset = 0;
    uint64_t entry_end = 0;
    if (!ResolveEntryOffset(stored_offset, size, index_end, archive_size_,
                            has_previous_entry, previous_entry_end, &offset,
                            &entry_end)) {
      SetError(error, PfErrorCode::kMalformedIndex,
               "PF entry payload range is outside the archive: " +
                   decoded_name);
      return false;
    }
    has_previous_entry = true;
    previous_entry_end = entry_end;
    std::string normalized;
    if (!NormalizePath(decoded_name, &normalized)) {
      SetError(error, PfErrorCode::kUnsafePath,
               "PF entry contains an absolute or traversing path");
      return false;
    }
    if (lookup_.find(normalized) != lookup_.end()) {
      SetError(error, PfErrorCode::kDuplicatePath,
               "PF index contains duplicate normalized paths");
      return false;
    }

    const bool encrypted =
        version_ == PfVersion::kPf8 &&
        options.unencrypted_extensions.find(LowerExtension(decoded_name)) ==
            options.unencrypted_extensions.end();
    lookup_[normalized] = entries_.size();
    entries_.push_back(
        {std::move(decoded_name), std::move(raw_name), offset, size, encrypted});
  }

  ClearError(error);
  return true;
}

const PfEntry* PfArchive::Find(const std::string& path) const {
  std::string normalized;
  if (!NormalizePath(path, &normalized)) return nullptr;
  const auto found = lookup_.find(normalized);
  return found != lookup_.end() ? &entries_[found->second] : nullptr;
}

std::unique_ptr<PfEntryStream> PfArchive::OpenFile(const std::string& path,
                                                  PfError* error) {
  ClearError(error);
  const PfEntry* entry = Find(path);
  if (entry == nullptr) {
    SetError(error, PfErrorCode::kNotFound, "PF entry was not found: " + path);
    return nullptr;
  }
  return std::unique_ptr<PfEntryStream>(
      new PfEntryStream(shared_from_this(), *entry));
}

bool PfArchive::Read(const PfEntry& entry, uint64_t relative_offset,
                     void* output, size_t requested_size, size_t* bytes_read,
                     PfError* error) const {
  ClearError(error);
  if (bytes_read == nullptr || (output == nullptr && requested_size != 0)) {
    SetError(error, PfErrorCode::kOutOfRange, "invalid PF read output arguments");
    return false;
  }
  *bytes_read = 0;
  if (relative_offset > entry.size) {
    SetError(error, PfErrorCode::kOutOfRange,
             "PF read offset exceeds entry size");
    return false;
  }
  const uint64_t remaining = entry.size - relative_offset;
  const size_t read_size = static_cast<size_t>(std::min<uint64_t>(
      remaining, static_cast<uint64_t>(requested_size)));
  if (read_size == 0) return true;

  uint64_t absolute_offset = 0;
  if (!CheckedAdd(entry.offset, relative_offset, &absolute_offset) ||
      absolute_offset > static_cast<uint64_t>(
                            std::numeric_limits<std::streamoff>::max())) {
    SetError(error, PfErrorCode::kOutOfRange, "PF read offset overflow");
    return false;
  }
  {
    std::lock_guard<std::mutex> guard(stream_mutex_);
    stream_.clear();
    stream_.seekg(static_cast<std::streamoff>(absolute_offset), std::ios::beg);
    if (!stream_ || !ReadExact(&stream_, output, read_size)) {
      SetError(error, PfErrorCode::kIo, "failed to read PF entry payload");
      return false;
    }
  }
  if (entry.encrypted) {
    auto* bytes = static_cast<uint8_t*>(output);
    for (size_t i = 0; i < read_size; ++i) {
      bytes[i] ^= encryption_key_[(relative_offset + i) % encryption_key_.size()];
    }
  }
  *bytes_read = read_size;
  return true;
}

bool PfArchive::ReadAll(const std::string& path, std::vector<uint8_t>* output,
                        PfError* error) const {
  if (output == nullptr) {
    SetError(error, PfErrorCode::kOutOfRange, "output vector is null");
    return false;
  }
  const PfEntry* entry = Find(path);
  if (entry == nullptr) {
    SetError(error, PfErrorCode::kNotFound, "PF entry was not found: " + path);
    return false;
  }
  if (entry->size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
    SetError(error, PfErrorCode::kOutOfRange,
             "PF entry is too large for the current process");
    return false;
  }
  output->resize(static_cast<size_t>(entry->size));
  size_t bytes_read = 0;
  if (!Read(*entry, 0, output->data(), output->size(), &bytes_read, error)) {
    output->clear();
    return false;
  }
  return bytes_read == output->size();
}

bool PfEntryStream::Read(void* output, size_t requested_size,
                         size_t* bytes_read, PfError* error) {
  if (!archive_->Read(entry_, position_, output, requested_size, bytes_read,
                      error)) {
    return false;
  }
  position_ += *bytes_read;
  return true;
}

bool PfEntryStream::Seek(int64_t offset, PfSeekOrigin origin, PfError* error) {
  uint64_t base = 0;
  if (origin == PfSeekOrigin::kCurrent) {
    base = position_;
  } else if (origin == PfSeekOrigin::kEnd) {
    base = entry_.size;
  }

  uint64_t next = 0;
  if (offset < 0) {
    const uint64_t magnitude = static_cast<uint64_t>(-(offset + 1)) + 1u;
    if (magnitude > base) {
      SetError(error, PfErrorCode::kOutOfRange,
               "PF seek would move before entry start");
      return false;
    }
    next = base - magnitude;
  } else if (!CheckedAdd(base, static_cast<uint64_t>(offset), &next) ||
             next > entry_.size) {
    SetError(error, PfErrorCode::kOutOfRange,
             "PF seek would move beyond entry end");
    return false;
  }
  position_ = next;
  ClearError(error);
  return true;
}

}  // namespace aetherinternal::artemis::storage
