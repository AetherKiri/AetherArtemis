#include "ArtemisScriptEngine.h"

#if defined(__ANDROID__)
#include <android/log.h>
#define AETHER_SCRIPT_DIAG(message) \
  __android_log_print(ANDROID_LOG_INFO, "AetherArtemisDiag", "%s", message)
#else
#define AETHER_SCRIPT_DIAG(message) ((void)0)
#endif

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <utility>

#include <boost/locale/encoding.hpp>

#include "LocalTextTranslation.h"
#include "Sha1.h"

namespace aetherinternal::artemis::runtime {
namespace {

std::string ToString(const std::vector<uint8_t>& bytes) {
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::optional<size_t> CompiledBranchTarget(const script::IetNode& node) {
  const script::IetAttribute* attribute = node.FindAttribute("index");
  if (attribute == nullptr || !attribute->has_value || attribute->value.empty()) {
    return std::nullopt;
  }
  char* end = nullptr;
  const unsigned long long parsed =
      std::strtoull(attribute->value.c_str(), &end, 10);
  if (end == attribute->value.c_str() || *end != '\0' ||
      parsed > std::numeric_limits<size_t>::max()) {
    return std::nullopt;
  }
  return static_cast<size_t>(parsed);
}

bool EndsWithInsensitive(const std::string& value, const std::string& suffix) {
  if (value.size() < suffix.size()) return false;
  const size_t offset = value.size() - suffix.size();
  for (size_t index = 0; index < suffix.size(); ++index) {
    if (std::tolower(static_cast<unsigned char>(value[offset + index])) !=
        std::tolower(static_cast<unsigned char>(suffix[index]))) {
      return false;
    }
  }
  return true;
}

std::vector<std::string> ExtractScenarioStrings(const std::string& source) {
  constexpr size_t kMaximumScenarioStrings = 8192;
  const auto looks_like_dialogue = [](const std::string& value) {
    size_t latin = 0;
    bool non_ascii = false;
    bool whitespace = false;
    for (const unsigned char character : value) {
      non_ascii = non_ascii || character >= 0x80u;
      whitespace = whitespace || std::isspace(character) != 0;
      latin += (character >= 'A' && character <= 'Z') ||
               (character >= 'a' && character <= 'z');
    }
    // Japanese/Chinese/Korean scenario text is unambiguous here. For an
    // ASCII scenario, require sentence-like whitespace so identifiers,
    // command names, block labels and asset paths do not consume model time.
    return non_ascii || (latin >= 3 && whitespace);
  };
  std::vector<std::string> result;
  result.reserve(256);
  for (size_t index = 0;
       index < source.size() && result.size() < kMaximumScenarioStrings;) {
    const char quote = source[index++];
    if (quote != '\'' && quote != '"') continue;
    std::string value;
    bool closed = false;
    while (index < source.size()) {
      const char character = source[index++];
      if (character == quote) {
        closed = true;
        break;
      }
      if (character != '\\' || index >= source.size()) {
        value.push_back(character);
        continue;
      }
      const char escaped = source[index++];
      switch (escaped) {
        case 'n': value.push_back('\n'); break;
        case 'r': value.push_back('\r'); break;
        case 't': value.push_back('\t'); break;
        case '\\': value.push_back('\\'); break;
        case '\'': value.push_back('\''); break;
        case '"': value.push_back('"'); break;
        default:
          value.push_back('\\');
          value.push_back(escaped);
          break;
      }
    }
    if (closed && looks_like_dialogue(value)) {
      result.push_back(std::move(value));
    }
  }
  return result;
}

bool IsOrdinarySaveExcludedVariable(const std::string& name) {
  // All three native CArtemisVariables::Serialize implementations build the
  // field-2 map after rejecting names prefixed by g., s., or t.  Global
  // variables use the separate BOWG store, system values are reconstructed,
  // and temporary values intentionally disappear across a save round-trip.
  return name.size() >= 2u && name[1] == '.' &&
         (name[0] == 'g' || name[0] == 's' || name[0] == 't');
}

bool IsGlobalOrSystemVariable(const std::string& name) {
  return name == "g" || name == "s" || name.rfind("g.", 0) == 0 ||
         name.rfind("s.", 0) == 0;
}

VariableStore::Frame OrdinarySaveVariables(
    const VariableStore::Frame& values) {
  VariableStore::Frame serialized;
  serialized.reserve(values.size());
  for (const auto& value : values) {
    if (!IsOrdinarySaveExcludedVariable(value.first)) {
      serialized.emplace(value.first, value.second);
    }
  }
  return serialized;
}

std::string NormalizePath(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  while (path.rfind("./", 0) == 0) path.erase(0, 2);
  return path;
}

std::string CompactLua(const std::string& source) {
  std::string result;
  result.reserve(source.size());
  for (const unsigned char character : source) {
    if (!std::isspace(character)) result.push_back(static_cast<char>(character));
  }
  return result;
}

bool LuaBlockDefinesFunction(const std::string& source,
                             const std::string& function) {
  const std::string compact = CompactLua(source);
  if (compact.find("function" + function + "(") != std::string::npos ||
      compact.find(function + "=function(") != std::string::npos) {
    return true;
  }
  const size_t dot = function.rfind('.');
  if (dot == std::string::npos) return false;
  const std::string table = function.substr(0, dot);
  const std::string field = function.substr(dot + 1u);
  return compact.find(table + "[\"" + field + "\"]=function(") !=
             std::string::npos ||
         compact.find(table + "['" + field + "']=function(") !=
             std::string::npos;
}

std::vector<std::string> ExplodeEscapedCsv(const std::string& source) {
  // CArtemis::CommandTag calls CStringUtil::Explode with comma as the
  // delimiter and backslash as the escape string.  Empty fields are retained
  // because they are valid command attribute values.
  std::vector<std::string> fields;
  std::string field;
  bool escaped = false;
  for (const char character : source) {
    if (escaped) {
      field.push_back(character);
      escaped = false;
    } else if (character == '\\') {
      escaped = true;
    } else if (character == ',') {
      fields.push_back(std::move(field));
      field.clear();
    } else {
      field.push_back(character);
    }
  }
  if (escaped) field.push_back('\\');
  fields.push_back(std::move(field));
  return fields;
}

std::string TrimAscii(std::string value) {
  const auto space = [](unsigned char character) {
    return std::isspace(character) != 0;
  };
  value.erase(value.begin(),
              std::find_if(value.begin(), value.end(),
                           [&](unsigned char character) {
                             return !space(character);
                           }));
  value.erase(std::find_if(value.rbegin(), value.rend(),
                           [&](unsigned char character) {
                             return !space(character);
                           }).base(),
              value.end());
  return value;
}

std::string LowerAscii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char character) {
                   return character < 0x80u
                              ? static_cast<char>(std::tolower(character))
                              : static_cast<char>(character);
                 });
  return value;
}

std::string QuoteIetValue(const std::string& value) {
  std::string quoted = "\"";
  quoted.reserve(value.size() + 2u);
  for (const char character : value) {
    if (character == '\\' || character == '"') quoted.push_back('\\');
    if (character == '\n') {
      quoted += "\\n";
    } else if (character == '\r') {
      quoted += "\\r";
    } else if (character == '\t') {
      quoted += "\\t";
    } else {
      quoted.push_back(character);
    }
  }
  quoted.push_back('"');
  return quoted;
}

size_t Utf8CodePointSize(const std::string& source, size_t offset) {
  const unsigned char lead = static_cast<unsigned char>(source[offset]);
  size_t size = 1;
  if ((lead & 0xe0u) == 0xc0u) size = 2;
  else if ((lead & 0xf0u) == 0xe0u) size = 3;
  else if ((lead & 0xf8u) == 0xf0u) size = 4;
  if (offset + size > source.size()) return 1;
  for (size_t index = 1; index < size; ++index) {
    if ((static_cast<unsigned char>(source[offset + index]) & 0xc0u) !=
        0x80u) {
      return 1;
    }
  }
  return size;
}

std::vector<std::string> ExplodeNative(const std::string& source,
                                       const std::string& delimiter,
                                       const std::string& escape) {
  // CStringUtil::Explode in all three native libraries starts with one empty
  // field, treats every byte in `escape` as an escape introducer, and matches
  // `delimiter` as a complete string. Escaping a newline is a continuation;
  // otherwise the next encoded character is copied without testing it as a
  // delimiter. The runtime keeps script text in UTF-8, so advance over a
  // complete UTF-8 code point for that encoded-character operation.
  std::vector<std::string> fields(1);
  size_t offset = 0;
  while (offset < source.size()) {
    const unsigned char character =
        static_cast<unsigned char>(source[offset]);
    if (!escape.empty() &&
        escape.find(static_cast<char>(character)) != std::string::npos) {
      ++offset;
      if (offset == source.size()) break;
      if (source[offset] == '\n') {
        ++offset;
        continue;
      }
      const size_t encoded_size = Utf8CodePointSize(source, offset);
      fields.back().append(source, offset, encoded_size);
      offset += encoded_size;
      continue;
    }
    if (!delimiter.empty() &&
        source.compare(offset, delimiter.size(), delimiter) == 0) {
      fields.emplace_back();
      offset += delimiter.size();
      continue;
    }
    const size_t encoded_size = Utf8CodePointSize(source, offset);
    fields.back().append(source, offset, encoded_size);
    offset += encoded_size;
  }
  return fields;
}

void ReplaceAll(std::string* value, const std::string& from,
                const std::string& to) {
  size_t position = 0;
  while ((position = value->find(from, position)) != std::string::npos) {
    value->replace(position, from.size(), to);
    position += to.size();
  }
}

std::string TwoDigits(int value) {
  char buffer[8]{};
  std::snprintf(buffer, sizeof(buffer), "%02d", value);
  return buffer;
}

std::string FourDigits(int value) {
  char buffer[16]{};
  std::snprintf(buffer, sizeof(buffer), "%04d", value);
  return buffer;
}

uint32_t Crc32(const uint8_t* data, size_t size) {
  uint32_t crc = 0xffffffffu;
  for (size_t index = 0; index < size; ++index) {
    crc ^= data[index];
    for (unsigned bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1u) ^ (0xedb88320u &
                           static_cast<uint32_t>(-(static_cast<int32_t>(crc & 1u))));
    }
  }
  return ~crc;
}

std::string EncodeBase64(const uint8_t* data, size_t size) {
  static constexpr char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string result;
  result.reserve(((size + 2u) / 3u) * 4u);
  size_t offset = 0;
  while (offset + 3u <= size) {
    const uint32_t value = (static_cast<uint32_t>(data[offset]) << 16u) |
                           (static_cast<uint32_t>(data[offset + 1u]) << 8u) |
                           static_cast<uint32_t>(data[offset + 2u]);
    result.push_back(kAlphabet[(value >> 18u) & 0x3fu]);
    result.push_back(kAlphabet[(value >> 12u) & 0x3fu]);
    result.push_back(kAlphabet[(value >> 6u) & 0x3fu]);
    result.push_back(kAlphabet[value & 0x3fu]);
    offset += 3u;
  }
  const size_t remaining = size - offset;
  if (remaining == 1u) {
    const uint32_t value = static_cast<uint32_t>(data[offset]) << 16u;
    result.push_back(kAlphabet[(value >> 18u) & 0x3fu]);
    result.push_back(kAlphabet[(value >> 12u) & 0x3fu]);
    result.append("==");
  } else if (remaining == 2u) {
    const uint32_t value = (static_cast<uint32_t>(data[offset]) << 16u) |
                           (static_cast<uint32_t>(data[offset + 1u]) << 8u);
    result.push_back(kAlphabet[(value >> 18u) & 0x3fu]);
    result.push_back(kAlphabet[(value >> 12u) & 0x3fu]);
    result.push_back(kAlphabet[(value >> 6u) & 0x3fu]);
    result.push_back('=');
  }
  return result;
}

std::string HmacSha1Base64Native(const std::string& key,
                                 const std::string& message) {
  // CStringUtil::HmacSha1Base64 in all inspected Artemis builds has this
  // observable early return. It is likely an original implementation bug,
  // but scripts can depend on it, so compatibility requires retaining it.
  if (key.size() <= 19u) return {};

  std::array<uint8_t, 64> key_block{};
  if (key.size() > key_block.size()) {
    const auto digest = storage::ComputeSha1(key.data(), key.size());
    std::copy(digest.begin(), digest.end(), key_block.begin());
  } else {
    std::memcpy(key_block.data(), key.data(), key.size());
  }

  std::array<uint8_t, 64> inner_pad{};
  std::array<uint8_t, 64> outer_pad{};
  for (size_t index = 0; index < key_block.size(); ++index) {
    inner_pad[index] = static_cast<uint8_t>(key_block[index] ^ 0x36u);
    outer_pad[index] = static_cast<uint8_t>(key_block[index] ^ 0x5cu);
  }

  storage::Sha1 inner;
  inner.Update(inner_pad.data(), inner_pad.size());
  inner.Update(message.data(), message.size());
  const auto inner_digest = inner.Finalize();

  storage::Sha1 outer;
  outer.Update(outer_pad.data(), outer_pad.size());
  outer.Update(inner_digest.data(), inner_digest.size());
  const auto digest = outer.Finalize();
  return EncodeBase64(digest.data(), digest.size());
}

bool IsUrlUnreserved(uint8_t character) {
  return (character >= '0' && character <= '9') ||
         (character >= 'A' && character <= 'Z') ||
         (character >= 'a' && character <= 'z') || character == '-' ||
         character == '.' || character == '_' || character == '~';
}

std::string UrlEncodeNative(const std::string& source) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string result;
  result.reserve(source.size());
  for (const uint8_t character : source) {
    // CUrl::Encode accepts a C string and therefore stops at the first NUL.
    if (character == 0u) break;
    if (IsUrlUnreserved(character)) {
      result.push_back(static_cast<char>(character));
    } else {
      result.push_back('%');
      result.push_back(kHex[character >> 4u]);
      result.push_back(kHex[character & 0x0fu]);
    }
  }
  return result;
}

int HexDigitValue(char character) {
  if (character >= '0' && character <= '9') return character - '0';
  if (character >= 'A' && character <= 'F') return character - 'A' + 10;
  if (character >= 'a' && character <= 'f') return character - 'a' + 10;
  return 0;
}

std::string UrlDecodeNative(const std::string& source) {
  std::string result;
  result.reserve(source.size());
  for (size_t offset = 0; offset < source.size();) {
    const char character = source[offset];
    if (character == '\0') break;
    if (character == '%' && offset + 2u < source.size()) {
      const int value = (HexDigitValue(source[offset + 1u]) << 4) |
                        HexDigitValue(source[offset + 2u]);
      result.push_back(static_cast<char>(value));
      offset += 3u;
    } else if (character == '+') {
      result.push_back(' ');
      ++offset;
    } else {
      result.push_back(character);
      ++offset;
    }
  }
  return result;
}

void AppendUtf8CodePoint(uint32_t code_point, std::string* result) {
  if (code_point <= 0x7fu) {
    result->push_back(static_cast<char>(code_point));
  } else if (code_point <= 0x7ffu) {
    result->push_back(static_cast<char>(0xc0u | (code_point >> 6u)));
    result->push_back(static_cast<char>(0x80u | (code_point & 0x3fu)));
  } else if (code_point <= 0xffffu) {
    result->push_back(static_cast<char>(0xe0u | (code_point >> 12u)));
    result->push_back(
        static_cast<char>(0x80u | ((code_point >> 6u) & 0x3fu)));
    result->push_back(static_cast<char>(0x80u | (code_point & 0x3fu)));
  } else if (code_point <= 0x10ffffu) {
    result->push_back(static_cast<char>(0xf0u | (code_point >> 18u)));
    result->push_back(
        static_cast<char>(0x80u | ((code_point >> 12u) & 0x3fu)));
    result->push_back(
        static_cast<char>(0x80u | ((code_point >> 6u) & 0x3fu)));
    result->push_back(static_cast<char>(0x80u | (code_point & 0x3fu)));
  }
}

std::string CharacterReferenceToUtf8Native(const std::string& source) {
  std::string result;
  result.reserve(source.size());
  size_t offset = 0;
  while (offset < source.size() && source[offset] != '\0') {
    if (source[offset] != '&' || offset + 1u >= source.size() ||
        source[offset + 1u] != '#') {
      result.push_back(source[offset++]);
      continue;
    }

    size_t digits = offset + 2u;
    int base = 10;
    if (digits < source.size() &&
        (source[digits] == 'x' || source[digits] == 'X')) {
      ++digits;
      base = 16;
    }
    const char* begin = source.c_str() + digits;
    char* end = nullptr;
    const unsigned long code_point = std::strtoul(begin, &end, base);
    AppendUtf8CodePoint(static_cast<uint32_t>(code_point), &result);
    // Native advances one byte beyond strtoul's end pointer without checking
    // that it is a semicolon.
    const size_t parsed_end = static_cast<size_t>(end - source.c_str());
    offset = std::min(source.size(), parsed_end + 1u);
  }
  return result;
}

size_t Utf8CharacterWidth(const std::string& value, size_t offset) {
  if (offset >= value.size()) return 0;
  const uint8_t lead = static_cast<uint8_t>(value[offset]);
  if ((lead & 0x80u) == 0) return 1;
  size_t leading_ones = 0;
  for (uint8_t mask = 0x80u; mask != 0 && (lead & mask) != 0;
       mask >>= 1u) {
    ++leading_ones;
  }
  // CStringUtil's UTF-8 walker treats continuation and malformed lead bytes
  // as one character. Valid multi-byte leads advance by their lead-bit count.
  const size_t width = leading_ones >= 2u ? leading_ones : 1u;
  return std::min(width, value.size() - offset);
}

size_t Utf8CharacterCount(const std::string& value) {
  size_t count = 0;
  for (size_t offset = 0; offset < value.size();) {
    offset += Utf8CharacterWidth(value, offset);
    ++count;
  }
  return count;
}

size_t Utf8ByteOffset(const std::string& value, size_t character_offset) {
  size_t offset = 0;
  while (offset < value.size() && character_offset != 0) {
    offset += Utf8CharacterWidth(value, offset);
    --character_offset;
  }
  return offset;
}

enum class NativeTextEncoding {
  kShiftJis,
  kJis,
  kEucJp,
  kUtf8,
};

