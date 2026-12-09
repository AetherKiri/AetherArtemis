#ifndef AETHERARTEMIS_SCRIPT_IET_PARSER_H_
#define AETHERARTEMIS_SCRIPT_IET_PARSER_H_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace aetherinternal::artemis::script {

constexpr size_t kNoNode = std::numeric_limits<size_t>::max();

enum class IetNodeType { kTag, kText, kLabel, kAtMark, kLua };

struct IetAttribute {
  std::string name;
  std::string original_name;
  std::string value;
  bool has_value = false;
};

struct IetNode {
  IetNodeType type = IetNodeType::kText;
  std::string name;
  // Original spelling of a command/label. `name` is the canonical lookup key
  // (ASCII-folded for native command dispatch), while Lua tag filters use the
  // source spelling and can intentionally distinguish mixed-case extensions.
  std::string original_name;
  std::string text;
  std::string raw;
  std::vector<IetAttribute> attributes;
  uint32_t line = 1;
  uint32_t column = 1;
  bool closing = false;
  size_t matching_node = kNoNode;
  size_t next_branch = kNoNode;

  const IetAttribute* FindAttribute(const std::string& attribute_name) const;
};

struct IetParseError {
  std::string source;
  uint32_t line = 1;
  uint32_t column = 1;
  std::string message;

  explicit operator bool() const { return !message.empty(); }
};

class IetDocument;
bool BuildLinks(IetDocument* document, IetParseError* error);

class IetDocument {
 public:
  const std::string& source_name() const { return source_name_; }
  const std::vector<IetNode>& nodes() const { return nodes_; }

  size_t FindLabel(const std::string& name) const;

 private:
  friend class IetParser;
  friend bool BuildLinks(IetDocument* document, IetParseError* error);
  std::string source_name_;
  std::vector<IetNode> nodes_;
  std::unordered_map<std::string, size_t> labels_;
};

class IetParser {
 public:
  bool Parse(const std::string& source_name, const uint8_t* data, size_t size,
             IetDocument* output, IetParseError* error = nullptr) const;
  bool Parse(const std::string& source_name, const std::string& source,
             IetDocument* output, IetParseError* error = nullptr) const {
    return Parse(source_name, reinterpret_cast<const uint8_t*>(source.data()),
                 source.size(), output, error);
  }

 private:
  bool ParseCompiledAsb(const std::string& source_name, const uint8_t* data,
                        size_t size, IetDocument* output,
                        IetParseError* error) const;
};

}  // namespace aetherinternal::artemis::script

#endif  // AETHERARTEMIS_SCRIPT_IET_PARSER_H_
