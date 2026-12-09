#include "IetParser.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace aetherinternal::artemis::script {
namespace {

bool IsAsciiSpace(char value) {
  return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

std::string Trim(std::string_view value) {
  while (!value.empty() && IsAsciiSpace(value.front())) value.remove_prefix(1);
  while (!value.empty() && IsAsciiSpace(value.back())) value.remove_suffix(1);
  return std::string(value);
}

std::string NormalizeAscii(std::string_view value) {
  std::string result(value);
  std::transform(result.begin(), result.end(), result.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return result;
}

bool StartsWithInsensitive(std::string_view source, size_t offset,
                           std::string_view value) {
  if (value.size() > source.size() - offset) return false;
  for (size_t i = 0; i < value.size(); ++i) {
    const auto left = static_cast<unsigned char>(source[offset + i]);
    const auto right = static_cast<unsigned char>(value[i]);
    if (std::tolower(left) != std::tolower(right)) return false;
  }
  return true;
}

void AdvancePosition(std::string_view text, size_t begin, size_t end,
                     uint32_t* line, uint32_t* column) {
  for (size_t i = begin; i < end; ++i) {
    if (text[i] == '\n') {
      ++*line;
      *column = 1;
    } else {
      ++*column;
    }
  }
}

void SetError(IetParseError* error, const std::string& source, uint32_t line,
              uint32_t column, std::string message) {
  if (error == nullptr) return;
  error->source = source;
  error->line = line;
  error->column = column;
  error->message = std::move(message);
}

void ClearError(IetParseError* error) {
  if (error == nullptr) return;
  *error = {};
}

bool ParseTagBody(std::string_view body, IetNode* node,
                  std::string* message) {
  node->raw = Trim(body);
  size_t cursor = 0;
  while (cursor < body.size() && IsAsciiSpace(body[cursor])) ++cursor;
  if (cursor < body.size() && body[cursor] == '/') {
    node->closing = true;
    ++cursor;
    while (cursor < body.size() && IsAsciiSpace(body[cursor])) ++cursor;
  }
  const size_t name_begin = cursor;
  while (cursor < body.size() && !IsAsciiSpace(body[cursor]) &&
         body[cursor] != '=') {
    ++cursor;
  }
  if (cursor == name_begin) {
    *message = "tag name is empty";
    return false;
  }
  node->original_name =
      std::string(body.substr(name_begin, cursor - name_begin));
  node->name = NormalizeAscii(node->original_name);
  if (node->closing) return true;

  while (cursor < body.size()) {
    while (cursor < body.size() && IsAsciiSpace(body[cursor])) ++cursor;
    if (cursor == body.size()) break;
    const size_t key_begin = cursor;
    while (cursor < body.size() && !IsAsciiSpace(body[cursor]) &&
           body[cursor] != '=') {
      ++cursor;
    }
    if (cursor == key_begin) {
      *message = "attribute name is empty";
      return false;
    }
    IetAttribute attribute;
    attribute.original_name =
        std::string(body.substr(key_begin, cursor - key_begin));
    attribute.name =
        NormalizeAscii(body.substr(key_begin, cursor - key_begin));
    while (cursor < body.size() && IsAsciiSpace(body[cursor])) ++cursor;
    if (cursor < body.size() && body[cursor] == '=') {
      attribute.has_value = true;
      ++cursor;
      while (cursor < body.size() && IsAsciiSpace(body[cursor])) ++cursor;
      if (cursor == body.size()) {
        attribute.value.clear();
      } else if (body[cursor] == '"' || body[cursor] == '\'') {
        const char quote = body[cursor++];
        bool closed = false;
        while (cursor < body.size()) {
          const char value = body[cursor++];
          if (value == quote) {
            closed = true;
            break;
          }
          if (value == '\\' && cursor < body.size()) {
            const char escaped = body[cursor++];
            if (escaped == 'n') attribute.value.push_back('\n');
            else if (escaped == 'r') attribute.value.push_back('\r');
            else if (escaped == 't') attribute.value.push_back('\t');
            else attribute.value.push_back(escaped);
          } else {
            attribute.value.push_back(value);
          }
        }
        if (!closed) {
          *message = "quoted attribute value is not terminated";
          return false;
        }
      } else {
        const size_t value_begin = cursor;
        while (cursor < body.size() && !IsAsciiSpace(body[cursor])) ++cursor;
        attribute.value = std::string(body.substr(value_begin, cursor - value_begin));
      }
    }
    node->attributes.push_back(std::move(attribute));
  }
  return true;
}

bool OnlyWhitespace(std::string_view value) {
  return std::all_of(value.begin(), value.end(), IsAsciiSpace);
}

bool IsCompiledAsb(const uint8_t* data, size_t size) {
  // CArtemis::LoadScript in all three native libraries recognizes the
  // compiled stream by "ASB" followed by a zero version byte at offset four.
  // It intentionally does not inspect byte three.
  return size >= 5u && data != nullptr && data[0] == 'A' && data[1] == 'S' &&
         data[2] == 'B' && data[4] == 0u;
}

std::string NormalizeCompiledToken(std::string value) {
  // Artemis' ASB writer prefixes compiler-only command/attribute names with
  // vertical tab (0x0b). Native LoadScript strips that marker before exposing
  // the command table; keep the same names in the portable AST.
  while (!value.empty() && static_cast<unsigned char>(value.front()) == 0x0bu) {
    value.erase(value.begin());
  }
  return value;
}

class AsbReader {
 public:
  AsbReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

  bool ReadInt32(int32_t* value) {
    if (value == nullptr || size_ - cursor_ < 4u) return false;
    const uint32_t decoded =
        static_cast<uint32_t>(data_[cursor_]) |
        (static_cast<uint32_t>(data_[cursor_ + 1u]) << 8u) |
        (static_cast<uint32_t>(data_[cursor_ + 2u]) << 16u) |
        (static_cast<uint32_t>(data_[cursor_ + 3u]) << 24u);
    cursor_ += 4u;
    *value = static_cast<int32_t>(decoded);
    return true;
  }

  bool ReadString(std::string* value) {
    int32_t length = 0;
    if (value == nullptr || !ReadInt32(&length) || length < 0) return false;
    const size_t byte_length = static_cast<size_t>(length);
    // The native ASB writer stores the length without the trailing NUL, then
    // serializes length + 1 bytes.
    if (byte_length >= size_ - cursor_) return false;
    if (data_[cursor_ + byte_length] != 0u) return false;
    value->assign(reinterpret_cast<const char*>(data_ + cursor_), byte_length);
    cursor_ += byte_length + 1u;
    return true;
  }

 private:
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  size_t cursor_ = 5u;
};

}  // namespace

bool IetParser::ParseCompiledAsb(const std::string& source_name,
                                 const uint8_t* data, size_t size,
                                 IetDocument* output,
                                 IetParseError* error) const {
  AsbReader reader(data, size);
  std::vector<size_t> command_nodes;
  int32_t record_count = 0;
  if (!reader.ReadInt32(&record_count) || record_count < 0) {
    SetError(error, source_name, 1, 1,
             "compiled ASB has an invalid record count");
    return false;
  }

  for (int32_t record = 0; record < record_count; ++record) {
    int32_t kind = 0;
    std::string name;
    if (!reader.ReadInt32(&kind) || !reader.ReadString(&name)) {
      SetError(error, source_name, 1, 1,
               "compiled ASB is truncated while reading record " +
                   std::to_string(record));
      return false;
    }

    if (kind == 1) {
      IetNode node;
      node.type = IetNodeType::kLabel;
      node.original_name = NormalizeCompiledToken(std::move(name));
      node.name = NormalizeAscii(node.original_name);
      node.raw = node.original_name;
      if (node.name.empty()) {
        SetError(error, source_name, 1, 1,
                 "compiled ASB contains an empty label");
        return false;
      }
      // Internally labels remain explicit nodes, as in the text parser. This
      // preserves the existing call/macro stepping model while resolving to
      // the same following command as native CArtemis.
      output->labels_.emplace(node.name, output->nodes_.size());
      output->nodes_.push_back(std::move(node));
      continue;
    }
    if (kind != 0) {
      // Native LoadScript ignores non-command records other than labels after
      // consuming their kind and name.
      continue;
    }

    int32_t source_line = 0;
    int32_t attribute_count = 0;
    if (!reader.ReadInt32(&source_line) ||
        !reader.ReadInt32(&attribute_count) || attribute_count < 0) {
      SetError(error, source_name, 1, 1,
               "compiled ASB has invalid command metadata in record " +
                   std::to_string(record));
      return false;
    }

    IetNode node;
    node.type = IetNodeType::kTag;
    node.raw = name;
    node.line =
        source_line > 0 ? static_cast<uint32_t>(source_line) : uint32_t{1};
    node.column = 1;
    name = NormalizeCompiledToken(std::move(name));
    if (!name.empty() && name.front() == '/') {
      node.closing = true;
      name.erase(name.begin());
    }
    node.original_name = name;
    node.name = NormalizeAscii(name);
    if (node.name.empty()) {
      SetError(error, source_name, node.line, 1,
               "compiled ASB contains an empty command");
      return false;
    }

    for (int32_t attribute_index = 0; attribute_index < attribute_count;
         ++attribute_index) {
      IetAttribute attribute;
      if (!reader.ReadString(&attribute.name) ||
          !reader.ReadString(&attribute.value)) {
        SetError(error, source_name, node.line, 1,
                 "compiled ASB is truncated while reading command attributes");
        return false;
      }
      attribute.name = NormalizeAscii(
          NormalizeCompiledToken(std::move(attribute.name)));
      attribute.has_value = true;
      node.attributes.push_back(std::move(attribute));
    }

    if (node.name == "@") {
      node.type = IetNodeType::kAtMark;
    } else if (node.name == "lua" && !node.closing) {
      // CArtemis::LoadScript compiles the script stored in the "script"
      // attribute immediately, then CommandLua itself remains a no-op.
      node.type = IetNodeType::kLua;
      const IetAttribute* script = node.FindAttribute("script");
      if (script != nullptr) node.text = script->value;
    }
    command_nodes.push_back(output->nodes_.size());
    output->nodes_.push_back(std::move(node));
  }

  // Compiled jump targets index CArtemis' command vector. Label records are
  // stored in a separate lookup table and therefore do not consume an index.
  // Our AST keeps labels as nodes, so translate control-flow targets once at
  // load time. Without this adjustment, a label before an if/goto shifts the
  // target backwards and compiled preset initialization can loop forever.
  static const std::unordered_set<std::string> kControlCommands = {
      "if", "elseif", "else", "loop", "goto"};
  for (IetNode& node : output->nodes_) {
    if (node.type != IetNodeType::kTag ||
        kControlCommands.find(node.name) == kControlCommands.end()) {
      continue;
    }
    for (IetAttribute& attribute : node.attributes) {
      if (attribute.name != "index" || !attribute.has_value ||
          attribute.value.empty()) {
        continue;
      }
      size_t command_index = 0;
      bool valid = true;
      for (const unsigned char character : attribute.value) {
        if (character < '0' || character > '9') {
          valid = false;
          break;
        }
        const size_t digit = static_cast<size_t>(character - '0');
        if (command_index >
            (std::numeric_limits<size_t>::max() - digit) / 10u) {
          valid = false;
          break;
        }
        command_index = command_index * 10u + digit;
      }
      if (!valid || command_index > command_nodes.size()) continue;
      const size_t node_index = command_index == command_nodes.size()
                                    ? output->nodes_.size()
                                    : command_nodes[command_index];
      attribute.value = std::to_string(node_index);
    }
  }

  if (!BuildLinks(output, error)) return false;
  ClearError(error);
  return true;
}

bool BuildLinks(IetDocument* document, IetParseError* error) {
  static const std::unordered_set<std::string> kPairedTags = {
      "chgmsg", "chgmsg_name", "comic", "font", "if", "lang", "link",
      "link2", "loop", "ruby", "selectbtn", "tweenset", "voice"};
  std::unordered_map<std::string, std::vector<size_t>> open_tags;
  struct IfFrame {
    size_t opener = kNoNode;
    size_t previous_branch = kNoNode;
    std::vector<size_t> branches;
  };
  std::vector<IfFrame> if_stack;

  for (size_t index = 0; index < document->nodes_.size(); ++index) {
    IetNode& node = document->nodes_[index];
    if (node.type != IetNodeType::kTag) continue;
    const bool has_compiled_target =
        node.FindAttribute("index") != nullptr &&
        (node.name == "if" || node.name == "elseif" ||
         node.name == "else" || node.name == "loop");
    if (node.name == "if" && !node.closing) {
      if (has_compiled_target) continue;
      if_stack.push_back({index, index, {index}});
      continue;
    }
    if ((node.name == "elseif" || node.name == "else") && !node.closing) {
      if (has_compiled_target) continue;
      if (if_stack.empty()) {
        SetError(error, document->source_name_, node.line, node.column,
                 node.name + " appears outside an if block");
        return false;
      }
      if_stack.back().branches.push_back(index);
      document->nodes_[if_stack.back().previous_branch].next_branch = index;
      if_stack.back().previous_branch = index;
      continue;
    }
    if (node.name == "if" && node.closing) {
      if (if_stack.empty()) {
        SetError(error, document->source_name_, node.line, node.column,
                 "closing if appears without an opening if");
        return false;
      }
      IfFrame frame = std::move(if_stack.back());
      if_stack.pop_back();
      document->nodes_[frame.previous_branch].next_branch = index;
      node.matching_node = frame.opener;
      for (const size_t branch : frame.branches) {
        document->nodes_[branch].matching_node = index;
      }
      continue;
    }
    if (kPairedTags.find(node.name) == kPairedTags.end()) continue;
    if (!node.closing) {
      if (node.name == "loop" && has_compiled_target) continue;
      open_tags[node.name].push_back(index);
    } else {
      auto& stack = open_tags[node.name];
      if (stack.empty()) {
        // Formatting state is allowed to cross call/file boundaries in Artemis
        // (notably chgmsg/font), so an unmatched local close is valid.
        continue;
      }
      const size_t opener = stack.back();
      stack.pop_back();
      node.matching_node = opener;
      document->nodes_[opener].matching_node = index;
    }
  }
  if (!if_stack.empty()) {
    const auto& node = document->nodes_[if_stack.back().opener];
    SetError(error, document->source_name_, node.line, node.column,
             "if block is not closed");
    return false;
  }
  return true;
}

namespace {

}  // namespace

const IetAttribute* IetNode::FindAttribute(
    const std::string& attribute_name) const {
  const std::string normalized = NormalizeAscii(attribute_name);
  const auto found = std::find_if(attributes.begin(), attributes.end(),
                                  [&](const IetAttribute& attribute) {
                                    return attribute.name == normalized;
                                  });
  return found != attributes.end() ? &*found : nullptr;
}

size_t IetDocument::FindLabel(const std::string& name) const {
  const auto found = labels_.find(NormalizeAscii(name));
  return found != labels_.end() ? found->second : kNoNode;
}

bool IetParser::Parse(const std::string& source_name, const uint8_t* data,
                      size_t size, IetDocument* output,
                      IetParseError* error) const {
  ClearError(error);
  if (output == nullptr || (data == nullptr && size != 0)) {
    SetError(error, source_name, 1, 1, "invalid parser input/output");
    return false;
  }
  *output = {};
  output->source_name_ = source_name;
  if (IsCompiledAsb(data, size)) {
    return ParseCompiledAsb(source_name, data, size, output, error);
  }
  std::string_view source(reinterpret_cast<const char*>(data), size);
  size_t cursor = 0;
  if (source.size() >= 3 && static_cast<uint8_t>(source[0]) == 0xefu &&
      static_cast<uint8_t>(source[1]) == 0xbbu &&
      static_cast<uint8_t>(source[2]) == 0xbfu) {
    cursor = 3;
  }
  uint32_t line = 1;
  uint32_t column = 1;
  bool line_start = true;
  std::string pending_text;
  uint32_t pending_line = 1;
  uint32_t pending_column = 1;
  auto flush_text = [&]() {
    if (!pending_text.empty() && !OnlyWhitespace(pending_text)) {
      IetNode node;
      node.type = IetNodeType::kText;
      node.text = std::move(pending_text);
      node.line = pending_line;
      node.column = pending_column;
      output->nodes_.push_back(std::move(node));
    }
    pending_text.clear();
  };

  while (cursor < source.size()) {
    if (line_start) {
      size_t content = cursor;
      while (content < source.size() &&
             (source[content] == ' ' || source[content] == '\t')) {
        ++content;
      }
      if (StartsWithInsensitive(source, content, "//") ||
          (content < source.size() && source[content] == ';')) {
        flush_text();
        const size_t end = source.find('\n', content);
        const size_t next = end == std::string_view::npos ? source.size() : end + 1u;
        AdvancePosition(source, cursor, next, &line, &column);
        cursor = next;
        line_start = true;
        continue;
      }
      if (content < source.size() && source[content] == '*') {
        flush_text();
        size_t end = content + 1u;
        while (end < source.size() && !IsAsciiSpace(source[end])) ++end;
        IetNode node;
        node.type = IetNodeType::kLabel;
        node.original_name =
            std::string(source.substr(content + 1u, end - content - 1u));
        node.name = NormalizeAscii(node.original_name);
        node.line = line;
        node.column = static_cast<uint32_t>(content - cursor + 1u);
        if (node.name.empty()) {
          SetError(error, source_name, node.line, node.column,
                   "label name is empty");
          return false;
        }
        // Some shipped Artemis scripts contain duplicate labels. The native
        // parser resolves the first occurrence in file order.
        output->labels_.emplace(node.name, output->nodes_.size());
        output->nodes_.push_back(std::move(node));
        const size_t line_end = source.find('\n', end);
        const size_t next = line_end == std::string_view::npos
                                ? source.size()
                                : line_end + 1u;
        AdvancePosition(source, cursor, next, &line, &column);
        cursor = next;
        line_start = true;
        continue;
      }
      if (content < source.size() && source[content] == '@') {
        size_t after = content + 1u;
        while (after < source.size() && source[after] != '\n' &&
               IsAsciiSpace(source[after])) {
          ++after;
        }
        if (after == source.size() || source[after] == '\n' ||
            StartsWithInsensitive(source, after, "//")) {
          flush_text();
          IetNode node;
          node.type = IetNodeType::kAtMark;
          node.name = "@";
          node.line = line;
          node.column = static_cast<uint32_t>(content - cursor + 1u);
          output->nodes_.push_back(std::move(node));
          const size_t line_end = source.find('\n', after);
          const size_t next = line_end == std::string_view::npos
                                  ? source.size()
                                  : line_end + 1u;
          AdvancePosition(source, cursor, next, &line, &column);
          cursor = next;
          line_start = true;
          continue;
        }
      }
    }

    if (StartsWithInsensitive(source, cursor, "/*")) {
      flush_text();
      const size_t comment_end = source.find("*/", cursor + 2u);
      if (comment_end == std::string_view::npos) {
        SetError(error, source_name, line, column,
                 "block comment is not terminated");
        return false;
      }
      const size_t next = comment_end + 2u;
      AdvancePosition(source, cursor, next, &line, &column);
      cursor = next;
      line_start = cursor == 0 || source[cursor - 1u] == '\n';
      continue;
    }

    if (source[cursor] == '[') {
      flush_text();
      const uint32_t tag_line = line;
      const uint32_t tag_column = column;
      size_t end = cursor + 1u;
      char quote = 0;
      bool expect_attribute_value = false;
      for (; end < source.size(); ++end) {
        const char value = source[end];
        if (quote != 0) {
          if (value == '\\' && end + 1u < source.size()) {
            ++end;
          } else if (value == quote) {
            quote = 0;
          }
        } else if (value == '=') {
          expect_attribute_value = true;
        } else if ((value == '"' || value == '\'') &&
                   expect_attribute_value) {
          quote = value;
          expect_attribute_value = false;
        } else if (value == ']') {
          break;
        } else if (!IsAsciiSpace(value)) {
          expect_attribute_value = false;
        }
      }
      if (end == source.size()) {
        SetError(error, source_name, tag_line, tag_column,
                 "tag is not terminated by ]");
        return false;
      }
      IetNode node;
      node.type = IetNodeType::kTag;
      node.line = tag_line;
      node.column = tag_column;
      std::string parse_message;
      if (!ParseTagBody(source.substr(cursor + 1u, end - cursor - 1u), &node,
                        &parse_message)) {
        SetError(error, source_name, tag_line, tag_column,
                 std::move(parse_message));
        return false;
      }
      const size_t after_tag = end + 1u;
      AdvancePosition(source, cursor, after_tag, &line, &column);
      cursor = after_tag;
      line_start = false;

      if (node.name == "lua" && !node.closing) {
        const size_t lua_end = [&]() {
          for (size_t search = cursor; search < source.size(); ++search) {
            if (source[search] == '[' &&
                StartsWithInsensitive(source, search, "[/lua]")) {
              return search;
            }
          }
          return std::string_view::npos;
        }();
        if (lua_end == std::string_view::npos) {
          SetError(error, source_name, tag_line, tag_column,
                   "lua block is not closed");
          return false;
        }
        node.type = IetNodeType::kLua;
        node.text = std::string(source.substr(cursor, lua_end - cursor));
        output->nodes_.push_back(std::move(node));
        const size_t close_end = lua_end + 6u;
        AdvancePosition(source, cursor, close_end, &line, &column);
        cursor = close_end;
        line_start = false;
      } else {
        output->nodes_.push_back(std::move(node));
      }
      continue;
    }

    if (StartsWithInsensitive(source, cursor, "//") &&
        (cursor == 0 || source[cursor - 1u] == ' ' ||
         source[cursor - 1u] == '\t' || source[cursor - 1u] == ']')) {
      flush_text();
      const size_t end = source.find('\n', cursor);
      const size_t next = end == std::string_view::npos ? source.size() : end + 1u;
      AdvancePosition(source, cursor, next, &line, &column);
      cursor = next;
      line_start = true;
      continue;
    }

    if (pending_text.empty()) {
      pending_line = line;
      pending_column = column;
    }
    const char value = source[cursor++];
    if (value == '\r' || value == '\n') {
      // CArtemisParser passes one physical source line at a time to Text(),
      // so the source separator itself never becomes print data. Visible
      // line breaks are explicit rt commands (commonly wrapped by an l
      // macro). Keeping the separator here adds a second linefeed whenever
      // authored text follows an explicit [l] on the next source line.
      flush_text();
      if (value == '\r' && cursor < source.size() &&
          source[cursor] == '\n') {
        ++cursor;
      }
      ++line;
      column = 1;
      line_start = true;
    } else {
      pending_text.push_back(value);
      ++column;
      line_start = false;
    }
  }
  flush_text();
  if (!BuildLinks(output, error)) return false;
  ClearError(error);
  return true;
}

}  // namespace aetherinternal::artemis::script