std::optional<NativeTextEncoding> ParseNativeTextEncoding(
    const std::string& name) {
  // CArtemis::CommandVar compares these spellings byte-for-byte in all three
  // inspected libraries. Keep the native case-sensitive vocabulary instead
  // of accepting aliases which the original command rejects.
  if (name == "sjis") return NativeTextEncoding::kShiftJis;
  if (name == "jis") return NativeTextEncoding::kJis;
  if (name == "euc") return NativeTextEncoding::kEucJp;
  if (name == "utf8") return NativeTextEncoding::kUtf8;
  return std::nullopt;
}

const char* BoostTextEncodingName(NativeTextEncoding encoding) {
  switch (encoding) {
    // Babel's enum value 3 is backed by its CP932 Shift-JIS engine, not the
    // smaller strict JIS X 0208 character set.
    case NativeTextEncoding::kShiftJis: return "CP932";
    case NativeTextEncoding::kJis: return "ISO-2022-JP";
    case NativeTextEncoding::kEucJp: return "EUC-JP";
    case NativeTextEncoding::kUtf8: return "UTF-8";
  }
  return "UTF-8";
}

bool ConvertTextEncoding(const std::string& source,
                         NativeTextEncoding from,
                         NativeTextEncoding to,
                         std::string* result) {
  if (result == nullptr) return false;
  if (from == to || source.empty()) {
    *result = source;
    return true;
  }
  try {
    *result = boost::locale::conv::between(
        source, BoostTextEncodingName(to), BoostTextEncodingName(from),
        boost::locale::conv::stop);
    return true;
  } catch (const boost::locale::conv::conversion_error&) {
    return false;
  } catch (const boost::locale::conv::invalid_charset_error&) {
    return false;
  }
}

bool LooksLikeIso2022Jp(const std::string& source) {
  for (size_t index = 0; index + 2u < source.size(); ++index) {
    if (static_cast<uint8_t>(source[index]) != 0x1bu) continue;
    const char second = source[index + 1u];
    const char third = source[index + 2u];
    if ((second == '$' && (third == '@' || third == 'B')) ||
        (second == '(' && (third == 'B' || third == 'J' || third == 'I'))) {
      return true;
    }
  }
  return false;
}

bool LooksStructurallyLikeEucJp(const std::string& source) {
  bool found_multibyte = false;
  for (size_t index = 0; index < source.size();) {
    const uint8_t first = static_cast<uint8_t>(source[index]);
    if (first <= 0x7fu) {
      ++index;
      continue;
    }
    if (first == 0x8eu && index + 1u < source.size()) {
      const uint8_t second = static_cast<uint8_t>(source[index + 1u]);
      if (second < 0xa1u || second > 0xdfu) return false;
      found_multibyte = true;
      index += 2u;
      continue;
    }
    if (first == 0x8fu && index + 2u < source.size()) {
      const uint8_t second = static_cast<uint8_t>(source[index + 1u]);
      const uint8_t third = static_cast<uint8_t>(source[index + 2u]);
      if (second < 0xa1u || second > 0xfeu || third < 0xa1u ||
          third > 0xfeu) {
        return false;
      }
      found_multibyte = true;
      index += 3u;
      continue;
    }
    if (first >= 0xa1u && first <= 0xfeu && index + 1u < source.size()) {
      const uint8_t second = static_cast<uint8_t>(source[index + 1u]);
      if (second < 0xa1u || second > 0xfeu) return false;
      found_multibyte = true;
      index += 2u;
      continue;
    }
    return false;
  }
  return found_multibyte;
}

bool IsStrictlyDecodable(const std::string& source,
                         NativeTextEncoding encoding) {
  try {
    (void)boost::locale::conv::to_utf<wchar_t>(
        source, BoostTextEncodingName(encoding), boost::locale::conv::stop);
    return true;
  } catch (const boost::locale::conv::conversion_error&) {
    return false;
  } catch (const boost::locale::conv::invalid_charset_error&) {
    return false;
  }
}

NativeTextEncoding DetectNativeTextEncoding(const std::string& source) {
  // The compatible library exposes Babel's analyze_base_encoding directly;
  // the main and compatible-v2 libraries call the same imported routine.
  // It recognizes ISO-2022 escape state first, then scores UTF-8, CP932 and
  // EUC-JP. Mirror those externally observable decisions while using strict
  // decoders to reject impossible candidates.
  if (LooksLikeIso2022Jp(source) &&
      IsStrictlyDecodable(source, NativeTextEncoding::kJis)) {
    return NativeTextEncoding::kJis;
  }
  if (IsStrictlyDecodable(source, NativeTextEncoding::kUtf8)) {
    return NativeTextEncoding::kUtf8;
  }
  const bool euc = IsStrictlyDecodable(source, NativeTextEncoding::kEucJp);
  const bool shift_jis =
      IsStrictlyDecodable(source, NativeTextEncoding::kShiftJis);
  if (euc && (!shift_jis || LooksStructurallyLikeEucJp(source))) {
    return NativeTextEncoding::kEucJp;
  }
  if (shift_jis) return NativeTextEncoding::kShiftJis;
  if (euc) return NativeTextEncoding::kEucJp;
  return NativeTextEncoding::kUtf8;
}

const std::vector<std::string>& CommonNativeBuiltinCommands() {
  static const std::vector<std::string> commands = {
      "backlog", "tag", "stop", "jump", "call", "return", "exit",
      "lua", "calllua", "callnative", "debug", "debugprint",
      "debugreload", "dialog", "caption", "statusbar", "openbrowser",
      "keyconfig", "mouse", "rclick", "avoid", "autosave", "save",
      "load", "unison", "reset", "slider", "uidel", "@", "wait",
      "print", "rt", "rp", "scein", "sceout", "fontdefault",
      "fontinit", "font", "/font", "scetween", "prohibit", "indent",
      "wordparts", "ruby", "/ruby", "link", "/link", "linkreset",
      "linkenable", "linkdisable", "chgmsg", "/chgmsg", "backloglayer",
      "writebacklog", "glyph", "ime", "automode", "skip",
      "alreadyread", "hide", "exec", "lyc", "lydel", "lyrename",
      "lyprop", "lyevent", "lydrag", "lyedit", "lysave", "lytween",
      "lytweendel", "tweenset", "/tweenset", "anime", "animedel",
      "setonclick", "delonclick", "setonrollover", "delonrollover",
      "setonrollout", "delonrollout", "setondragin", "delondragin",
      "setondrag", "delondrag", "setondragout", "delondragout",
      "setonpush", "delonpush", "setonautomodein", "delonautomodein",
      "setonautomodeout", "delonautomodeout", "setoncommandskipin",
      "deloncommandskipin", "setoncommandskipout", "deloncommandskipout",
      "setoncontrolskipin", "deloncontrolskipin", "setoncontrolskipout",
      "deloncontrolskipout", "setonhidein", "delonhidein", "setonhideout",
      "delonhideout", "setonbacklogin", "delonbacklogin",
      "setonbacklogout", "delonbacklogout", "setonwindowbutton",
      "delonwindowbutton", "setondirchg", "delondirchg",
      "setonvideofinish", "delonvideofinish", "setonsoundfinish",
      "delonsoundfinish", "flip", "trans", "takess", "savess",
      "splay", "sfadein", "sfadeout", "sstop", "sxfade", "sfade",
      "span", "seplay", "sefadein", "sefadeout", "sestop", "sefade",
      "sepan", "voice", "/voice", "video", "vibrate", "var", "if",
      "elseif", "loop", "file", "httpget", "httppost", "purchase",
      "trophy", "macroadd", "macrodel", "goto"};
  return commands;
}

bool IsRegisteredNativeBuiltinCommand(
    const std::string& command,
    script::ArtemisNativeVariant variant) {
  // CArtemis registers this command table in all three inspected native
  // constructors. Native dispatch order is Lua filter, built-in table, then
  // script macro, so this list also prevents a same-named macro from
  // shadowing an engine command.
  const auto& commands = CommonNativeBuiltinCommands();
  if (std::find(commands.begin(), commands.end(), command) != commands.end()) {
    return true;
  }
  if (command == "lyshader") {
    return variant != script::ArtemisNativeVariant::kCompatible;
  }
  if (command == "indentmodify") {
    return variant == script::ArtemisNativeVariant::kCompatibleV2;
  }
  return false;
}

}  // namespace

bool ArtemisScriptEngine::IsNativeBuiltinCommand(
    const std::string& command, script::ArtemisNativeVariant variant) {
  return IsRegisteredNativeBuiltinCommand(NormalizeCommand(command), variant);
}

std::vector<std::string> ArtemisScriptEngine::NativeBuiltinCommands(
    script::ArtemisNativeVariant variant) {
  std::vector<std::string> commands = CommonNativeBuiltinCommands();
  if (variant != script::ArtemisNativeVariant::kCompatible) {
    commands.push_back("lyshader");
  }
  if (variant == script::ArtemisNativeVariant::kCompatibleV2) {
    commands.push_back("indentmodify");
  }
  std::sort(commands.begin(), commands.end());
  return commands;
}

ArtemisScriptEngine::ArtemisScriptEngine(storage::ArtemisVfs* vfs,
                                         ArtemisCommandSink* sink)
    : vfs_(vfs),
      sink_(sink),
      expressions_(&variables_),
      lua_(this),
      random_(static_cast<uint32_t>(std::time(nullptr))) {
  AETHER_SCRIPT_DIAG("ScriptEngine constructor body");
  clock_ms_ = script::LuaHost::NowMilliseconds();
  key_overrides_.fill(-1);
}

std::string ArtemisScriptEngine::NormalizeCommand(std::string command) {
  std::transform(command.begin(), command.end(), command.begin(),
                 [](unsigned char c) {
                   return c < 0x80u ? static_cast<char>(std::tolower(c))
                                    : static_cast<char>(c);
                 });
  return command;
}

const Value* ArtemisScriptEngine::Attribute(const RuntimeTag& tag,
                                            const std::string& name) {
  const auto found = tag.attributes.find(name);
  return found != tag.attributes.end() ? &found->second : nullptr;
}

bool ArtemisScriptEngine::AttributeFlag(const RuntimeTag& tag,
                                        const std::string& name,
                                        bool fallback) {
  const Value* value = Attribute(tag, name);
  return value != nullptr ? value->ToBoolean() : fallback;
}

int ArtemisScriptEngine::NativeStatusForState(ScriptRunState state) const {
  switch (state) {
    case ScriptRunState::kRunning:
    case ScriptRunState::kIdle:
      return 0;
    case ScriptRunState::kWaitingForInput:
      return 1;
    case ScriptRunState::kWaitingForTime:
      return 4;
    case ScriptRunState::kStopped:
      return 3;
    case ScriptRunState::kExited:
      return 14;
    case ScriptRunState::kError:
      return 13;
    case ScriptRunState::kWaitingForExternal:
      // CArtemis uses status 2 for stage/tween evolution, 8 for HTTP, and
      // leaves the remaining asynchronous platform operations in inert
      // statuses until their native callback rewinds execution.
      if (external_wait_reason_ == "http") return 8;
      if (external_wait_reason_ == "transition" ||
          external_wait_reason_ == "tween" ||
          external_wait_reason_ == "text_tween") {
        return 2;
      }
      if (external_wait_reason_ == "video") return 4;
      return 9;
  }
  return 0;
}

ScriptRunState ArtemisScriptEngine::StateForNativeStatus(int status) const {
  switch (status) {
    case 0:
      return ScriptRunState::kRunning;
    case 1:
      return ScriptRunState::kWaitingForInput;
    case 2:
      return ScriptRunState::kWaitingForExternal;
    case 3:
      return ScriptRunState::kStopped;
    case 4:
      return ScriptRunState::kWaitingForTime;
    case 14:
      return ScriptRunState::kExited;
    default:
      // Statuses 5..13 are native modal/asynchronous states. They do not
      // advance the scenario caret until an input or platform callback
      // restores the previous status.
      return status > 0 ? ScriptRunState::kWaitingForExternal
                        : ScriptRunState::kRunning;
  }
}

ArtemisScriptEngine::EventResumeState
ArtemisScriptEngine::CaptureEventResumeState() const {
  EventResumeState snapshot;
  snapshot.state = state_;
  snapshot.wait_until = wait_until_;
  snapshot.wait_deadline_active = wait_deadline_active_;
  snapshot.native_status = native_status_;
  snapshot.previous_native_status = previous_native_status_;
  snapshot.external_wait_reason = external_wait_reason_;
  return snapshot;
}

void ArtemisScriptEngine::RestoreEventResumeState(
    const EventResumeState& snapshot) {
  if (state_ == ScriptRunState::kWaitingForInput &&
      snapshot.state != ScriptRunState::kWaitingForInput) {
    last_input_wait_exit_reasons_ = ScriptWaitReasons();
    ++input_wait_exit_generation_;
  }
  state_ = snapshot.state;
  wait_until_ = snapshot.wait_until;
  wait_deadline_active_ = snapshot.wait_deadline_active;
  native_status_ = snapshot.native_status;
  previous_native_status_ = snapshot.previous_native_status;
  external_wait_reason_ = snapshot.external_wait_reason;
}

void ArtemisScriptEngine::SetRunState(ScriptRunState state) {
  if (state_ == ScriptRunState::kWaitingForInput &&
      state != ScriptRunState::kWaitingForInput) {
    last_input_wait_exit_reasons_ = ScriptWaitReasons();
    ++input_wait_exit_generation_;
  }
  // The native status fields are part of CCaret.  Status changes affect the
  // currently executing caret only; event_resume_states_ represents the
  // immutable CCaret copy made by StackIn and must not be updated here.
  state_ = state;
  if (state == ScriptRunState::kWaitingForInput) {
    ++input_wait_generation_;
  }
  // A public status change never implicitly carries CommandWait's private
  // deadline into the new state. CommandWait/BeginTimeWaitUntil install
  // their deadline explicitly after changing status. This is particularly
  // important for `@`: a click wait reached through a jump/call must not
  // inherit the timer from an earlier input=1 wait and auto-advance.
  wait_until_ = 0;
  wait_deadline_active_ = false;
  previous_native_status_ = native_status_;
  native_status_ = NativeStatusForState(state);
}

std::string ArtemisScriptEngine::CurrentFile() const {
  return stack_.empty() ? std::string() : stack_.back().document->path;
}

void ArtemisScriptEngine::SetError(ScriptEngineError* error,
                                   std::string message,
                                   const script::IetNode* node) {
  SetRunState(ScriptRunState::kError);
  if (error == nullptr) return;
  error->file = CurrentFile();
  error->line = node != nullptr ? node->line : 0;
  error->message = std::move(message);
}

bool ArtemisScriptEngine::Boot(const std::string& platform,
                               ScriptEngineError* error) {
  if (error != nullptr) *error = {};
  if (vfs_ == nullptr) {
    SetError(error, "Artemis VFS is not mounted");
    return false;
  }
  key_overrides_.fill(-1);
  std::vector<uint8_t> bytes;
  storage::PfError storage_error;
  if (!vfs_->ReadAll("system.ini", &bytes, &storage_error)) {
    SetError(error, storage_error.message);
    return false;
  }
  std::string config_error;
  platform_ = platform.empty() ? "WINDOWS" : platform;
  if (!ArtemisConfig::Parse(ToString(bytes), platform_, &config_, &config_error)) {
    SetError(error, config_error);
    return false;
  }
  // Native CArtemis::Init loads saveg.dat, then system.dat, and only then
  // reinstalls host-owned fixed system variables.
  LoadPersistentVariables();
  // A few Artemis releases persist the save-slot table in a native nested
  // object that older decoders cannot expose as dotted variables. The slot
  // files themselves are authoritative; seed the minimal file metadata so
  // the stock save menu can discover existing slots while richer metadata is
  // restored when available.
  if (vfs_ != nullptr) {
    for (int slot = 1; slot <= 99; ++slot) {
      const std::string stem = std::string("save") +
          (slot < 10 ? "000" : slot < 100 ? "00" : "") +
          std::to_string(slot);
      const std::string file = stem + ".dat";
      if (!vfs_->Exists(SaveLogicalPath(file))) continue;
      const std::string base = "s.saveslot." + std::to_string(slot);
      if (!variables_.Exists(base + ".file"))
        variables_.Set(base + ".file", Value(stem));
      if (!variables_.Exists(base + ".title"))
        variables_.Set(base + ".title", Value(std::string()));
      if (!variables_.Exists(base + ".text"))
        variables_.Set(base + ".text", Value(std::string()));
      if (!variables_.Exists(base + ".date"))
        variables_.Set(base + ".date", Value(int64_t{0}));
    }
  }
  RestoreSystemVariables();
  // All three native CArtemis::Init variants seed their macro-library list
  // with macro.iet before executing the configured BOOT script (main
  // 0x5c0c40, compatible 0x4ee69c, compatible-v2 0x5c16a4). Older packages
  // therefore invoke shared macros such as btn without an explicit macroadd.
  // Missing default libraries remain valid for packages that use only native
  // commands, while a present but malformed macro.iet must still fail boot.
  if (vfs_->Exists("macro.iet") && !RegisterMacros("macro.iet", error)) {
    return false;
  }
  return Start(config_.boot, {}, error);
}

void ArtemisScriptEngine::RestoreSystemVariables() {
  int64_t engine_version = 3201;
  int64_t save_data_version = 1003;
  const char* build_date = "Sun Apr 14 04:07:55 2024";
  switch (lua_.native_variant()) {
    case script::ArtemisNativeVariant::kMain:
      engine_version = 3049;
      build_date = "Mon May 9 04:37:45 2022";
      break;
    case script::ArtemisNativeVariant::kCompatible:
      engine_version = 2762;
      save_data_version = 1002;
      build_date = "Tue Jun 2 12:16:44 2020";
      break;
    case script::ArtemisNativeVariant::kCompatibleV2:
      break;
  }
  // CArtemis::SetFixedSystemVariables initializes these read-only values
  // before the startup script. The constants match the three native SOs:
  // main Rev.3049, compatible Rev.2762 and compatible-v2 Rev.3201.
  variables_.Set("s.engineversion", Value(engine_version));
  variables_.Set("s.builddate", Value(build_date));
  variables_.Set("s.minimumsupportversion", Value(int64_t{1103}));
  variables_.Set("s.savedataversion", Value(save_data_version));
  variables_.Set("s.lp64", Value(int64_t{sizeof(void*) == 8 ? 1 : 0}));
  if (NormalizeCommand(platform_) == "windows") {
    // Native Windows builds expose the host OS version as a fixed numeric
    // variable. AetherKiri's desktop Artemis provider emulates the modern
    // Windows target expected by current packages.
    variables_.Set("s.windowsversion", Value(10.0));
    variables_.Set("s.windowstouch", Value(int64_t{0}));
  }
  variables_.Set("s.screenwidth", Value(static_cast<int64_t>(config_.width)));
  variables_.Set("s.screenheight", Value(static_cast<int64_t>(config_.height)));
  const std::filesystem::path physical_save_path = PhysicalSavePath();
  variables_.Set(
      "s.savepath",
      Value(physical_save_path.empty()
                ? config_.save_path
                : physical_save_path.generic_u8string()));
  variables_.Set("s.datapath", Value(vfs_ != nullptr
                                          ? vfs_->root().generic_u8string()
                                          : std::string()));
  variables_.Set("s.charset", Value(config_.charset));
  // Native CArtemis::Init installs these output-bus defaults before the boot
  // script computes the user's saved master/category settings.
  variables_.Set("s.bgmvol", Value(int64_t{1000}));
  variables_.Set("s.sevol", Value(int64_t{1000}));
  variables_.Set("s.videovol", Value(int64_t{1000}));
}

std::string ArtemisScriptEngine::SaveLogicalPath(const std::string& file) const {
  std::string normalized = LogicalVfsPath(file);
  while (!normalized.empty() && normalized.front() == '/') {
    normalized.erase(normalized.begin());
  }
  std::string save_path = NormalizePath(config_.save_path);
  while (!save_path.empty() && save_path.back() == '/') save_path.pop_back();
  const std::string normalized_lower = NormalizeCommand(normalized);
  const std::string save_lower = NormalizeCommand(save_path);
  if (!save_path.empty() &&
      (normalized_lower == save_lower ||
       (normalized_lower.size() > save_lower.size() &&
        normalized_lower.compare(0, save_lower.size(), save_lower) == 0 &&
        normalized_lower[save_lower.size()] == '/'))) {
    return normalized;
  }
  return save_path.empty() ? normalized : save_path + "/" + normalized;
}

std::filesystem::path ArtemisScriptEngine::PhysicalSavePath() const {
  if (vfs_ == nullptr || vfs_->writable_root().empty()) return {};
  std::filesystem::path result = vfs_->writable_root();
  std::string logical = NormalizePath(config_.save_path);
  while (!logical.empty() && logical.front() == '/') logical.erase(0, 1);
  if (!logical.empty()) {
    result /= std::filesystem::u8path(logical);
  }
  return result.lexically_normal();
}

std::string ArtemisScriptEngine::LogicalVfsPath(
    const std::string& path) const {
  std::string normalized = NormalizePath(path);
  if (vfs_ == nullptr || normalized.empty()) return normalized;
  const std::filesystem::path candidate =
      std::filesystem::u8path(normalized).lexically_normal();
  if (!candidate.is_absolute()) return normalized;

  const auto relative_to = [&](const std::filesystem::path& root)
      -> std::optional<std::string> {
    if (root.empty()) return std::nullopt;
    const std::filesystem::path clean_root = root.lexically_normal();
    const std::filesystem::path relative =
        candidate.lexically_relative(clean_root);
    if (relative.empty()) return std::string();
    const std::string text = relative.generic_u8string();
    if (text == ".." || text.rfind("../", 0) == 0) return std::nullopt;
    return text;
  };
  if (const auto writable = relative_to(vfs_->writable_root())) {
    return *writable;
  }
  if (const auto game = relative_to(vfs_->root())) return *game;
  return normalized;
}

uint32_t ArtemisScriptEngine::NativeSaveVersion() const {
  return lua_.native_variant() == script::ArtemisNativeVariant::kCompatible
             ? 1002u
             : 1003u;
}

bool ArtemisScriptEngine::LoadPersistentVariables() {
  if (vfs_ == nullptr) return false;
  read_script_nodes_.clear();
  bool native_globals_loaded = false;
  bool success = true;
  const auto load_native = [&](const std::string& file,
                               const std::string& prefix,
                               bool* loaded) {
    const std::string path = SaveLogicalPath(file);
    if (!vfs_->Exists(path)) return;
    std::vector<uint8_t> bytes;
    storage::PfError storage_error;
    ArtemisStateSnapshot snapshot;
    std::string codec_error;
    if (!vfs_->ReadAll(path, &bytes, &storage_error) ||
        !ArtemisStateCodec::Decode(bytes.data(), bytes.size(), &snapshot,
                                   &codec_error)) {
      last_debug_message_ = file + " ignored: " +
                            (!codec_error.empty() ? codec_error
                                                  : storage_error.message);
      success = false;
      return;
    }
    for (auto& value : snapshot.persistent_variables) {
      if (value.first.rfind(prefix, 0) == 0) {
        variables_.Set(value.first, std::move(value.second));
      }
    }
    if (file == "saveg.dat") {
      read_script_nodes_ = std::move(snapshot.read_script_nodes);
    }
    if (loaded != nullptr) *loaded = true;
  };

  // Exact CArtemis::Init ordering in all three inspected Android libraries.
  load_native("saveg.dat", "g.", &native_globals_loaded);
  load_native("system.dat", "s.", nullptr);

  // Older runtime builds predating native sidecars used a BOWS snapshot.
  // Import it only when a valid native BOWG was not available.
  if (!native_globals_loaded) {
    std::vector<std::string> legacy_paths = {
        SaveLogicalPath(".aether-variables-v1.dat")};
    if (config_.save_path.empty()) {
      legacy_paths.emplace_back("savedata/.aether-variables-v1.dat");
    }
    for (const std::string& path : legacy_paths) {
      if (!vfs_->Exists(path)) continue;
      std::vector<uint8_t> bytes;
      storage::PfError storage_error;
      ArtemisStateSnapshot snapshot;
      std::string codec_error;
      if (!vfs_->ReadAll(path, &bytes, &storage_error) ||
          !ArtemisStateCodec::Decode(bytes.data(), bytes.size(), &snapshot,
                                     &codec_error)) {
        last_debug_message_ =
            "legacy persistent Artemis variables ignored: " +
            (!codec_error.empty() ? codec_error : storage_error.message);
        success = false;
        continue;
      }
      for (auto& value : snapshot.persistent_variables) {
        if (value.first.rfind("g.", 0) == 0) {
          variables_.Set(value.first, std::move(value.second));
        }
      }
      break;
    }
  }
  return success;
}

bool ArtemisScriptEngine::SavePersistentVariables(std::string* error) const {
  if (error != nullptr) error->clear();
  if (vfs_ == nullptr) {
    if (error != nullptr) *error = "Artemis writable VFS is unavailable";
    return false;
  }
  const auto write_native = [&](const char* file, uint8_t type) {
    std::vector<uint8_t> bytes;
    if (!ArtemisStateCodec::EncodeNativeVariables(
            variables_.persistent_values(), type, NativeSaveVersion(),
            &bytes, error, read_script_nodes_)) {
      return false;
    }
    storage::PfError storage_error;
    if (!vfs_->WriteAll(SaveLogicalPath(file), bytes, &storage_error)) {
      if (error != nullptr) {
        *error = storage_error.message.empty()
                     ? "Artemis writable VFS is unavailable"
                     : storage_error.message;
      }
      return false;
    }
    return true;
  };
  // CSaveData::Save writes BOWG first, clears the global dirty flag, then
  // writes BOWX. Keep the observable file ordering.
  return write_native("saveg.dat", static_cast<uint8_t>('G')) &&
         write_native("system.dat", static_cast<uint8_t>('X'));
}

bool ArtemisScriptEngine::Start(const std::string& file,
                                const std::string& label,
                                ScriptEngineError* error) {
  if (error != nullptr) *error = {};
  while (variables_.local_depth() != 0) variables_.PopLocalFrame();
  stack_.clear();
  command_queue_.clear();
  event_resume_states_.clear();
  wait_until_ = 0;
  wait_deadline_active_ = false;
  external_wait_reason_.clear();
  external_wait_resume_state_.reset();
  native_status_ = 0;
  previous_native_status_ = 0;
  debug_skip_target_ = 0;
  debug_skip_completion_pending_ = false;
  state_ = ScriptRunState::kRunning;
  return PushFrame(file, label, nullptr, false, error);
}

bool ArtemisScriptEngine::ReloadScripts(ScriptEngineError* error) {
  if (error != nullptr) *error = {};

  struct ReloadedFrame {
    std::string path;
    size_t node = 0;
    size_t branch_entry = script::kNoNode;
    bool macro = false;
    std::string macro_name;
  };
  std::vector<ReloadedFrame> frames;
  frames.reserve(stack_.size());
  for (const Frame& frame : stack_) {
    frames.push_back({frame.document != nullptr ? frame.document->path
                                                : std::string(),
                      frame.node, frame.branch_entry, frame.macro,
                      frame.macro_name});
  }
  std::vector<std::string> macro_paths;
  macro_paths.reserve(macro_libraries_.size());
  for (const auto& document : macro_libraries_) {
    if (document != nullptr) macro_paths.push_back(document->path);
  }

  documents_.clear();
  macros_.clear();
  macro_libraries_.clear();
  if (!lua_.Reset()) {
    SetError(error, "failed to recreate the Artemis Lua runtime");
    return false;
  }

  std::vector<Frame> reloaded;
  reloaded.reserve(frames.size());
  for (const ReloadedFrame& frame : frames) {
    auto document = LoadDocument(frame.path, error);
    if (document == nullptr) return false;
    if (frame.node > document->document.nodes().size() ||
        (frame.branch_entry != script::kNoNode &&
         frame.branch_entry >= document->document.nodes().size())) {
      SetError(error, "reloaded Artemis script no longer contains the active "
                      "position: " + frame.path);
      return false;
    }
    reloaded.push_back({std::move(document), frame.node, frame.branch_entry,
                        frame.macro, frame.macro_name});
  }
  for (const std::string& path : macro_paths) {
    if (!RegisterMacros(path, error)) return false;
  }
  stack_ = std::move(reloaded);
  return true;
}

bool ArtemisScriptEngine::LoadLineTagParameters() {
  if (line_tag_parameters_loaded_) return true;
  line_tag_parameters_loaded_ = true;
  line_tag_parameters_.clear();
  if (vfs_ == nullptr || !vfs_->Exists("tag.ini")) return true;

  std::vector<uint8_t> bytes;
  storage::PfError storage_error;
  if (!vfs_->ReadAll("tag.ini", &bytes, &storage_error)) return false;

  std::string section;
  std::istringstream lines(ToString(bytes));
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    line = TrimAscii(std::move(line));
    if (line.empty() || line.front() == ';' || line.front() == '#') continue;
    if (line.front() == '[' && line.back() == ']') {
      section =
          LowerAscii(TrimAscii(line.substr(1u, line.size() - 2u)));
      continue;
    }
    if (section.empty()) continue;
    const size_t equals = line.find('=');
    if (equals == std::string::npos) continue;
    const std::string index_text = TrimAscii(line.substr(0, equals));
    char* end = nullptr;
    const unsigned long index = std::strtoul(index_text.c_str(), &end, 10);
    if (end == index_text.c_str() || *end != '\0') continue;
    auto& parameters = line_tag_parameters_[section];
    if (parameters.size() <= index) parameters.resize(index + 1u);
    parameters[index] = TrimAscii(line.substr(equals + 1u));
  }
  return true;
}

std::string ArtemisScriptEngine::PreprocessDocument(
    const std::string& path, const std::string& source) {
  // CArtemisParser performs these insertions while parsing each file. The
  // implementation is shared by the main, compatible, and compatible-v2
  // libraries: TextHead parses the configured linehead string, Blank parses
  // blankline, and TextTail parses a matching scpsupport command followed by
  // lineend. LineCommand converts enabled prefix lines through tag.ini.
  LoadLineTagParameters();

  struct State {
    std::string blankline;
    std::string linehead;
    std::string lineend;
    std::unordered_map<std::string, std::string> text_tail;
    std::unordered_set<char> line_markers{'*'};
  } state;

  const auto directive = [&](const std::string& line)
      -> std::optional<script::IetNode> {
    const size_t content = line.find_first_not_of(" \t");
    if (content == std::string::npos || line.compare(content, 2u, "[&") != 0) {
      return std::nullopt;
    }
    script::IetDocument parsed;
    script::IetParseError ignored;
    if (!parser_.Parse(path + ":preprocess", line, &parsed, &ignored) ||
        parsed.nodes().empty() ||
        parsed.nodes().front().type != script::IetNodeType::kTag ||
        parsed.nodes().front().name.empty() ||
        parsed.nodes().front().name.front() != '&') {
      return std::nullopt;
    }
    return parsed.nodes().front();
  };
  const auto attribute = [](const script::IetNode& node,
                            const char* name) -> std::string {
    const script::IetAttribute* found = node.FindAttribute(name);
    return found != nullptr && found->has_value ? found->value : std::string();
  };
  const auto line_tag = [&](std::string line) -> std::optional<std::string> {
    const size_t content = line.find_first_not_of(" \t");
    if (content == std::string::npos ||
        state.line_markers.find(line[content]) == state.line_markers.end() ||
        line[content] == '*') {
      return std::nullopt;
    }
    size_t command_begin = content + 1u;
    while (command_begin < line.size() &&
           std::isspace(static_cast<unsigned char>(line[command_begin]))) {
      ++command_begin;
    }
    size_t command_end = command_begin;
    while (command_end < line.size() &&
           !std::isspace(static_cast<unsigned char>(line[command_end]))) {
      ++command_end;
    }
    if (command_end == command_begin) return std::string();
    const std::string command =
        line.substr(command_begin, command_end - command_begin);
    size_t arguments_begin = command_end;
    while (arguments_begin < line.size() &&
           std::isspace(static_cast<unsigned char>(line[arguments_begin]))) {
      ++arguments_begin;
    }

    std::string converted = "[" + command;
    if (arguments_begin < line.size()) {
      std::string arguments = line.substr(arguments_begin);
      const size_t comment = arguments.find("//");
      if (comment != std::string::npos) arguments.erase(comment);
      arguments = TrimAscii(std::move(arguments));
      const auto values = ExplodeEscapedCsv(arguments);
      const auto mapping =
          line_tag_parameters_.find(LowerAscii(command));
      if (mapping == line_tag_parameters_.end()) return std::string();
      for (size_t index = 0; index < values.size(); ++index) {
        if (index >= mapping->second.size() ||
            mapping->second[index].empty()) {
          return std::string();
        }
        converted += " " + mapping->second[index] + "=" +
                     QuoteIetValue(values[index]);
      }
    }
    converted.push_back(']');
    return converted;
  };

  std::string output;
  output.reserve(source.size() + source.size() / 8u);
  bool in_lua = false;
  bool in_block_comment = false;
  size_t begin = 0;
  while (begin < source.size()) {
    const size_t newline = source.find('\n', begin);
    const bool has_newline = newline != std::string::npos;
    const size_t end = has_newline ? newline : source.size();
    std::string line = source.substr(begin, end - begin);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::string trimmed = TrimAscii(line);

    if (in_lua) {
      output += line;
      if (LowerAscii(trimmed).find("[/lua]") != std::string::npos) {
        in_lua = false;
      }
    } else if (in_block_comment) {
      output += line;
      if (line.find("*/") != std::string::npos) in_block_comment = false;
    } else if (LowerAscii(trimmed).rfind("[lua]", 0) == 0) {
      in_lua = trimmed.find("[/lua]") == std::string::npos;
      output += line;
    } else if (trimmed.rfind("/*", 0) == 0) {
      in_block_comment = trimmed.find("*/", 2u) == std::string::npos;
      output += line;
    } else if (const auto command = directive(line); command.has_value()) {
      const std::string name = LowerAscii(command->name);
      if (name == "&autoinsert") {
        const std::string target = LowerAscii(attribute(*command, "target"));
        const std::string value = attribute(*command, "command");
        if (target == "blankline") state.blankline = value;
        else if (target == "linehead") state.linehead = value;
        else if (target == "lineend") state.lineend = value;
      } else if (name == "&scpsupport") {
        const std::string mode = LowerAscii(attribute(*command, "mode"));
        if (mode == "init") {
          state.text_tail.clear();
        } else if (mode == "add" || mode == "addsp") {
          std::string value = attribute(*command, "command");
          if (!value.empty() && value.front() != '@') {
            value = "[" + value + "]";
          }
          state.text_tail[attribute(*command, "char")] += value;
        }
      } else if (name == "&linetag") {
        const bool allow =
            std::strtoll(attribute(*command, "allow").c_str(), nullptr, 10) !=
            0;
        if (!allow) {
          state.line_markers.clear();
          state.line_markers.insert('*');
        } else {
          const std::string prefix = attribute(*command, "prefix");
          if (prefix.empty()) {
            state.line_markers.clear();
            state.line_markers.insert('*');
          } else {
            state.line_markers.insert(prefix.front());
          }
        }
      }
      // PreProcessing consumes the directive rather than emitting a script
      // block. Retain its physical newline so following source diagnostics
      // still use the original line number.
    } else if (trimmed.empty()) {
      output += state.blankline;
    } else if (trimmed.rfind("//", 0) == 0 || trimmed.front() == ';' ||
               trimmed.front() == '*' || trimmed.front() == '@') {
      output += line;
    } else if (const auto converted = line_tag(line);
               converted.has_value()) {
      output += *converted;
    } else if (trimmed.front() == '[') {
      // Native TextHead/TextTail are not invoked when the physical line
      // begins with a command. Macro libraries use explicit head/end helpers
      // for precisely this case.
      output += line;
    } else {
      output += state.linehead;
      output += line;
      const std::string last(1u, line.empty() ? '\0' : line.back());
      const auto exact = state.text_tail.find(last);
      const auto fallback = state.text_tail.find("");
      if (exact != state.text_tail.end()) output += exact->second;
      else if (fallback != state.text_tail.end()) output += fallback->second;
      output += state.lineend;
    }

    if (has_newline) output.push_back('\n');
    begin = has_newline ? newline + 1u : source.size();
  }
  return output;
}

std::shared_ptr<ArtemisScriptEngine::DocumentRecord>
ArtemisScriptEngine::LoadDocument(const std::string& requested_path,
                                  ScriptEngineError* error) {
  std::string path = NormalizePath(requested_path);
  if (!vfs_->Exists(path) && !EndsWithInsensitive(path, ".iet") &&
      !EndsWithInsensitive(path, ".txt")) {
    if (vfs_->Exists(path + ".iet")) path += ".iet";
    else if (vfs_->Exists(path + ".txt")) path += ".txt";
  }
  const std::string key = NormalizeCommand(path);
  const auto cached = documents_.find(key);
  if (cached != documents_.end()) return cached->second;

  std::vector<uint8_t> bytes;
  storage::PfError storage_error;
  if (!vfs_->ReadAll(path, &bytes, &storage_error)) {
    SetError(error, storage_error.message);
    return nullptr;
  }
  auto record = std::make_shared<DocumentRecord>();
  record->path = path;
  script::IetParseError parse_error;
  const bool compiled_asb =
      bytes.size() >= 5u && bytes[0] == 'A' && bytes[1] == 'S' &&
      bytes[2] == 'B' && bytes[4] == 0u;
  std::string decoded_source;
  if (!compiled_asb) {
    const std::string source = ToString(bytes);
    const NativeTextEncoding encoding = DetectNativeTextEncoding(source);
    if (!ConvertTextEncoding(source, encoding, NativeTextEncoding::kUtf8,
                             &decoded_source)) {
      SetError(error, "failed to decode Artemis script text: " + path);
      return nullptr;
    }
  }
  const std::string preprocessed =
      compiled_asb ? std::string() : PreprocessDocument(path, decoded_source);
  const bool parsed =
      compiled_asb
          ? parser_.Parse(path, bytes.data(), bytes.size(), &record->document,
                          &parse_error)
          : parser_.Parse(path, preprocessed, &record->document, &parse_error);
  if (!parsed) {
    SetError(error, parse_error.message);
    if (error != nullptr) {
      error->file = parse_error.source;
      error->line = parse_error.line;
    }
    return nullptr;
  }
  documents_[key] = record;
  // CommandLua is an empty handler in all three native runtimes. Lua blocks
  // are compiled/executed while the script file is loaded instead, which is
  // why the target preloads libraries by calling their dummy *last label.
  // Initialize every block in source order once the document is cached so
  // functions in later blocks are available to earlier function bodies.
  for (const auto& node : record->document.nodes()) {
    if (node.type != script::IetNodeType::kLua) continue;
    script::LuaError lua_error;
    if (!lua_.Execute(record->path + ":" + std::to_string(node.line), node.text,
                      &lua_error)) {
      documents_.erase(key);
      SetRunState(ScriptRunState::kError);
      if (error != nullptr) {
        error->file = record->path;
        error->line = node.line;
        error->message = lua_error.message;
      }
      return nullptr;
    }
  }
  return record;
}

bool ArtemisScriptEngine::PushFrame(const std::string& path,
                                    const std::string& label,
                                    const RuntimeTag* parameters, bool macro,
                                    ScriptEngineError* error,
                                    bool fresh_caret) {
  if (state_ == ScriptRunState::kStopped) {
    // The shipped stop filter performs an immediate e:tag{"stop"} and also
    // queues a second stop as a native fall-through guard. That guard belongs
    // to the old stopped stack and must not cancel a later UI-event call.
    command_queue_.erase(
        std::remove_if(command_queue_.begin(), command_queue_.end(),
                       [&](const QueuedCommand& command) {
                         // A queued command at a deeper depth has no owning
                         // CScriptStack. It can only be residue from a frame
                         // that Lua returned/replaced synchronously.
                         return command.stack_depth > stack_.size() ||
                                (command.stack_depth == stack_.size() &&
                                 NormalizeCommand(command.tag.name) == "stop");
                       }),
        command_queue_.end());
  }
  auto document = LoadDocument(path, error);
  if (document == nullptr) return false;
  size_t node = 0;
  if (!label.empty()) {
    const size_t label_node = document->document.FindLabel(label);
    if (label_node == script::kNoNode) {
      SetError(error, "Artemis label was not found: " + label + " in " + path);
      return false;
    }
    node = label_node + 1u;
  }
  VariableStore::Frame locals;
  if (parameters != nullptr) {
    for (const auto& attribute : parameters->attributes) {
      // file/label select the target of a call/jump, but are ordinary user
      // parameters for a macro invocation (btn and btn_on both depend on
      // them).
      if (macro || (attribute.first != "file" && attribute.first != "label")) {
        // IET macro arguments are exposed through Artemis' string variable
        // store. Preserve that contract even when the expression evaluator
        // produced a numeric/bool value; real macros call string methods such
        // as gsub directly on values like key.
        locals[attribute.first] =
            macro ? Value(attribute.second.ToString()) : attribute.second;
      }
    }
    for (size_t index = 0; index < parameters->positional.size(); ++index) {
      locals[std::to_string(index + 1u)] = parameters->positional[index];
    }
  }
  variables_.PushLocalFrame(std::move(locals));
  stack_.push_back({std::move(document), node, script::kNoNode, macro,
                    macro ? NormalizeCommand(label) : std::string()});
  state_ = ScriptRunState::kRunning;
  if (fresh_caret) {
    // StackIn first copies the complete live CCaret to its stack and then
    // assigns a default-constructed CCaret to the live slot. In all three
    // native variants that new caret has STATUS_RUN and a zero previous
    // status (main 0x5cbf40, compatible 0x4ebc48, v2 0x5cc770). Leaving the
    // interrupted STOP/WAIT status in the new call makes RewindStatus return
    // to the outer status in the middle of the callee, stranding the callee's
    // remaining commands. The saved EventResumeState restores the outer
    // caret only when this frame returns, matching StackOut.
    wait_until_ = 0;
    wait_deadline_active_ = false;
    native_status_ = 0;
    previous_native_status_ = 0;
  }
  return true;
}

bool ArtemisScriptEngine::ReturnFrame(ScriptEngineError* error) {
  (void)error;
  if (stack_.empty()) {
    SetRunState(ScriptRunState::kExited);
    return true;
  }
  // A number of stock Artemis UI helpers defensively issue `return` while
  // unwinding optional menu frames.  When the optional frames are already
  // gone, native StackOut leaves the persistent first.iet caret in place; the
  // following jump/call in the same Lua callback then replaces it.  Popping
  // that root caret here makes an in-game load terminate before its queued
  // scenario jump can run.  Keep an explicit [return] node (or [exit]) able
  // to terminate the root, but make a defensive direct Lua return harmless.
  if (stack_.size() == 1 && direct_tag_dispatch_depth_ != 0) {
    return true;
  }
  const size_t returning_depth = stack_.size();
  stack_.pop_back();
  variables_.PopLocalFrame();
  // Reserved commands belong to the concrete CScriptStack being removed,
  // not to its numeric depth. Direct Lua e:tag{"return"} calls can pop a
  // frame before every enqueueTag has drained; retaining those entries lets a
  // later, unrelated frame at the same depth inherit stale stop/trans tags.
  command_queue_.erase(
      std::remove_if(command_queue_.begin(), command_queue_.end(),
                     [&](const QueuedCommand& command) {
                       return command.stack_depth >= returning_depth;
                     }),
      command_queue_.end());
  const auto interrupted = event_resume_states_.find(returning_depth);
  if (interrupted != event_resume_states_.end()) {
    RestoreEventResumeState(interrupted->second);
    event_resume_states_.erase(interrupted);
  } else if (stack_.empty()) {
    SetRunState(ScriptRunState::kExited);
  }
  return true;
}

Value ArtemisScriptEngine::ResolveValue(const std::string& source,
                                        ScriptEngineError* error) const {
  script::ExpressionError expression_error;
  Value result = expressions_.EvaluateOrLiteral(source, &expression_error);
  if (expression_error && error != nullptr) {
    error->file = CurrentFile();
    error->message = expression_error.message + " at expression offset " +
                     std::to_string(expression_error.offset) + ": " + source;
  }
  return result;
}

RuntimeTag ArtemisScriptEngine::ResolveTag(const script::IetNode& node,
                                           ScriptEngineError* error) const {
  RuntimeTag tag;
  const std::string& source_name =
      node.original_name.empty() ? node.name : node.original_name;
  tag.name = node.closing ? "/" + source_name : source_name;
  tag.line = static_cast<int64_t>(node.line);
  for (const auto& attribute : node.attributes) {
    if (!attribute.has_value) {
      tag.positional.emplace_back(attribute.original_name.empty()
                                      ? attribute.name
                                      : attribute.original_name);
      continue;
    }
    tag.attributes[attribute.name] = ResolveValue(attribute.value, error);
    if (error != nullptr && *error) return tag;
  }
  return tag;
}

void ArtemisScriptEngine::PrefetchUpcomingText(const Frame& frame) const {
  if (variables_.Get("s.status.commandskip").ToBoolean() ||
      variables_.Get("s.status.controlskip").ToBoolean() ||
      variables_.Get("t.sceneskip").ToBoolean()) {
    return;
  }
  constexpr size_t kMaximumLookaheadNodes = 256;
  constexpr size_t kMaximumLookaheadTexts = 12;
  const auto& nodes = frame.document->document.nodes();
  const size_t end = std::min(nodes.size(),
                              frame.node + kMaximumLookaheadNodes);
  size_t submitted = 0;
  for (size_t index = frame.node;
       index < end && submitted < kMaximumLookaheadTexts; ++index) {
    const script::IetNode& node = nodes[index];
    if (node.type == script::IetNodeType::kText) {
      aetherinternal::translation::PrefetchText("artemis", node.text);
      ++submitted;
      continue;
    }
    if (node.type != script::IetNodeType::kTag || node.closing) continue;
    const std::string command = NormalizeCommand(node.name);
    if (command == "print") {
      // Commercial Artemis scenarios commonly encode dialogue as an
      // explicit print tag instead of an IET text node. Resolve it through
      // the same expression path as ExecuteNode so the cache key is exactly
      // the string that ArtemisTextRenderer::Print will receive.
      const RuntimeTag tag = ResolveTag(node, nullptr);
      std::string text;
      const auto data = tag.attributes.find("data");
      if (data != tag.attributes.end()) {
        text = data->second.ToString();
      } else {
        for (const Value& positional : tag.positional) {
          text += positional.ToString();
        }
      }
      if (!text.empty()) {
        aetherinternal::translation::PrefetchText("artemis", text);
        ++submitted;
      }
      continue;
    }
    // Do not spend model time on an unresolved branch. The selected path is
    // prefetched on the next Step after the script caret has committed it.
    if (command == "if" || command == "elseif" || command == "else" ||
        command == "loop" || command == "jump" || command == "goto" ||
        command == "call" || command == "return") {
      break;
    }
  }
}

void ArtemisScriptEngine::RememberScenarioText(
    const std::string& path, const std::string& source) const {
  if (!EndsWithInsensitive(path, ".ast")) return;
  scenario_text_sequence_ = ExtractScenarioStrings(source);
  scenario_text_cursor_ = 0;
  constexpr size_t kInitialLookahead = 16;
  for (size_t index = 0;
       index < scenario_text_sequence_.size() && index < kInitialLookahead;
       ++index) {
    aetherinternal::translation::PrefetchText(
        "artemis", scenario_text_sequence_[index]);
  }
}

void ArtemisScriptEngine::PrefetchScenarioText(const RuntimeTag& tag) const {
  if (NormalizeCommand(tag.name) != "print" ||
      scenario_text_sequence_.empty()) {
    return;
  }
  std::string text;
  const auto data = tag.attributes.find("data");
  if (data != tag.attributes.end()) {
    text = data->second.ToString();
  } else {
    for (const Value& positional : tag.positional) {
      text += positional.ToString();
    }
  }
  if (text.empty()) return;

  auto found = std::find(scenario_text_sequence_.begin() +
                             std::min(scenario_text_cursor_,
                                      scenario_text_sequence_.size()),
                         scenario_text_sequence_.end(), text);
  if (found == scenario_text_sequence_.end()) {
    found = std::find(scenario_text_sequence_.begin(),
                      scenario_text_sequence_.end(), text);
  }
  if (found == scenario_text_sequence_.end()) return;
  const size_t current = static_cast<size_t>(
      std::distance(scenario_text_sequence_.begin(), found));
  scenario_text_cursor_ = current + 1;
  constexpr size_t kFollowingLookahead = 16;
  const size_t end = std::min(scenario_text_sequence_.size(),
                              current + 1 + kFollowingLookahead);
  for (size_t index = current; index < end; ++index) {
    aetherinternal::translation::PrefetchText(
        "artemis", scenario_text_sequence_[index]);
  }
}

bool ArtemisScriptEngine::EvaluateCondition(const script::IetNode& node,
                                            bool* result,
                                            ScriptEngineError* error) const {
  const script::IetAttribute* estimate = node.FindAttribute("estimate");
  if (estimate == nullptr || !estimate->has_value) {
    // CommandBranch uses map::operator[] followed by atoi in all three native
    // runtimes (libartemis 0x5bd374, compatible 0x49f28c, v2 0x5bdd80).
    // A missing/misspelled `estimate` therefore inserts an empty value and
    // selects the false branch.  Commercial Artemis templates rely on this:
    // their sysbtn guards spell the field `estiamte`.
    *result = false;
    return true;
  }
  std::string expression = estimate->value;
  if (expression.empty() || expression.front() != '$') expression.insert(expression.begin(), '$');
  script::ExpressionError expression_error;
  Value value;
  if (!expressions_.Evaluate(expression, &value, &expression_error)) {
    if (error != nullptr) {
      error->file = CurrentFile();
      error->line = node.line;
      error->message = expression_error.message + " in condition: " + expression;
    }
    return false;
  }
  *result = value.ToBoolean();
  return true;
}

bool ArtemisScriptEngine::ExecuteNode(const script::IetNode& node,
                                      size_t node_index,
                                      ScriptEngineError* error) {
  if (node.type == script::IetNodeType::kLabel) {
    if (!stack_.empty() && stack_.back().macro &&
        node.name == "/" + stack_.back().macro_name) {
      return ReturnFrame(error);
    }
    return true;
  }
  if (node.type == script::IetNodeType::kLua) {
    // Native CArtemis::CommandLua is a no-op; LoadDocument has already
    // initialized this block.
    return true;
  }
  if (node.type == script::IetNodeType::kText) {
    RuntimeTag tag;
    tag.name = "print";
    tag.attributes["data"] = Value(node.text);
    return ExecuteTag(std::move(tag), true, error);
  }
  if (node.type == script::IetNodeType::kAtMark) {
    RuntimeTag tag;
    tag.name = "@";
    return ExecuteTag(std::move(tag), true, error);
  }
  if (node.type != script::IetNodeType::kTag || stack_.empty()) return true;

  Frame& frame = stack_.back();
  if (node.name == "if" && !node.closing) {
    bool condition = false;
    if (!EvaluateCondition(node, &condition, error)) return false;
    if (!condition) {
      if (const auto target = CompiledBranchTarget(node); target.has_value()) {
        frame.node = *target;
      } else if (node.next_branch == script::kNoNode) {
        frame.node = node.matching_node + 1u;
      } else {
        frame.node = node.next_branch;
        frame.branch_entry = node.next_branch;
      }
    }
    return true;
  }
  if ((node.name == "elseif" || node.name == "else") && !node.closing) {
    // Compiled ASB stores flat absolute control-flow targets rather than
    // paired source-level branches. An elseif is reached only when the
    // preceding condition jumps to it; successful branch bodies use an
    // explicit goto to skip the remaining alternatives. Applying the text
    // IET branch-entry bookkeeping here wraps an unmatched compiled elseif
    // to node zero and restarts the script instead of dispatching its body.
    if (const auto target = CompiledBranchTarget(node); target.has_value()) {
      bool condition = true;
      if (node.name == "elseif" &&
          !EvaluateCondition(node, &condition, error)) {
        return false;
      }
      if (!condition) frame.node = *target;
      return true;
    }
    if (frame.branch_entry != node_index) {
      frame.node = node.matching_node + 1u;
      return true;
    }
    frame.branch_entry = script::kNoNode;
    bool condition = true;
    if (node.name == "elseif" && !EvaluateCondition(node, &condition, error)) return false;
    if (!condition) {
      if (const auto target = CompiledBranchTarget(node); target.has_value()) {
        frame.node = *target;
      } else if (node.next_branch == node.matching_node ||
          node.next_branch == script::kNoNode) {
        frame.node = node.matching_node + 1u;
      } else {
        frame.node = node.next_branch;
        frame.branch_entry = node.next_branch;
      }
    }
    return true;
  }
  if (node.name == "if" && node.closing) return true;
  if (node.name == "loop" && !node.closing) {
    bool condition = false;
    if (!EvaluateCondition(node, &condition, error)) return false;
    if (!condition) {
      if (const auto target = CompiledBranchTarget(node); target.has_value()) {
        frame.node = *target;
      } else {
        frame.node = node.matching_node + 1u;
      }
    }
    return true;
  }
  if (node.name == "loop" && node.closing) {
    if (node.matching_node != script::kNoNode) frame.node = node.matching_node;
    return true;
  }

  RuntimeTag tag = ResolveTag(node, error);
  if (error != nullptr && *error) {
    SetRunState(ScriptRunState::kError);
    return false;
  }
  return ExecuteTag(std::move(tag), true, error);
}

bool ArtemisScriptEngine::RegisterMacros(const std::string& file,
                                         ScriptEngineError* error) {
  auto document = LoadDocument(file, error);
  if (document == nullptr) return false;
  if (std::find(macro_libraries_.begin(), macro_libraries_.end(), document) ==
      macro_libraries_.end()) {
    macro_libraries_.push_back(document);
  }
  for (size_t index = 0; index < document->document.nodes().size(); ++index) {
    const auto& node = document->document.nodes()[index];
    if (node.type != script::IetNodeType::kLabel || node.name.empty()) {
      continue;
    }
    // macroadd marks the whole document as a macro library. Labels beginning
    // with '/' are intentional paired-macro entry points (for example
    // [/selectbtn] -> */selectbtn), not merely body terminators.
    macros_[NormalizeCommand(node.name)] = {document, index};
  }
  return true;
}

bool ArtemisScriptEngine::LoadMacroLuaFunction(const std::string& function,
                                               ScriptEngineError* error) {
  if (lua_.HasFunction(function)) return true;
  for (const auto& document : macro_libraries_) {
    for (const auto& node : document->document.nodes()) {
      if (node.type != script::IetNodeType::kLua ||
          !LuaBlockDefinesFunction(node.text, function)) {
        continue;
      }
      script::LuaError lua_error;
      if (!lua_.Execute(document->path + ":" + std::to_string(node.line),
                        node.text, &lua_error)) {
        SetError(error, lua_error.message, &node);
        return false;
      }
      if (lua_.HasFunction(function)) return true;
    }
  }
  return false;
}

bool ArtemisScriptEngine::ExecuteVariable(const RuntimeTag& tag,
                                          ScriptEngineError* error) {
  const Value* system_value = Attribute(tag, "system");
  const std::string system = system_value != nullptr
                                 ? NormalizeCommand(system_value->ToString())
                                 : std::string();
  // Native Artemis accepts `id` as the target attribute for variable tree
  // deletion.  Config screens in shipped games use this form to clear
  // temporary sample variables before redrawing the page.  Keep `name` as
  // the required attribute for all other var operations, since operations
  // such as var_exist use it for their result destination.
  const Value* name_value = Attribute(tag, "name");
  if (name_value == nullptr &&
      (system == "delete" || system == "deletesingle")) {
    name_value = Attribute(tag, "id");
  }
  if (name_value == nullptr) {
    SetError(error, "var command requires a name attribute");
    return false;
  }
  const std::string name = name_value->ToString();
  const bool local = AttributeFlag(tag, "writelocal") ||
                     AttributeFlag(tag, "local");
  if (system.empty()) {
    const Value* data = Attribute(tag, "data");
    Value resolved = data != nullptr ? *data : Value(int64_t{0});
    // Lua tag filters use e:tag{"var", data="$..."} as the native
    // expression-evaluation bridge. Unlike parsed IET nodes, these tags have
    // not passed through ResolveTag, so CommandVar must resolve the expression
    // before writing it. The stock jump/call filters depend on this contract
    // to evaluate their `cond` parameter.
    if (data != nullptr && data->is_string() &&
        !data->ToString().empty() && data->ToString().front() == '$') {
      resolved = ResolveValue(data->ToString(), error);
      if (error != nullptr && *error) return false;
    }
    variables_.Set(name, std::move(resolved), local);
    return true;
  }
  if (system == "delete") {
    variables_.DeleteTree(name, local);
    return true;
  }
  if (system == "deletesingle") {
    variables_.Delete(name, local);
    return true;
  }
  if (system == "var_exist" || system == "var_exists") {
    const Value* target = Attribute(tag, "target");
    const std::string target_name = target != nullptr ? target->ToString() : std::string();
    const bool exists = AttributeFlag(tag, "local")
                            ? variables_.ExistsLocal(target_name)
                            : variables_.Exists(target_name);
    variables_.Set(name, Value(static_cast<int64_t>(exists ? 1 : 0)), local);
    return true;
  }
  if (system == "file_exists" || system == "file_exist") {
    const Value* file = Attribute(tag, "file");
    const std::string path = file != nullptr ? file->ToString() : std::string();
    const bool exists = file != nullptr &&
                        FileExists(AttributeFlag(tag, "save")
                                       ? SaveLogicalPath(path)
                                       : path);
    variables_.Set(name, Value(static_cast<int64_t>(exists ? 1 : 0)), local);
    return true;
  }
  if (system == "file_update_time") {
    const Value* file = Attribute(tag, "file");
    std::time_t timestamp = 0;
    storage::PfError storage_error;
    const std::string path = file != nullptr ? file->ToString() : std::string();
    if (file == nullptr || vfs_ == nullptr ||
        !vfs_->LastWriteTime(AttributeFlag(tag, "save")
                                 ? SaveLogicalPath(path)
                                 : path,
                             &timestamp, &storage_error)) {
      const Value* noexist = Attribute(tag, "noexist");
      variables_.Set(name, noexist != nullptr ? *noexist : Value(int64_t{0}),
                     local);
      return true;
    }
    std::tm value{};
#if defined(_WIN32)
    localtime_s(&value, &timestamp);
#else
    localtime_r(&timestamp, &value);
#endif
    std::string formatted = Attribute(tag, "format") != nullptr
                                ? Attribute(tag, "format")->ToString()
                                : "yyyy/MM/dd hh:mm:ss";
    ReplaceAll(&formatted, "yyyy", FourDigits(value.tm_year + 1900));
    ReplaceAll(&formatted, "MM", TwoDigits(value.tm_mon + 1));
    ReplaceAll(&formatted, "dd", TwoDigits(value.tm_mday));
    ReplaceAll(&formatted, "hh", TwoDigits(value.tm_hour));
    ReplaceAll(&formatted, "mm", TwoDigits(value.tm_min));
    ReplaceAll(&formatted, "ss", TwoDigits(value.tm_sec));
    ReplaceAll(&formatted, "yy", TwoDigits((value.tm_year + 1900) % 100));
    ReplaceAll(&formatted, "M", std::to_string(value.tm_mon + 1));
    ReplaceAll(&formatted, "d", std::to_string(value.tm_mday));
    ReplaceAll(&formatted, "h", std::to_string(value.tm_hour));
    ReplaceAll(&formatted, "m", std::to_string(value.tm_min));
    ReplaceAll(&formatted, "s", std::to_string(value.tm_sec));
    variables_.Set(name, Value(std::move(formatted)), local);
    return true;
  }
  if (system == "file_crc") {
    const Value* file = Attribute(tag, "file");
    std::vector<uint8_t> bytes;
    const std::string path = file != nullptr ? file->ToString() : std::string();
    const bool read = file != nullptr && vfs_ != nullptr &&
                      vfs_->ReadAll(AttributeFlag(tag, "save")
                                        ? SaveLogicalPath(path)
                                        : path,
                                    &bytes, nullptr);
    if (!read) {
      // CArtemisPackFile::Open failure writes an empty string.
      variables_.Set(name, Value(std::string()), local);
      return true;
    }
    const uint32_t crc = Crc32(bytes.data(), bytes.size());
    const bool prefix = AttributeFlag(tag, "zerox");
    const bool uppercase = AttributeFlag(tag, "caps");
    char formatted[16]{};
    std::snprintf(formatted, sizeof(formatted),
                  prefix ? (uppercase ? "0x%X" : "0x%x")
                         : (uppercase ? "%X" : "%x"),
                  crc);
    variables_.Set(name, Value(std::string(formatted)), local);
    return true;
  }
  if (system == "os") {
    std::string os = NormalizeCommand(platform_);
    if (os == "windows") os = "windows";
    else if (os == "ios") os = "iphone";
    else if (os == "android") os = "android";
    else if (os == "wasm") os = "webassembly";
    else os = "mac";
    variables_.Set(name, Value(os), local);
    return true;
  }
  if (system == "screen_width") {
    variables_.Set(name, Value(static_cast<int64_t>(config_.width)), local);
    return true;
  }
  if (system == "screen_height") {
    variables_.Set(name, Value(static_cast<int64_t>(config_.height)), local);
    return true;
  }
  if (system == "is_emote") {
    // compatible-v2 exposes this CommandVar operation when the E-mote
    // subsystem is compiled into the runtime. Artemis provides that subsystem
    // unconditionally, so report the same numeric capability flag.
    variables_.Set(name, Value(int64_t{1}), local);
    return true;
  }
  if (system == "unixtime") {
    variables_.Set(name, Value(static_cast<int64_t>(std::time(nullptr))), local);
    return true;
  }
  if (system == "random") {
    // All three native variants draw once from their MT19937 and, when a
    // range is supplied, reduce that value modulo (max - min + 1). Keep that
    // exact inclusive contract; target scripts use it for sprite selection
    // and animation timing.
    const uint32_t random = static_cast<uint32_t>(RandomValue());
    const Value* minimum_value = Attribute(tag, "min");
    const Value* maximum_value = Attribute(tag, "max");
    int64_t value = static_cast<int64_t>(random & 0x7fffffffu);
    if (minimum_value != nullptr || maximum_value != nullptr) {
      const int64_t minimum = minimum_value != nullptr
                                  ? static_cast<int64_t>(minimum_value->ToNumber())
                                  : 0;
      const int64_t maximum = maximum_value != nullptr
                                  ? static_cast<int64_t>(maximum_value->ToNumber())
                                  : 0;
      if (maximum < minimum) {
        // Native input is expected to be ordered; avoid an undefined modulo
        // while retaining the destination when a malformed tag reaches us.
        return true;
      }
      const uint64_t span = static_cast<uint64_t>(maximum - minimum) + 1u;
      value = minimum + static_cast<int64_t>(random % span);
    }
    variables_.Set(name, Value(value), local);
    return true;
  }
  if (system == "array") {
    variables_.Set(name + ".size", Value(int64_t{0}), local);
    return true;
  }
  if (system == "implode") {
    const Value* source_value = Attribute(tag, "source");
    if (source_value == nullptr) return true;
    const std::string source = source_value->ToString();
    const std::string delimiter = Attribute(tag, "delimiter") != nullptr
                                      ? Attribute(tag, "delimiter")->ToString()
                                      : ",";
    const int64_t count =
        static_cast<int64_t>(variables_.Get(source + ".size").ToNumber());
    std::string result;
    for (int64_t index = 0; index < count; ++index) {
      if (index != 0) result += delimiter;
      result += variables_.Get(source + "." + std::to_string(index)).ToString();
    }
    variables_.Set(name, Value(std::move(result)), local);
    return true;
  }
  if (system == "convert_encoding") {
    // IDA parity (CommandVar in libartemis, compatible and compatible-v2):
    // `to` and `source` are required, `from` is optional, and an omitted or
    // unrecognized source encoding is passed through Babel's detector. An
    // invalid destination merely logs and leaves the variable untouched.
    const Value* to_value = Attribute(tag, "to");
    const Value* source_value = Attribute(tag, "source");
    if (to_value == nullptr || source_value == nullptr) return true;
    const auto to = ParseNativeTextEncoding(to_value->ToString());
    if (!to.has_value()) return true;

    const std::string source = source_value->ToString();
    NativeTextEncoding from = DetectNativeTextEncoding(source);
    if (const Value* from_value = Attribute(tag, "from");
        from_value != nullptr) {
      if (const auto explicit_from =
              ParseNativeTextEncoding(from_value->ToString());
          explicit_from.has_value()) {
        from = *explicit_from;
      }
    }

    std::string converted;
    if (ConvertTextEncoding(source, from, *to, &converted)) {
      variables_.Set(name, Value(std::move(converted)), local);
    }
    return true;
  }
  if (system == "to_utf8" || system == "to_sjis") {
    const std::string source = Attribute(tag, "source") != nullptr
                                   ? Attribute(tag, "source")->ToString()
                                   : std::string();
    std::string converted;
    const NativeTextEncoding from =
        system == "to_utf8" ? NativeTextEncoding::kShiftJis
                            : NativeTextEncoding::kUtf8;
    const NativeTextEncoding to =
        system == "to_utf8" ? NativeTextEncoding::kUtf8
                            : NativeTextEncoding::kShiftJis;
    if (ConvertTextEncoding(source, from, to, &converted)) {
      variables_.Set(name, Value(std::move(converted)), local);
    }
    return true;
  }
  if (system == "character_reference_to_utf8") {
    const std::string source = Attribute(tag, "source") != nullptr
                                   ? Attribute(tag, "source")->ToString()
                                   : std::string();
    variables_.Set(name, Value(CharacterReferenceToUtf8Native(source)), local);
    return true;
  }
  if (system == "url_encode" || system == "url_decode") {
    const std::string source = Attribute(tag, "source") != nullptr
                                   ? Attribute(tag, "source")->ToString()
                                   : std::string();
    variables_.Set(name,
                   Value(system == "url_encode" ? UrlEncodeNative(source)
                                                : UrlDecodeNative(source)),
                   local);
    return true;
  }
  if (system == "base64_encode") {
    const std::string source = Attribute(tag, "source") != nullptr
                                   ? Attribute(tag, "source")->ToString()
                                   : std::string();
    variables_.Set(
        name,
        Value(EncodeBase64(reinterpret_cast<const uint8_t*>(source.data()),
                           source.size())),
        local);
    return true;
  }
  if (system == "hmac_sha1_base64") {
    const std::string key = Attribute(tag, "key") != nullptr
                                ? Attribute(tag, "key")->ToString()
                                : std::string();
    const std::string message = Attribute(tag, "message") != nullptr
                                    ? Attribute(tag, "message")->ToString()
                                    : std::string();
    variables_.Set(name, Value(HmacSha1Base64Native(key, message)), local);
    return true;
  }
  if (system == "explode") {
    const Value* source_value = Attribute(tag, "source");
    if (source_value == nullptr) return true;
    const std::string source = source_value->ToString();
    const std::string delimiter = Attribute(tag, "delimiter") != nullptr
                                      ? Attribute(tag, "delimiter")->ToString()
                                      : ",";
    const std::string escape = Attribute(tag, "escape") != nullptr
                                   ? Attribute(tag, "escape")->ToString()
                                   : "\\";
    const auto fields = ExplodeNative(source, delimiter, escape);
    // Native CommandVar does not clear `name`: scalar values and generated
    // name.N/name.size entries coexist in the variable store.
    variables_.Set(name + ".size",
                   Value(static_cast<int64_t>(fields.size())), local);
    for (size_t index = 0; index < fields.size(); ++index) {
      variables_.Set(name + "." + std::to_string(index),
                     Value(fields[index]), local);
    }
    return true;
  }
  if (system == "strlen" || system == "length") {
    const Value* source = Attribute(tag, "source");
    const std::string value = source != nullptr ? source->ToString()
                                                : std::string();
    const std::string mode = Attribute(tag, "mode") != nullptr
                                 ? Attribute(tag, "mode")->ToString()
                                 : "0";
    if (system == "strlen" || mode == "0" || mode.empty()) {
      variables_.Set(name, Value(static_cast<int64_t>(value.size())), local);
    } else if (mode == "1") {
      variables_.Set(
          name, Value(static_cast<int64_t>(Utf8CharacterCount(value))), local);
    }
    return true;
  }
  if (system == "find") {
    const std::string source = Attribute(tag, "source") != nullptr
                                   ? Attribute(tag, "source")->ToString()
                                   : std::string();
    const std::string needle = Attribute(tag, "string") != nullptr
                                   ? Attribute(tag, "string")->ToString()
                                   : std::string();
    const size_t position = source.find(needle);
    variables_.Set(name,
                   Value(position == std::string::npos
                             ? int64_t{-1}
                             : static_cast<int64_t>(position)),
                   local);
    return true;
  }
  if (system == "substr") {
    const std::string source = Attribute(tag, "source") != nullptr
                                   ? Attribute(tag, "source")->ToString()
                                   : std::string();
    const int64_t position = Attribute(tag, "position") != nullptr
                                 ? static_cast<int64_t>(Attribute(tag, "position")->ToNumber())
                                 : 0;
    const int64_t length = Attribute(tag, "length") != nullptr
                               ? static_cast<int64_t>(Attribute(tag, "length")->ToNumber())
                               : 0;
    // CommandVar logs and leaves the destination untouched for invalid
    // ranges. This byte-range validation occurs before character conversion.
    if (position < 0 || length < 0 ||
        static_cast<uint64_t>(position) + static_cast<uint64_t>(length) >
            source.size()) {
      return true;
    }
    const std::string mode = Attribute(tag, "mode") != nullptr
                                 ? Attribute(tag, "mode")->ToString()
                                 : "0";
    if (mode == "0" || mode.empty()) {
      variables_.Set(
          name,
          Value(source.substr(static_cast<size_t>(position),
                              static_cast<size_t>(length))),
          local);
    } else if (mode == "1") {
      const size_t begin =
          Utf8ByteOffset(source, static_cast<size_t>(position));
      const size_t end = Utf8ByteOffset(
          source, static_cast<size_t>(position) + static_cast<size_t>(length));
      variables_.Set(name, Value(source.substr(begin, end - begin)), local);
    }
    return true;
  }

  if (sink_ != nullptr && sink_->Execute(tag, &variables_,
                                         error != nullptr ? &error->message : nullptr)) {
    return true;
  }
  SetError(error, "unsupported Artemis var system operation: " + system);
  return false;
}

bool ArtemisScriptEngine::ExecuteTag(RuntimeTag tag, bool apply_filter,
                                     ScriptEngineError* error) {
  const std::string source_name = tag.name;
  tag.name = NormalizeCommand(tag.name);
  std::string trace = CurrentFile() + ":" + tag.name;
  for (const char* field : {"id", "name", "system", "file", "label",
                            "type", "key", "handler", "function", "cond",
                            "left", "top", "alpha", "visible", "time",
                            "rule", "vague", "x", "y", "width", "height",
                            "background_path", "controller_path", "var_min",
                            "var_max", "var_name", "var_now", "command",
                            "mode"}) {
    if (const Value* value = Attribute(tag, field); value != nullptr) {
      trace += " " + std::string(field) + "=" + value->ToString();
    }
  }
  command_trace_.push_back(std::move(trace));
  if (command_trace_.size() > 96) command_trace_.pop_front();
  if (apply_filter) {
    // Parsed IET command parameters cross the native Artemis tag boundary as
    // strings. Filters in shipped macro libraries rely on this (for example,
    // param.key:gsub(...)) even when the source expression evaluated to a
    // number or boolean.
    RuntimeTag filter_tag = tag;
    filter_tag.name = source_name;
    for (auto& attribute : filter_tag.attributes) {
      attribute.second = Value(attribute.second.ToString());
    }
    for (Value& positional : filter_tag.positional) {
      positional = Value(positional.ToString());
    }
    bool handled = false;
    script::LuaError lua_error;
    if (!lua_.FilterTag(filter_tag, &handled, &lua_error)) {
      // Native CArtemis::Command catches a failing CLua::FilterTag the same
      // way as calllua: it logs "[Lua] TagFilter %s: %s" at level 1 and then
      // dispatches the native command anyway. The failing filter counts as
      // "not handled", so fall through to the native execution below.
      DebugLog(1, "[Lua] TagFilter " + tag.name + ": " + lua_error.message);
      if (error != nullptr) *error = {};
      handled = false;
    }
    if (handled) return true;
  }

  const std::string command = tag.name;
  if (command == "reset") {
    if (sink_ != nullptr) {
      std::string sink_error;
      if (!sink_->Execute(tag, &variables_, &sink_error)) {
        SetError(error, sink_error.empty() ? "Artemis reset failed"
                                           : sink_error);
        return false;
      }
    }
    // CArtemis::CommandReset reinitializes the script stack and then invokes
    // CArtemisVariables::DeleteWithoutGlobalAndSystem.  Start clears local
    // frames; the explicit store cleanup retains only g.* and s.* values.
    if (!Start(config_.boot, {}, error)) return false;
    variables_.DeleteWithoutGlobalAndSystem();
    return true;
  }
  if (command == "call") {
    const std::string file = Attribute(tag, "file") != nullptr
                                 ? Attribute(tag, "file")->ToString()
                                 : CurrentFile();
    const std::string label = Attribute(tag, "label") != nullptr
                                  ? Attribute(tag, "label")->ToString()
                                  : std::string();
    const EventResumeState interrupted_state = CaptureEventResumeState();
    if (!PushFrame(file, label, &tag, false, error)) return false;
    // Native StackIn copies the complete live CCaret for every call, including
    // STATUS_RUN. Keeping only non-running snapshots strands a running caller
    // at STOP when Lua returns both a temporary event caret and the stopped
    // callee in one callback (the stock operation-guide close path does this).
    event_resume_states_[stack_.size()] = interrupted_state;
    return true;
  }
  if (command == "jump") {
    // CommandJump accepts an optional resolved `cond` value. A false
    // condition leaves the current caret in place so execution falls through
    // to the following command. The stock CG viewer uses this to loop while
    // another unlocked image remains.
    if (Attribute(tag, "cond") != nullptr &&
        !AttributeFlag(tag, "cond", false)) {
      return true;
    }
    const std::string file = Attribute(tag, "file") != nullptr
                                 ? Attribute(tag, "file")->ToString()
                                 : CurrentFile();
    const std::string label = Attribute(tag, "label") != nullptr
                                  ? Attribute(tag, "label")->ToString()
                                  : std::string();
    // CArtemis::Jump resolves the destination before assigning a replacement
    // caret.  A missing label emits a level-1 diagnostic and leaves the
    // current caret untouched; save menus can use that lenient fallthrough.
    if (!label.empty()) {
      const auto document = LoadDocument(file, error);
      if (document == nullptr) return false;
      if (document->document.FindLabel(label) == script::kNoNode) {
        last_debug_message_ =
            "Artemis label was not found: " + label + " in " + file;
        if (error != nullptr) *error = {};
        return true;
      }
    }
    if (!stack_.empty()) {
      const size_t replaced_depth = stack_.size();
      stack_.pop_back();
      variables_.PopLocalFrame();
      // CommandJump replaces the active CScriptStack. Its event-resume slot
      // intentionally remains associated with the replacement frame, but
      // the old frame's reserved-command deque must not carry across.
      command_queue_.erase(
          std::remove_if(command_queue_.begin(), command_queue_.end(),
                         [&](const QueuedCommand& queued) {
                           return queued.stack_depth >= replaced_depth;
                         }),
          command_queue_.end());
    }
    // CArtemis::Jump constructs a default CCaret (STATUS_RUN with a zero
    // previous status) and assigns it over the live caret after resolving the
    // destination. This reset is observable when a stopped layer event first
    // returns its empty caret and then jumps to a transition script: retaining
    // STOP here makes RewindStatus stop in the middle of the replacement.
    return PushFrame(file, label, &tag, false, error, true);
  }
  if (command == "goto") {
    if (stack_.empty()) return false;
    // Native CommandGoto is an absolute caret operation. It reads only the
    // `index` attribute (operator[] supplies an empty string, hence zero, when
    // omitted); labels are handled by jump/call instead.
    const Value* index = Attribute(tag, "index");
    const int64_t requested =
        index != nullptr ? static_cast<int64_t>(index->ToNumber()) : 0;
    stack_.back().node = static_cast<size_t>(std::clamp<int64_t>(
        requested, 0,
        static_cast<int64_t>(stack_.back().document->document.nodes().size())));
    return true;
  }
  if (command == "return") return ReturnFrame(error);
  if (command == "exit") {
    while (!stack_.empty()) ReturnFrame(nullptr);
    SetRunState(ScriptRunState::kExited);
    return true;
  }
  if (command == "calllua") {
    const Value* function = Attribute(tag, "function");
    if (function == nullptr) {
      SetError(error, "calllua requires a function attribute");
      return false;
    }
    const std::string function_name = function->ToString();
    if (!lua_.HasFunction(function_name)) {
      LoadMacroLuaFunction(function_name, error);
      if (error != nullptr && *error) return false;
    }
    auto parameters = tag.attributes;
    parameters.erase("function");
    // IET command attributes cross the native Artemis boundary as strings.
    // This distinction matters for missing values: Lua libraries commonly
    // compare them with the sentinel '0' before treating another attribute as
    // a path (for example bg_ev_add_lyc's draw/file pair).
    for (auto& parameter : parameters) {
      parameter.second = Value(parameter.second.ToString());
    }
    script::LuaError lua_error;
    if (!lua_.Call(function_name, parameters, nullptr, &lua_error)) {
      // Native CArtemis::CommandCalllua catches the luabind::error that
      // CLua::CallFunction throws on a Lua runtime failure, stores the
      // message, and only logs it at level 1 through CArtemis::Log; the
      // script engine then continues with the next command. Shipped titles
      // rely on this leniency: the official CN data of at least one game
      // contains {"cgdel", id="9s"} ast entries whose quickjump
      // storeQJumpStack handler performs arithmetic on a string id, so
      // scriptMainloop raises exactly such an error mid-callback and the
      // stock engine skips the rest of that callback without halting.
      DebugLog(1, "[Lua] calllua " + function_name + ": " +
                      lua_error.message);
      if (error != nullptr) *error = {};
      return true;
    }
    return true;
  }
  if (command == "var") return ExecuteVariable(tag, error);
  if (command == "macroadd") {
    const Value* file = Attribute(tag, "file");
    if (file == nullptr) {
      SetError(error, "macroadd requires a file attribute");
      return false;
    }
    const std::string requested_file = file->ToString();
    // CArtemis treats optional macro packs as best-effort includes.  Some
    // shipped games reference adv/neko macro libraries that are not present
    // in their PF archive; aborting the boot script here leaves the renderer
    // on its initial black frame.  Keep parse/I/O failures for existing files
    // fatal, while allowing a genuinely absent include to fall through.
    if (vfs_ != nullptr) {
      const std::string normalized = NormalizePath(requested_file);
      bool exists = vfs_->Exists(normalized);
      if (!exists && !EndsWithInsensitive(normalized, ".iet") &&
          !EndsWithInsensitive(normalized, ".txt")) {
        exists = vfs_->Exists(normalized + ".iet") ||
                 vfs_->Exists(normalized + ".txt");
      }
      if (!exists) {
        last_debug_message_ = "Artemis optional macro library not found: " +
                              requested_file;
        if (error != nullptr) *error = {};
        return true;
      }
    }
    return RegisterMacros(requested_file, error);
  }
  if (command == "macrodel") {
    // CommandMacrodel compares the `file` attribute with CArtemis' macro
    // library vector and removes the first matching library. It does not
    // delete a single macro by name. Rebuild the lookup map so an earlier
    // library shadowed by the removed one becomes visible again.
    const Value* file = Attribute(tag, "file");
    const std::string requested =
        NormalizePath(file != nullptr ? file->ToString() : std::string());
    const auto found = std::find_if(
        macro_libraries_.begin(), macro_libraries_.end(),
        [&](const std::shared_ptr<DocumentRecord>& document) {
          if (document == nullptr) return false;
          const std::string registered = NormalizePath(document->path);
          return registered == requested ||
                 (!EndsWithInsensitive(requested, ".iet") &&
                  !EndsWithInsensitive(requested, ".txt") &&
                  (registered == requested + ".iet" ||
                   registered == requested + ".txt"));
        });
    if (found != macro_libraries_.end()) {
      macro_libraries_.erase(found);
      macros_.clear();
      for (const auto& document : macro_libraries_) {
        if (document == nullptr) continue;
        for (size_t index = 0; index < document->document.nodes().size();
             ++index) {
          const auto& node = document->document.nodes()[index];
          if (node.type != script::IetNodeType::kLabel ||
              node.name.empty()) {
            continue;
          }
          macros_[NormalizeCommand(node.name)] = {document, index};
        }
      }
    }
    return true;
  }
  if (command == "tag") {
    const Value* data = Attribute(tag, "data");
    if (data == nullptr || data->ToString().empty()) return true;
    const auto fields = ExplodeEscapedCsv(data->ToString());
    // Native CommandTag requires one command field followed by complete
    // name/value pairs.  It logs and ignores malformed data.
    if (fields.empty() || fields.front().empty() ||
        (fields.size() & 1u) == 0u) {
      last_debug_message_ = "malformed Artemis serialized tag: " +
                            data->ToString();
      return true;
    }
    RuntimeTag nested;
    nested.name = fields.front();
    for (size_t index = 1; index + 1 < fields.size(); index += 2u) {
      nested.attributes[NormalizeCommand(fields[index])] =
          Value(fields[index + 1u]);
    }
    return ExecuteTag(std::move(nested), true, error);
  }
  const auto notify_sink = [&]() {
    if (sink_ == nullptr) return true;
    std::string sink_error;
    if (sink_->Execute(tag, &variables_, &sink_error)) return true;
    SetError(error, sink_error.empty() ? "Artemis command failed: " + command
                                       : sink_error);
    return false;
  };
  if (command == "@") {
    if (!notify_sink()) return false;
    // CommandAtMark assigns the text tween and always enters STATUS_CLICK_WAIT
    // in all three native libraries. CArtemis::Execute observes persistent
    // skip on its following frame and calls RewindStatus there. Bypassing the
    // status here lets one Step() cross every @ in a scenario and makes a
    // held Control key appear to jump directly to the next selection.
    SetRunState(ScriptRunState::kWaitingForInput);
    return true;
  }
  if (command == "wait") {
    if (!notify_sink()) return false;
    if (state_ == ScriptRunState::kWaitingForExternal ||
        state_ == ScriptRunState::kWaitingForTime ||
        state_ == ScriptRunState::kWaitingForInput) {
      // The native command sink may already have installed the wait: sound
      // deadlines with input=1 use STATUS_CLICK_WAIT, as do scenario text
      // tween waits. Do not replace either one with the generic tag timer.
      // Doing so leaves the sink's completion reason attached to a second
      // wait and lets that callback rewind the following @ automatically.
      return true;
    }
    // Native CommandWait gives synchronized sources precedence over the
    // ordinary timer. A present but unknown source is an immediate no-op.
    if (Attribute(tag, "se") != nullptr || Attribute(tag, "video") != nullptr ||
        Attribute(tag, "scenario") != nullptr) {
      return true;
    }
    const Value* time = Attribute(tag, "time");
    const int64_t milliseconds = time != nullptr
                                     ? static_cast<int64_t>(time->ToNumber())
                                     : 0;
    const Value* input_attribute = Attribute(tag, "input");
    const int64_t input_mode = input_attribute != nullptr
                                   ? static_cast<int64_t>(input_attribute->ToNumber())
                                   : 0;
    const bool skip = variables_.Get("s.status.commandskip").ToBoolean() ||
                      variables_.Get("s.status.controlskip").ToBoolean() ||
                      variables_.Get("t.sceneskip").ToBoolean();
    if (input_mode == 2 && skip) {
      return true;
    }
    // All three native variants store Now + time before selecting the public
    // status. input=1 is STATUS_CLICK_WAIT, but its timer remains active, so
    // it completes on either input or timeout. Even time=0 yields until the
    // next engine frame instead of becoming an unbounded click wait.
    if (input_mode == 1) {
      SetRunState(ScriptRunState::kWaitingForInput);
    } else {
      SetRunState(ScriptRunState::kWaitingForTime);
    }
    wait_until_ = NowMilliseconds() +
                  static_cast<uint64_t>(
                      std::max<int64_t>(0, milliseconds));
    wait_deadline_active_ = true;
    return true;
  }
  if (command == "stop") {
    if (!notify_sink()) return false;
    SetRunState(ScriptRunState::kStopped);
    return true;
  }
  if (!command.empty() && command.front() == '&') return true;

  if (IsRegisteredNativeBuiltinCommand(command, lua_.native_variant())) {
    return notify_sink();
  }

  const auto macro = macros_.find(command);
  if (macro != macros_.end()) {
    const EventResumeState interrupted_state = CaptureEventResumeState();
    if (!PushFrame(macro->second.document->path, command, &tag, true, error)) {
      return false;
    }
    // CommandMacro uses the same native StackIn/StackOut caret contract as a
    // script call, so its caller status must survive a synchronous Lua return.
    event_resume_states_[stack_.size()] = interrupted_state;
    return true;
  }
  if (sink_ == nullptr) return true;
  std::string sink_error;
  if (!sink_->Execute(tag, &variables_, &sink_error)) {
    // CArtemis::Command falls back to CommandMacro after the built-in table.
    // CommandMacro walks every registered macro library and, when no label
    // matches, emits a level-1 diagnostic and returns without changing the
    // public script status. Some scripts intentionally rely on this lenient
    // tail when a macro is missing. Offer the renderer sink first for host
    // extensions, but do not turn a sink miss into kError.
    last_debug_message_ =
        sink_error.empty() ? "unknown Artemis command ignored: " + command
                           : sink_error;
  }
  return true;
}

ScriptRunState ArtemisScriptEngine::Step(size_t command_budget,
                                         ScriptEngineError* error) {
  if (error != nullptr) *error = {};
  // A filtered tag may have queued the command that blocked the previous
  // Step. Apply the same target/STOP decision here as for inline commands;
  // STOP is a native DebugSkip completion boundary, never a wait to bypass.
  UpdateDebugSkipState();
  if (state_ == ScriptRunState::kWaitingForInput &&
      wait_deadline_active_ && NowMilliseconds() > wait_until_) {
    SetRunState(ScriptRunState::kRunning);
  }
  if (state_ == ScriptRunState::kWaitingForTime) {
    if (wait_deadline_active_ && NowMilliseconds() <= wait_until_) {
      return state_;
    }
    SetRunState(ScriptRunState::kRunning);
  }
  if (state_ != ScriptRunState::kRunning) return state_;

  size_t executed = 0;
  while (state_ == ScriptRunState::kRunning && executed < command_budget) {
    const auto queued = std::find_if(
        command_queue_.begin(), command_queue_.end(),
        [&](const QueuedCommand& command) {
          return command.stack_depth == stack_.size();
        });
    if (queued != command_queue_.end()) {
      RuntimeTag tag = std::move(queued->tag);
      command_queue_.erase(queued);
      // e:enqueueTag() is the post-filter execution queue used by Artemis tag
      // filters to expand a high-level command into native commands. Passing
      // queued tags through the filter again recursively re-expands commands
      // such as trans forever.
      if (!ExecuteTag(std::move(tag), false, error)) return state_;
      UpdateDebugSkipState();
      ++executed;
      continue;
    }
    if (stack_.empty()) {
      SetRunState(ScriptRunState::kExited);
      break;
    }
    Frame& frame = stack_.back();
    if (frame.node >= frame.document->document.nodes().size()) {
      ReturnFrame(error);
      continue;
    }
    PrefetchUpcomingText(frame);
    const size_t node_index = frame.node;
    const size_t node_depth = stack_.size();
    const auto node_document = frame.document;
    const script::IetNode node = frame.document->document.nodes()[node_index];
    if (sink_ != nullptr &&
        !sink_->BeforeScriptNode(CurrentFile(), node_index,
                                node, &variables_,
                                error != nullptr ? &error->message : nullptr)) {
      SetRunState(ScriptRunState::kError);
      return state_;
    }
    // The callback may dispatch a skip-out event and push another caret.
    if (stack_.size() != node_depth ||
        stack_.back().document != node_document ||
        stack_.back().node != node_index) continue;
    ++stack_.back().node;
    if (!ExecuteNode(node, node_index, error)) return state_;
    UpdateDebugSkipState();
    ++executed;
  }
  return state_;
}

void ArtemisScriptEngine::UpdateDebugSkipState() {
  if (debug_skip_target_ == 0 || state_ == ScriptRunState::kRunning ||
      state_ == ScriptRunState::kWaitingForExternal) {
    return;
  }
  const uint32_t cursor =
      stack_.empty() ? debug_skip_target_
                     : static_cast<uint32_t>(stack_.back().node);
  if (state_ == ScriptRunState::kStopped || cursor >= debug_skip_target_) {
    debug_skip_target_ = 0;
    debug_skip_completion_pending_ = true;
    return;
  }
  SetRunState(ScriptRunState::kRunning);
}

bool ArtemisScriptEngine::DrainDebugSkipCompletion() {
  const bool pending = debug_skip_completion_pending_;
  debug_skip_completion_pending_ = false;
  return pending;
}

void ArtemisScriptEngine::ResumeInput() {
  // A scenario text wait uses public status 1 too, but the first click only
  // finishes the assigned CTextLayer tween. Its completion callback then
  // advances the caret to the following @, which consumes the next click.
  if (state_ == ScriptRunState::kWaitingForInput &&
      external_wait_reason_ != "text_tween" &&
      external_wait_reason_ != "text_clear_tween") {
    SetRunState(ScriptRunState::kRunning);
  }
}

void ArtemisScriptEngine::ResumeStopped() {
  if (state_ == ScriptRunState::kStopped) {
    SetRunState(ScriptRunState::kRunning);
  }
}

void ArtemisScriptEngine::BeginExternalWait(std::string reason) {
  if (state_ != ScriptRunState::kWaitingForExternal) {
    external_wait_resume_state_ = state_;
  }
  external_wait_reason_ = std::move(reason);
  SetRunState(ScriptRunState::kWaitingForExternal);
}

void ArtemisScriptEngine::BeginScenarioTextWait(std::string reason,
                                                bool input) {
  external_wait_reason_ = std::move(reason);
  SetRunState(input ? ScriptRunState::kWaitingForInput
                    : ScriptRunState::kWaitingForTime);
}

void ArtemisScriptEngine::BeginTimeWaitUntil(uint64_t deadline_ms,
                                             bool input) {
  // Sound start timestamps come from the native monotonic clock. Script time
  // is also based on that epoch but may have been held while boot synchronously
  // opened/decompressed assets, so resynchronize before comparing an absolute
  // CSoundPlayer deadline.
  clock_ms_ = std::max(clock_ms_, script::LuaHost::NowMilliseconds());
  // CommandWait keeps the public STATUS_CLICK_WAIT when input=1 even when a
  // synchronized sound supplies the absolute deadline.  The status can then
  // be released by either a decide/skip edge or the sound-time deadline.
  SetRunState(input ? ScriptRunState::kWaitingForInput
                    : ScriptRunState::kWaitingForTime);
  wait_until_ = deadline_ms;
  wait_deadline_active_ = true;
}

bool ArtemisScriptEngine::ZeroDurationWaitPrecedesTween() const {
  if (state_ != ScriptRunState::kWaitingForTime ||
      !wait_deadline_active_ || wait_until_ != clock_ms_ || stack_.empty()) {
    return false;
  }
  const Frame& frame = stack_.back();
  const auto& nodes = frame.document->document.nodes();
  constexpr size_t kLookaheadNodes = 8;
  size_t inspected = 0;
  for (size_t index = frame.node;
       index < nodes.size() && inspected < kLookaheadNodes;
       ++index, ++inspected) {
    const script::IetNode& node = nodes[index];
    if (node.type == script::IetNodeType::kLabel ||
        node.type == script::IetNodeType::kLua) {
      continue;
    }
    if (node.type != script::IetNodeType::kTag || node.closing) return false;
    // The title-page compiler emits a cleanup/property tag before the first
    // tween.  Those tags are still part of the same native frame; stop the
    // lookahead at any visible or input command so this remains a narrow
    // presentation guard rather than changing ordinary zero-wait semantics.
    if (node.name == "lydel" || node.name == "lyprop") continue;
    return node.name == "tween" || node.name == "lytween";
  }
  return false;
}

bool ArtemisScriptEngine::ResumeExternalWait(const std::string& reason) {
  // A stopped event caret must remain stopped when the completed operation
  // belongs to the interrupted caret below it. Other live states can be the
  // continuation of the same operation: ADV transition handlers commonly
  // enter a fresh input wait before the transition callback arrives, and
  // that event must be rewound so it can return to the scenario.
  const bool current_wait_matches =
      external_wait_reason_ == reason &&
      state_ != ScriptRunState::kStopped;
  bool saved_wait_matches = false;
  const ScriptRunState rewound_state =
      external_wait_resume_state_.value_or(
          StateForNativeStatus(previous_native_status_));

  // Native RewindStatus assigns the previous public status directly; it does
  // not call SetStatus(0). This distinction matters when a stopped UI event
  // starts a transition: SetStatus(2) remembers STOP, and transition
  // completion must restore STOP after the event caret has finished. Keep the
  // event executing internally, but restore the public status captured before
  // the asynchronous operation instead of replacing it with RUNNING. The
  // StackIn snapshot itself remains immutable and is restored by ReturnFrame.
  // Events received while an external operation was already pending are the
  // exception: the callback completes that saved underlying wait, not a wait
  // started by the temporary event caret. The native runtime queues these
  // events until RewindStatus; update only snapshots that describe that exact
  // pending operation.
  size_t active_event_depth = 0;
  for (auto& resume_state : event_resume_states_) {
    if (resume_state.first <= stack_.size() &&
        resume_state.first > active_event_depth) {
      active_event_depth = resume_state.first;
    }
    EventResumeState& snapshot = resume_state.second;
    if (resume_state.first <= stack_.size() &&
        snapshot.state == ScriptRunState::kWaitingForExternal &&
        snapshot.external_wait_reason == reason) {
      saved_wait_matches = true;
      snapshot.native_status = snapshot.previous_native_status;
      snapshot.state = StateForNativeStatus(snapshot.native_status);
      snapshot.wait_until = 0;
      snapshot.wait_deadline_active = false;
      snapshot.external_wait_reason.clear();
    }
  }
  if (!current_wait_matches && !saved_wait_matches) return false;
  if (!current_wait_matches) {
    if (external_wait_reason_ == reason) external_wait_reason_.clear();
    return true;
  }

  external_wait_reason_.clear();
  external_wait_resume_state_.reset();
  if (state_ == ScriptRunState::kWaitingForInput &&
      rewound_state != ScriptRunState::kWaitingForInput) {
    last_input_wait_exit_reasons_ = ScriptWaitReasons();
    ++input_wait_exit_generation_;
  }
  wait_until_ = 0;
  wait_deadline_active_ = false;
  native_status_ = previous_native_status_;
  state_ = active_event_depth != 0 ? ScriptRunState::kRunning
                                   : rewound_state;
  return true;
}

void ArtemisScriptEngine::AdvanceFrame() {
  ++frame_number_;
  keys_pressed_.clear();
  keys_released_.clear();
  // OverrideKey mutates the current native input frame.  The platform input
  // update rebuilds those 320 statuses before the next onEnterFrame call, so
  // an override must not mask later hardware input indefinitely.
  key_overrides_.fill(-1);
}

void ArtemisScriptEngine::SetPointer(double x, double y, int64_t pointer_id,
                                     bool down) {
  SetPointer(x, y, pointer_id, down, true);
}

void ArtemisScriptEngine::SetPointer(double x, double y, int64_t pointer_id,
                                     bool down, bool resume_input) {
  mouse_point_ = {x, y, pointer_id};
  if (down) touch_points_[pointer_id] = mouse_point_;
  else touch_points_.erase(pointer_id);
  if (down && resume_input) ResumeInput();
}

void ArtemisScriptEngine::SetKey(int64_t key, bool down, bool resume_input) {
  if (down) {
    if (keys_down_.insert(key).second) keys_pressed_.insert(key);
    if (resume_input) ResumeInput();
  } else {
    if (keys_down_.erase(key) != 0) keys_released_.insert(key);
  }
}

bool ArtemisScriptEngine::FireEvent(
    const std::string& name,
    const std::unordered_map<std::string, Value>& parameters, bool* handled,
    std::string* error) {
  script::LuaError lua_error;
  if (!lua_.FireEvent(name, parameters, handled, &lua_error)) {
    if (error != nullptr) *error = lua_error.message;
    return false;
  }
  return true;
}

bool ArtemisScriptEngine::BeginRclick(const std::string& file,
                                      ScriptEngineError* error) {
  if (error != nullptr) *error = {};
  if (file.empty() || CurrentFile() == file) return false;
  const EventResumeState interrupted_state = CaptureEventResumeState();
  if (!PushFrame(file, {}, nullptr, false, error)) return false;
  // Native StackIn keeps the interrupted public status while it evaluates
  // rclick.iet. The event-resume slot is the equivalent representation in
  // this runtime and restores the wait/stop state when the menu returns.
  event_resume_states_[stack_.size()] = interrupted_state;
  return true;
}

bool ArtemisScriptEngine::LeaveRclick(const std::string& file,
                                      size_t base_depth,
                                      ScriptEngineError* error) {
  if (error != nullptr) *error = {};
  while (stack_.size() > base_depth) {
    if (!ReturnFrame(error)) return false;
  }
  if (base_depth == 0 || stack_.size() != base_depth ||
      CurrentFile() != file) {
    SetError(error, "Artemis rclick stack no longer references " + file);
    return false;
  }
  const size_t label = stack_.back().document->document.FindLabel("leave");
  if (label == script::kNoNode) {
    SetError(error, "Artemis label was not found: leave in " + file);
    return false;
  }
  Frame& frame = stack_.back();
  frame.node = label + 1u;
  frame.branch_entry = script::kNoNode;
  frame.macro = false;
  frame.macro_name.clear();
  state_ = ScriptRunState::kRunning;
  return true;
}

const std::string& ArtemisScriptEngine::current_file() const {
  static const std::string empty;
  return stack_.empty() ? empty : stack_.back().document->path;
}

bool ArtemisScriptEngine::CaptureState(ArtemisStateSnapshot* output,
                                       std::string* error) const {
  if (error != nullptr) error->clear();
  if (output == nullptr) {
    if (error != nullptr) *error = "Artemis script snapshot output is null";
    return false;
  }
  if (variables_.local_values().size() != stack_.size()) {
    if (error != nullptr) {
      *error = "Artemis script stack/local-frame depth mismatch";
    }
    return false;
  }
  ArtemisStateSnapshot snapshot;
  snapshot.persistent_variables =
      OrdinarySaveVariables(variables_.persistent_values());
  snapshot.local_variables.reserve(variables_.local_values().size());
  for (const auto& locals : variables_.local_values()) {
    snapshot.local_variables.push_back(OrdinarySaveVariables(locals));
  }
  snapshot.script_frames.reserve(stack_.size());
  for (const auto& frame : stack_) {
    ArtemisSavedScriptFrame saved;
    saved.file = frame.document->path;
    saved.node = frame.node;
    saved.branch_entry = frame.branch_entry == script::kNoNode
                             ? UINT64_MAX
                             : frame.branch_entry;
    saved.macro = frame.macro;
    saved.macro_name = frame.macro_name;
    const auto interrupted =
        event_resume_states_.find(snapshot.script_frames.size() + 1u);
    if (interrupted != event_resume_states_.end()) {
      saved.event_frame = true;
      saved.event_resume_state =
          static_cast<uint32_t>(interrupted->second.state);
    }
    snapshot.script_frames.push_back(std::move(saved));
  }
  snapshot.command_queue.reserve(command_queue_.size());
  snapshot.command_queue_depths.reserve(command_queue_.size());
  for (const auto& command : command_queue_) {
    snapshot.command_queue.push_back(command.tag);
    snapshot.command_queue_depths.push_back(
        static_cast<uint32_t>(command.stack_depth));
  }
  snapshot.script_state = static_cast<uint32_t>(state_);
  snapshot.wait_remaining_ms = 0;
  if (state_ == ScriptRunState::kWaitingForTime && wait_deadline_active_) {
    // Zero-duration waits still need one future frame after restore.
    snapshot.wait_remaining_ms =
        wait_until_ > clock_ms_ ? wait_until_ - clock_ms_ : 1;
  }
  snapshot.frame_number = frame_number_;
  *output = std::move(snapshot);
  return true;
}

bool ArtemisScriptEngine::RestoreState(const ArtemisStateSnapshot& snapshot,
                                       std::string* error) {
  if (error != nullptr) error->clear();
  if (snapshot.local_variables.size() != snapshot.script_frames.size()) {
    if (error != nullptr) {
      *error = "Artemis save stack/local-frame depth mismatch";
    }
    return false;
  }
  if (snapshot.script_state >
          static_cast<uint32_t>(ScriptRunState::kWaitingForExternal) ||
      snapshot.script_state == static_cast<uint32_t>(ScriptRunState::kError)) {
    if (error != nullptr) *error = "Artemis save has an invalid script state";
    return false;
  }

  std::vector<Frame> restored_stack;
  restored_stack.reserve(snapshot.script_frames.size());
  std::unordered_map<size_t, EventResumeState> restored_event_states;
  const ScriptRunState live_state = state_;
  const int live_native_status = native_status_;
  const int live_previous_native_status = previous_native_status_;
  for (size_t frame_index = 0; frame_index < snapshot.script_frames.size();
       ++frame_index) {
    const auto& saved = snapshot.script_frames[frame_index];
    ScriptEngineError load_error;
    std::shared_ptr<DocumentRecord> document;
    if (saved.event_frame && saved.file.empty()) {
      document = std::make_shared<DocumentRecord>();
    } else {
      document = LoadDocument(saved.file, &load_error);
    }
    if (document == nullptr) {
      // Loading is validation until every frame has passed.  LoadDocument
      // reports failures through the engine state during normal execution, so
      // restore it here to keep a rejected save atomic.
      state_ = live_state;
      native_status_ = live_native_status;
      previous_native_status_ = live_previous_native_status;
      if (error != nullptr) *error = load_error.message;
      return false;
    }
    if (saved.event_frame) {
      if (saved.event_resume_state >
              static_cast<uint32_t>(ScriptRunState::kWaitingForExternal) ||
          saved.event_resume_state ==
              static_cast<uint32_t>(ScriptRunState::kError)) {
        if (error != nullptr) *error = "Artemis save has an invalid event state";
        return false;
      }
      EventResumeState resume;
      resume.state = static_cast<ScriptRunState>(saved.event_resume_state);
      resume.native_status = NativeStatusForState(resume.state);
      resume.previous_native_status = resume.native_status;
      restored_event_states[frame_index + 1u] = std::move(resume);
    }
    if (saved.node > document->document.nodes().size() ||
        (saved.branch_entry != UINT64_MAX &&
         saved.branch_entry >= document->document.nodes().size())) {
      if (error != nullptr) {
        *error = "Artemis save references a script position outside " +
                 saved.file;
      }
      return false;
    }
    Frame frame;
    frame.document = std::move(document);
    frame.node = static_cast<size_t>(saved.node);
    frame.branch_entry = saved.branch_entry == UINT64_MAX
                             ? script::kNoNode
                             : static_cast<size_t>(saved.branch_entry);
    frame.macro = saved.macro;
    frame.macro_name = saved.macro_name;
    restored_stack.push_back(std::move(frame));
  }

  if (snapshot.command_queue.size() != snapshot.command_queue_depths.size()) {
    if (error != nullptr) *error = "Artemis save command/depth count mismatch";
    return false;
  }
  for (const uint32_t depth : snapshot.command_queue_depths) {
    if (depth > restored_stack.size()) {
      if (error != nullptr) *error = "Artemis save command stack depth is invalid";
      return false;
    }
  }

  // Native Deserialize first calls DeleteWithoutGlobalAndSystem on the live
  // root store, then merges the ordinary (non g./s./t.) save variables.
  // Preserve that behavior so a load cannot roll back globals or retain
  // temporaries. Older Aether saves did place g./s. values in their extension;
  // accepting those entries here migrates them when no BOWG sidecar exists.
  VariableStore::Frame restored_persistent = variables_.persistent_values();
  for (auto iterator = restored_persistent.begin();
       iterator != restored_persistent.end();) {
    if (IsGlobalOrSystemVariable(iterator->first)) {
      ++iterator;
    } else {
      iterator = restored_persistent.erase(iterator);
    }
  }
  for (const auto& value : snapshot.persistent_variables) {
    if (value.first.rfind("t.", 0) != 0) {
      restored_persistent.insert_or_assign(value.first, value.second);
    }
  }
  std::vector<VariableStore::Frame> restored_locals;
  restored_locals.reserve(snapshot.local_variables.size());
  for (const auto& locals : snapshot.local_variables) {
    restored_locals.push_back(OrdinarySaveVariables(locals));
  }
  variables_.Replace(std::move(restored_persistent),
                     std::move(restored_locals));
  RestoreSystemVariables();
  stack_ = std::move(restored_stack);
  event_resume_states_ = std::move(restored_event_states);
  command_queue_.clear();
  for (size_t index = 0; index < snapshot.command_queue.size(); ++index) {
    command_queue_.push_back(
        {snapshot.command_queue[index], snapshot.command_queue_depths[index]});
  }
  state_ = static_cast<ScriptRunState>(snapshot.script_state);
  if (state_ == ScriptRunState::kWaitingForTime) {
    wait_until_ = clock_ms_ + snapshot.wait_remaining_ms;
    wait_deadline_active_ = snapshot.wait_remaining_ms != 0;
    if (!wait_deadline_active_) state_ = ScriptRunState::kRunning;
  } else {
    // Native CCaret serialization preserves STATUS_CLICK_WAIT, but does not
    // serialize CommandWait's CArtemis deadline fields with that caret. A
    // loaded click wait is therefore stable until a new decide edge. Older
    // portable saves may contain a remaining deadline here; deliberately
    // discard it so Continue cannot turn into uncommanded progression.
    wait_until_ = 0;
    wait_deadline_active_ = false;
  }
  external_wait_reason_ = state_ == ScriptRunState::kWaitingForExternal
                              ? "external"
                              : std::string();
  if (state_ == ScriptRunState::kIdle && !stack_.empty()) {
    state_ = ScriptRunState::kRunning;
  }
  frame_number_ = snapshot.frame_number;
  native_status_ = NativeStatusForState(state_);
  previous_native_status_ = native_status_;
  keys_down_.clear();
  keys_pressed_.clear();
  keys_released_.clear();
  key_overrides_.fill(-1);
  debug_skip_target_ = 0;
  debug_skip_completion_pending_ = false;
  touch_points_.clear();
  return true;
}

bool ArtemisScriptEngine::QueryInput(const std::string& operation,
                                     int64_t key) const {
  const std::string normalized = NormalizeCommand(operation);
  if (key >= 0 && key < static_cast<int64_t>(key_overrides_.size())) {
    const int status = key_overrides_[static_cast<size_t>(key)];
    if (status >= 0) {
      if (normalized == "ispush") return (status & 2) != 0;
      if (normalized == "isdown") return (status & 4) != 0;
      if (normalized == "isdownedge") return (status & 8) != 0;
      if (normalized == "isupedge") return (status & 16) != 0;
      if (normalized == "isdecide") return (status & 32) != 0;
      return false;
    }
  }
  if (normalized == "isdown") return keys_down_.find(key) != keys_down_.end();
  if (normalized == "isupedge") {
    return keys_released_.find(key) != keys_released_.end();
  }
  return keys_pressed_.find(key) != keys_pressed_.end();
}

bool ArtemisScriptEngine::OverrideKey(std::optional<int64_t> key,
                                      std::optional<int64_t> status) {
  if (key.has_value() &&
      (*key < 0 || *key >= static_cast<int64_t>(key_overrides_.size()))) {
    return false;
  }
  // The native value is `(status & 0x3e) | 1`; bit zero is only the override
  // marker.  Store the observable status bits and use -1 for no override.
  const int value = status.has_value()
                        ? static_cast<int>(*status) & 0x3e
                        : -1;
  if (key.has_value()) {
    key_overrides_[static_cast<size_t>(*key)] = value;
  } else {
    key_overrides_.fill(value);
  }
  return true;
}

std::vector<int64_t> ArtemisScriptEngine::ConsumeOverrideDecideKeys() {
  std::vector<int64_t> keys;
  for (size_t index = 0; index < key_overrides_.size(); ++index) {
    int& status = key_overrides_[index];
    if (status < 0 || (status & 32) == 0) continue;
    keys.push_back(static_cast<int64_t>(index));
    status &= ~32;
  }
  return keys;
}

  bool ArtemisScriptEngine::EngineOperation(
    const std::string& operation, const std::vector<Value>& arguments,
    Value* result, std::string* error) {
  const std::string normalized = NormalizeCommand(operation);
  if (normalized == "getscriptsize") {
    if (error != nullptr) error->clear();
    const std::string path =
        !arguments.empty() ? arguments.front().ToString() : std::string();
    ScriptEngineError load_error;
    std::shared_ptr<DocumentRecord> document =
        LoadDocument(path.empty() ? CurrentFile() : path, &load_error);
    if (document == nullptr) {
      if (error != nullptr) *error = load_error.message;
      return false;
    }
    if (result != nullptr) {
      *result = Value(static_cast<int64_t>(document->document.nodes().size()));
    }
    return true;
  }
  if (normalized == "convertencoding") {
    if (error != nullptr) error->clear();
    if (result != nullptr) *result = Value();
    const std::string from_name =
        !arguments.empty() ? arguments[0].ToString() : std::string();
    const std::string to_name =
        arguments.size() > 1u ? arguments[1].ToString() : std::string();
    const std::string source =
        arguments.size() > 2u ? arguments[2].ToString() : std::string();
    const auto to = ParseNativeTextEncoding(to_name);
    if (!to.has_value()) return false;

    NativeTextEncoding from = DetectNativeTextEncoding(source);
    if (const auto explicit_from = ParseNativeTextEncoding(from_name);
        explicit_from.has_value()) {
      from = *explicit_from;
    }
    std::string converted;
    if (!ConvertTextEncoding(source, from, *to, &converted)) return false;
    if (result != nullptr) *result = Value(std::move(converted));
    return true;
  }
  if (normalized == "debugskip") {
    if (error != nullptr) error->clear();
    if (arguments.size() < 2u || stack_.empty()) return false;
    const script::IetDocument& document = stack_.back().document->document;
    int32_t requested_index = -1;
    int32_t requested_line = -1;
    std::string requested_label;
    for (size_t index = 0; index + 1u < arguments.size(); index += 2u) {
      const std::string selector =
          NormalizeCommand(arguments[index].ToString());
      if (selector == "index") {
        requested_index =
            static_cast<int32_t>(arguments[index + 1u].ToNumber());
      } else if (selector == "line") {
        requested_line =
            static_cast<int32_t>(arguments[index + 1u].ToNumber());
      } else if (selector == "label") {
        requested_label = arguments[index + 1u].ToString();
      }
    }

    // CLua::DebugSkip parses the complete table and then applies index, line,
    // and label in that order. -1 is the "not supplied" sentinel. All other
    // integer indices are stored directly in CArtemis as a uint32_t.
    if (requested_index != -1) {
      debug_skip_target_ = static_cast<uint32_t>(requested_index);
      debug_skip_completion_pending_ = false;
      return true;
    }

    size_t target = script::kNoNode;
    if (requested_line != -1) {
      const uint32_t line = static_cast<uint32_t>(requested_line);
      const auto& nodes = document.nodes();
      const auto found =
          std::find_if(nodes.begin(), nodes.end(),
                       [&](const script::IetNode& node) {
                         return node.line == line;
                       });
      if (found != nodes.end()) {
        target = static_cast<size_t>(found - nodes.begin());
      }
    }
    if (target == script::kNoNode) {
      target = document.FindLabel(requested_label);
    }
    if (target == script::kNoNode ||
        target >= std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    // Native uses zero as the inactive sentinel and stores the target block
    // index in CArtemis+13600.
    debug_skip_target_ = static_cast<uint32_t>(target);
    debug_skip_completion_pending_ = false;
    return true;
  }
  if (sink_ != nullptr &&
      sink_->EngineOperation(operation, arguments, result, error)) {
    return true;
  }
  return script::LuaHost::EngineOperation(operation, arguments, result,
                                          error);
}

std::optional<uint64_t> ArtemisScriptEngine::CreateEmoteLayer(
    const script::EmoteLayerOptions& options, std::string* error) {
  if (sink_ != nullptr) return sink_->CreateEmoteLayer(options, error);
  return script::LuaHost::CreateEmoteLayer(options, error);
}

std::optional<uint64_t> ArtemisScriptEngine::GetEmoteLayer(
    const std::string& id, bool next, std::string* error) {
  if (sink_ != nullptr) return sink_->GetEmoteLayer(id, next, error);
  return script::LuaHost::GetEmoteLayer(id, next, error);
}

std::optional<uint64_t> ArtemisScriptEngine::CloneEmotePlayer(
    uint64_t handle, std::string* error) {
  if (sink_ != nullptr) return sink_->CloneEmotePlayer(handle, error);
  return script::LuaHost::CloneEmotePlayer(handle, error);
}

bool ArtemisScriptEngine::AssignEmoteState(uint64_t destination,
                                           uint64_t source,
                                           std::string* error) {
  if (sink_ != nullptr) {
    return sink_->AssignEmoteState(destination, source, error);
  }
  return script::LuaHost::AssignEmoteState(destination, source, error);
}

bool ArtemisScriptEngine::InvokeEmotePlayer(
    const std::string& method, uint64_t handle,
    const std::vector<Value>& arguments, std::vector<Value>* results,
    std::string* error) {
  if (sink_ != nullptr) {
    return sink_->InvokeEmotePlayer(method, handle, arguments, results, error);
  }
  return script::LuaHost::InvokeEmotePlayer(method, handle, arguments, results,
                                            error);
}

std::string ArtemisScriptEngine::GetEmoteVersion() const {
  return sink_ != nullptr ? sink_->GetEmoteVersion()
                          : script::LuaHost::GetEmoteVersion();
}

std::vector<script::PointerPoint> ArtemisScriptEngine::TouchPoints() const {
  std::vector<script::PointerPoint> result;
  result.reserve(touch_points_.size());
  for (const auto& point : touch_points_) result.push_back(point.second);
  return result;
}

Value ArtemisScriptEngine::GetVariable(const std::string& name) const {
  return variables_.Get(name);
}

bool ArtemisScriptEngine::DispatchTag(const RuntimeTag& tag, bool enqueue,
                                      std::string* error) {
  PrefetchScenarioText(tag);
  if (enqueue) {
    command_queue_.push_back({tag, stack_.size()});
    return true;
  }
  // Lua's e:tag executes the native command before returning to Lua.  Expose
  // this re-entrant interval to the runtime so a cache miss cannot turn a
  // synchronous layer query into a deferred surface-barrier command.
  ++direct_tag_dispatch_depth_;
  ScriptEngineError engine_error;
  const bool result = ExecuteTag(tag, false, &engine_error);
  --direct_tag_dispatch_depth_;
  if (!result && error != nullptr) *error = engine_error.message;
  return result;
}

bool ArtemisScriptEngine::DispatchEvent(const RuntimeTag& event,
                                        std::string* error) {
  if (error != nullptr) error->clear();
  const Value* file_value = Attribute(event, "file");
  const Value* label_value = Attribute(event, "label");
  const Value* handler_value = Attribute(event, "handler");
  const std::string file =
      file_value != nullptr ? file_value->ToString() : std::string();
  const std::string label =
      label_value != nullptr ? label_value->ToString() : std::string();
  std::string handler = handler_value != nullptr
                            ? NormalizeCommand(handler_value->ToString())
                            : std::string();
  if (handler == "forcedcalllua") handler = "calllua";
  if (file.empty() && label.empty() && handler.empty()) return true;

  ScriptEngineError engine_error;
  if (!file.empty() || !label.empty()) {
    const bool call = Attribute(event, "call") != nullptr &&
                      Attribute(event, "call")->ToString() != "0";
    if (call) {
      const EventResumeState interrupted_state = CaptureEventResumeState();
      if (!PushFrame(file.empty() ? CurrentFile() : file, label, nullptr,
                     false, &engine_error)) {
        if (error != nullptr) *error = engine_error.message;
        return false;
      }
      event_resume_states_[stack_.size()] = interrupted_state;
    } else {
      RuntimeTag target;
      target.name = "jump";
      if (!file.empty()) target.attributes["file"] = Value(file);
      if (!label.empty()) target.attributes["label"] = Value(label);
      if (!ExecuteTag(std::move(target), false, &engine_error)) {
        if (error != nullptr) *error = engine_error.message;
        return false;
      }
    }
  } else {
    // StackIn("", "", true) creates an empty event caret.  Its only work is
    // the queued handler, after which StackOut restores the interrupted
    // stopped/waiting caret instead of continuing past it.
    const EventResumeState interrupted_state = CaptureEventResumeState();
    auto document = std::make_shared<DocumentRecord>();
    variables_.PushLocalFrame({});
    stack_.push_back({std::move(document), 0, script::kNoNode, false, {}});
    event_resume_states_[stack_.size()] = interrupted_state;
    state_ = ScriptRunState::kRunning;
    wait_until_ = 0;
    wait_deadline_active_ = false;
    native_status_ = 0;
    previous_native_status_ = 0;
  }

  if (!handler.empty()) {
    RuntimeTag handler_tag = event;
    handler_tag.name = std::move(handler);
    command_queue_.push_back({std::move(handler_tag), stack_.size()});
  }
  return true;
}

void ArtemisScriptEngine::DebugLog(int level, const std::string& message) {
  (void)level;
  last_debug_message_ = message;
}

bool ArtemisScriptEngine::ReadFile(const std::string& path,
                                   std::string* contents) const {
  if (vfs_ == nullptr || contents == nullptr) return false;
  std::vector<uint8_t> bytes;
  if (!vfs_->ReadAll(LogicalVfsPath(path), &bytes, nullptr)) return false;
  *contents = ToString(bytes);
  RememberScenarioText(path, *contents);
  return true;
}

bool ArtemisScriptEngine::FileExists(const std::string& path) const {
  const std::string normalized = LogicalVfsPath(path);
  return vfs_ != nullptr && vfs_->Exists(normalized);
}

void ArtemisScriptEngine::SetMagicPath(const std::string& alias,
                                       const std::string& path) {
  if (vfs_ != nullptr) vfs_->SetMagicPath(alias, NormalizePath(path));
}

int ArtemisScriptEngine::ScriptStatus() const {
  return native_status_;
}

void ArtemisScriptEngine::SetScriptStatus(int status) {
  previous_native_status_ = native_status_;
  native_status_ = status;
  const ScriptRunState requested_state = StateForNativeStatus(status);
  if (requested_state != ScriptRunState::kWaitingForInput &&
      requested_state != ScriptRunState::kWaitingForTime) {
    wait_until_ = 0;
    wait_deadline_active_ = false;
  }

  // An event caret runs with state_ == Running while its public status may be
  // Stop/Wait.  SetScriptStatus changes that current caret only.  The CCaret
  // snapshot owned by StackIn is immutable and ReturnFrame restores it.
  size_t active_event_depth = 0;
  for (const auto& resume_state : event_resume_states_) {
    if (resume_state.first <= stack_.size() &&
        resume_state.first > active_event_depth) {
      active_event_depth = resume_state.first;
    }
  }
  if (active_event_depth != 0) {
    state_ = requested_state;
    return;
  }
  state_ = requested_state;
}

void ArtemisScriptEngine::RewindStatus() {
  const ScriptRunState rewound_state =
      StateForNativeStatus(previous_native_status_);
  if (state_ == ScriptRunState::kWaitingForInput &&
      rewound_state != ScriptRunState::kWaitingForInput) {
    last_input_wait_exit_reasons_ = ScriptWaitReasons();
    ++input_wait_exit_generation_;
  }
  external_wait_reason_.clear();
  external_wait_resume_state_.reset();
  wait_until_ = 0;
  wait_deadline_active_ = false;
  native_status_ = previous_native_status_;
  state_ = rewound_state;
}

bool ArtemisScriptEngine::CanShowWaitGlyph() const {
  // Native STATUS_CLICK_WAIT also covers interruptible waits. Execute skips
  // GlyphOn while any timer, text-tween, sound or video wait source is active;
  // accepting a click alone does not make this a dialogue advance prompt.
  return state_ == ScriptRunState::kWaitingForInput &&
         !wait_deadline_active_ && external_wait_reason_ != "text_tween" &&
         external_wait_reason_ != "text_clear_tween" &&
         external_wait_reason_.rfind("sound:", 0) != 0 &&
         external_wait_reason_.rfind("video:", 0) != 0;
}

std::string ArtemisScriptEngine::ScriptWaitReason() const {
  if (state_ == ScriptRunState::kWaitingForTime) return "time";
  if (state_ == ScriptRunState::kWaitingForInput) return "input";
  if (state_ == ScriptRunState::kStopped) return "stop";
  if (state_ == ScriptRunState::kWaitingForExternal) {
    return external_wait_reason_;
  }
  return {};
}

std::unordered_map<std::string, Value>
ArtemisScriptEngine::ScriptWaitReasons() const {
  if (script_wait_reasons_override_.has_value()) {
    return *script_wait_reasons_override_;
  }
  std::unordered_map<std::string, Value> result;
  if ((state_ == ScriptRunState::kWaitingForTime ||
       state_ == ScriptRunState::kWaitingForInput) &&
      wait_deadline_active_) {
    result["time"] =
        Value(static_cast<int64_t>(static_cast<uint32_t>(wait_until_)));
  }
  if (external_wait_reason_ == "text_tween") {
    result["textTween"] = Value(int64_t{1});
  } else if (external_wait_reason_ == "text_clear_tween") {
    result["textClearTween"] = Value(int64_t{1});
  } else if (external_wait_reason_.rfind("sound:", 0) == 0) {
    result["sound"] = Value(external_wait_reason_.substr(6));
  } else if (external_wait_reason_.rfind("video:", 0) == 0) {
    result["video"] = Value(external_wait_reason_.substr(6));
  }
  return result;
}

std::vector<script::ScriptFrameInfo> ArtemisScriptEngine::GetScriptStack() const {
  std::vector<script::ScriptFrameInfo> result;
  result.reserve(stack_.size());
  for (size_t index = 0; index < stack_.size(); ++index) {
    const auto& frame = stack_[index];
    script::ScriptFrameInfo info;
    info.fields["file"] = Value(frame.document->path);
    info.fields["index"] = Value(static_cast<int64_t>(frame.node));
    const size_t depth = index + 1u;
    for (const QueuedCommand& queued : command_queue_) {
      if (queued.stack_depth == depth) {
        info.reserved_commands.push_back(queued.tag);
      }
    }
    // The native GetScriptStack implementation writes saved-caret queues from
    // index 1, but writes the live caret queue from index 0.
    info.reserved_commands_zero_based = index + 1u == stack_.size();
    result.push_back(std::move(info));
  }
  return result;
}

bool ArtemisScriptEngine::SetScriptStack(const script::ScriptFrameInfo& info) {
  const auto file = info.fields.find("file");
  const auto index = info.fields.find("index");
  if (file == info.fields.end()) return false;
  ScriptEngineError ignored;
  auto document = LoadDocument(file->second.ToString(), &ignored);
  if (document == nullptr) return false;
  const size_t node = index != info.fields.end()
                          ? static_cast<size_t>(
                                static_cast<int64_t>(index->second.ToNumber()))
                          : 0;
  if (stack_.empty()) {
    variables_.PushLocalFrame();
    stack_.push_back({document, node});
  } else {
    stack_.back().document = std::move(document);
    stack_.back().node = node;
  }
  return true;
}

std::optional<RuntimeTag> ArtemisScriptEngine::GetScriptBlock(
    const script::ScriptFrameInfo& query) const {
  const auto file = query.fields.find("file");
  const auto index = query.fields.find("index");
  if (file == query.fields.end() || index == query.fields.end()) return std::nullopt;
  auto self = const_cast<ArtemisScriptEngine*>(this);
  ScriptEngineError ignored;
  auto document = self->LoadDocument(file->second.ToString(), &ignored);
  const int64_t signed_node = static_cast<int64_t>(index->second.ToNumber());
  if (signed_node < 0) return std::nullopt;
  size_t node = static_cast<size_t>(signed_node);
  if (document == nullptr || document->document.nodes().empty()) return std::nullopt;
  if (node >= document->document.nodes().size()) return std::nullopt;
  // Native Artemis exposes every executable script block. Our parsed IR also
  // contains labels, so a macro stack may point at its entry label (index 0)
  // immediately after a filtered return. Prefer the preceding executable
  // node, then the following one when the entry label has no predecessor.
  const auto executable = [](const script::IetNode& candidate) {
    return candidate.type == script::IetNodeType::kTag ||
           candidate.type == script::IetNodeType::kText ||
           candidate.type == script::IetNodeType::kAtMark ||
           candidate.type == script::IetNodeType::kLua;
  };
  if (!executable(document->document.nodes()[node])) {
    size_t candidate = node;
    while (candidate > 0 &&
           !executable(document->document.nodes()[candidate])) {
      --candidate;
    }
    if (executable(document->document.nodes()[candidate])) {
      node = candidate;
    } else {
      candidate = node + 1u;
      while (candidate < document->document.nodes().size() &&
             !executable(document->document.nodes()[candidate])) {
        ++candidate;
      }
      if (candidate >= document->document.nodes().size()) return std::nullopt;
      node = candidate;
    }
  }
  const auto& iet_node = document->document.nodes()[node];
  RuntimeTag tag;
  if (iet_node.type == script::IetNodeType::kTag) {
    tag = ResolveTag(iet_node, nullptr);
  } else if (iet_node.type == script::IetNodeType::kText) {
    tag.name = "print";
    tag.attributes["data"] = Value(iet_node.text);
  } else if (iet_node.type == script::IetNodeType::kAtMark) {
    tag.name = "@";
  } else {
    tag.name = "lua";
    tag.attributes["data"] = Value(iet_node.text);
  }
  tag.line = static_cast<int64_t>(iet_node.line);
  return tag;
}

}  // namespace aetherinternal::artemis::runtime
