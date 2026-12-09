#include "Expression.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string_view>
#include <utility>

namespace aetherinternal::artemis::script {
namespace {

bool ParseNumber(const std::string& source, double* output) {
  if (source.empty()) return false;
  char* end = nullptr;
  errno = 0;
  const double value = std::strtod(source.c_str(), &end);
  if (errno == ERANGE || end == source.c_str() || *end != '\0') return false;
  *output = value;
  return true;
}

bool IsIdentifierByte(unsigned char value) {
  return value >= 0x80u || std::isalnum(value) != 0 || value == '_' ||
         value == '.';
}

enum class TokenType {
  kEnd,
  kNumber,
  kString,
  kIdentifier,
  kLeftParen,
  kRightParen,
  kPlus,
  kMinus,
  kMultiply,
  kDivide,
  kModulo,
  kNot,
  kEqual,
  kNotEqual,
  kLess,
  kLessEqual,
  kGreater,
  kGreaterEqual,
  kAnd,
  kOr,
};

struct Token {
  TokenType type = TokenType::kEnd;
  std::string text;
  double number = 0;
  size_t offset = 0;
};

class Parser {
 public:
  Parser(std::string source, const VariableStore* variables,
         bool first_number_is_variable)
      : source_(std::move(source)),
        variables_(variables),
        first_number_is_variable_(first_number_is_variable) {
    Next();
  }

  bool Parse(Value* output, ExpressionError* error) {
    error_ = error;
    if (error_ != nullptr) *error_ = {};
    bool string_literal = false;
    if (!ParseOr(output, &string_literal)) return false;
    if (token_.type != TokenType::kEnd) {
      return Fail("unexpected token after expression", token_.offset);
    }
    return true;
  }

 private:
  bool Fail(std::string message, size_t offset) {
    if (error_ != nullptr) {
      error_->offset = offset;
      error_->message = std::move(message);
    }
    return false;
  }

  void Next() {
    while (cursor_ < source_.size() &&
           std::isspace(static_cast<unsigned char>(source_[cursor_])) != 0) {
      ++cursor_;
    }
    token_ = {};
    token_.offset = cursor_;
    if (cursor_ == source_.size()) return;
    const char value = source_[cursor_];
    auto two = [&](char second, TokenType type) {
      if (cursor_ + 1u < source_.size() && source_[cursor_ + 1u] == second) {
        token_.type = type;
        cursor_ += 2u;
        return true;
      }
      return false;
    };
    if (value == '&' && two('&', TokenType::kAnd)) return;
    if (value == '|' && two('|', TokenType::kOr)) return;
    if (value == '=' && two('=', TokenType::kEqual)) return;
    if (value == '!' && two('=', TokenType::kNotEqual)) return;
    if (value == '<' && two('=', TokenType::kLessEqual)) return;
    if (value == '>' && two('=', TokenType::kGreaterEqual)) return;
    switch (value) {
      case '(': token_.type = TokenType::kLeftParen; ++cursor_; return;
      case ')': token_.type = TokenType::kRightParen; ++cursor_; return;
      case '+': token_.type = TokenType::kPlus; ++cursor_; return;
      case '-': token_.type = TokenType::kMinus; ++cursor_; return;
      case '*': token_.type = TokenType::kMultiply; ++cursor_; return;
      case '/': token_.type = TokenType::kDivide; ++cursor_; return;
      case '%': token_.type = TokenType::kModulo; ++cursor_; return;
      case '!': token_.type = TokenType::kNot; ++cursor_; return;
      case '<': token_.type = TokenType::kLess; ++cursor_; return;
      case '>': token_.type = TokenType::kGreater; ++cursor_; return;
      default: break;
    }
    if (value == '\'' || value == '"') {
      const char quote = value;
      ++cursor_;
      token_.type = TokenType::kString;
      while (cursor_ < source_.size() && source_[cursor_] != quote) {
        char character = source_[cursor_++];
        if (character == '\\' && cursor_ < source_.size()) {
          character = source_[cursor_++];
          if (character == 'n') token_.text.push_back('\n');
          else if (character == 'r') token_.text.push_back('\r');
          else if (character == 't') token_.text.push_back('\t');
          else token_.text.push_back(character);
        } else {
          token_.text.push_back(character);
        }
      }
      // Native Artemis accepts a quoted value that reaches the end of the
      // expression without a closing quote and uses the collected bytes as
      // the string value.  Shipped commercial templates depend on this
      // permissive behavior for save/load overwrite dialog titles such as
      // `$'SAVE : `.  Keeping kString here also lets the normal parser advance
      // to kEnd after consuming the value.
      if (cursor_ < source_.size()) ++cursor_;
      return;
    }
    const unsigned char first = static_cast<unsigned char>(value);
    if (std::isdigit(first) != 0 ||
        (value == '.' && cursor_ + 1u < source_.size() &&
         std::isdigit(static_cast<unsigned char>(source_[cursor_ + 1u])) != 0)) {
      const size_t begin = cursor_;
      char* end = nullptr;
      token_.number = std::strtod(source_.c_str() + cursor_, &end);
      cursor_ = static_cast<size_t>(end - source_.c_str());
      token_.text = source_.substr(begin, cursor_ - begin);
      if (begin == 0 && first_number_is_variable_) {
        token_.type = TokenType::kIdentifier;
      } else {
        token_.type = TokenType::kNumber;
      }
      return;
    }
    if (IsIdentifierByte(first)) {
      const size_t begin = cursor_++;
      while (cursor_ < source_.size() &&
             IsIdentifierByte(static_cast<unsigned char>(source_[cursor_]))) {
        ++cursor_;
      }
      token_.type = TokenType::kIdentifier;
      token_.text = source_.substr(begin, cursor_ - begin);
      return;
    }
    token_.type = TokenType::kEnd;
    ++cursor_;
  }

  bool ParseOr(Value* output, bool* string_literal) {
    if (!ParseAnd(output, string_literal)) return false;
    while (token_.type == TokenType::kOr) {
      Next();
      Value right;
      bool right_string_literal = false;
      if (!ParseAnd(&right, &right_string_literal)) return false;
      *output = Value(output->ToBoolean() || right.ToBoolean());
      *string_literal = false;
    }
    return true;
  }

  bool ParseAnd(Value* output, bool* string_literal) {
    if (!ParseEquality(output, string_literal)) return false;
    while (token_.type == TokenType::kAnd) {
      Next();
      Value right;
      bool right_string_literal = false;
      if (!ParseEquality(&right, &right_string_literal)) return false;
      *output = Value(output->ToBoolean() && right.ToBoolean());
      *string_literal = false;
    }
    return true;
  }

  static int Compare(const Value& left, const Value& right) {
    bool left_numeric = false;
    bool right_numeric = false;
    const double left_number = left.ToNumber(&left_numeric);
    const double right_number = right.ToNumber(&right_numeric);
    if (left_numeric && right_numeric) {
      if (left_number < right_number) return -1;
      if (left_number > right_number) return 1;
      return 0;
    }
    const std::string left_string = left.ToString();
    const std::string right_string = right.ToString();
    if (left_string < right_string) return -1;
    if (left_string > right_string) return 1;
    return 0;
  }

  bool ParseEquality(Value* output, bool* string_literal) {
    if (!ParseRelational(output, string_literal)) return false;
    while (token_.type == TokenType::kEqual ||
           token_.type == TokenType::kNotEqual) {
      const TokenType operation = token_.type;
      Next();
      Value right;
      bool right_string_literal = false;
      if (!ParseRelational(&right, &right_string_literal)) return false;
      const bool equal = Compare(*output, right) == 0;
      *output = Value(operation == TokenType::kEqual ? equal : !equal);
      *string_literal = false;
    }
    return true;
  }

  bool ParseRelational(Value* output, bool* string_literal) {
    if (!ParseAdditive(output, string_literal)) return false;
    while (token_.type == TokenType::kLess ||
           token_.type == TokenType::kLessEqual ||
           token_.type == TokenType::kGreater ||
           token_.type == TokenType::kGreaterEqual) {
      const TokenType operation = token_.type;
      Next();
      Value right;
      bool right_string_literal = false;
      if (!ParseAdditive(&right, &right_string_literal)) return false;
      const int comparison = Compare(*output, right);
      bool result = false;
      if (operation == TokenType::kLess) result = comparison < 0;
      else if (operation == TokenType::kLessEqual) result = comparison <= 0;
      else if (operation == TokenType::kGreater) result = comparison > 0;
      else result = comparison >= 0;
      *output = Value(result);
      *string_literal = false;
    }
    return true;
  }

  bool ParseAdditive(Value* output, bool* string_literal) {
    if (!ParseMultiplicative(output, string_literal)) return false;
    while (token_.type == TokenType::kPlus || token_.type == TokenType::kMinus) {
      const TokenType operation = token_.type;
      Next();
      Value right;
      bool right_string_literal = false;
      if (!ParseMultiplicative(&right, &right_string_literal)) return false;
      bool left_numeric = false;
      bool right_numeric = false;
      const double left_number = output->ToNumber(&left_numeric);
      const double right_number = right.ToNumber(&right_numeric);
      const bool concatenate =
          operation == TokenType::kPlus &&
          (*string_literal || right_string_literal || !left_numeric ||
           !right_numeric);
      if (concatenate) {
        *output = Value(output->ToString() + right.ToString());
      } else {
        *output = Value(operation == TokenType::kPlus
                            ? left_number + right_number
                            : left_number - right_number);
      }
      *string_literal = concatenate;
    }
    return true;
  }

  bool ParseMultiplicative(Value* output, bool* string_literal) {
    if (!ParseUnary(output, string_literal)) return false;
    while (token_.type == TokenType::kMultiply ||
           token_.type == TokenType::kDivide ||
           token_.type == TokenType::kModulo) {
      const TokenType operation = token_.type;
      const size_t operation_offset = token_.offset;
      Next();
      Value right;
      bool right_string_literal = false;
      if (!ParseUnary(&right, &right_string_literal)) return false;
      const double left_number = output->ToNumber();
      const double right_number = right.ToNumber();
      if ((operation == TokenType::kDivide || operation == TokenType::kModulo) &&
          right_number == 0) {
        return Fail("division by zero", operation_offset);
      }
      if (operation == TokenType::kMultiply) *output = Value(left_number * right_number);
      else if (operation == TokenType::kDivide) {
        // CCompute::Computing uses signed integer division in all three
        // Artemis builds.  Script layout expressions rely on truncation
        // toward zero (for example, slot / 4 selects a grid row).
        *output = Value(std::trunc(left_number / right_number));
      }
      else *output = Value(std::fmod(left_number, right_number));
      *string_literal = false;
    }
    return true;
  }

  bool ParseUnary(Value* output, bool* string_literal) {
    if (token_.type == TokenType::kNot) {
      Next();
      if (!ParseUnary(output, string_literal)) return false;
      *output = Value(!output->ToBoolean());
      *string_literal = false;
      return true;
    }
    if (token_.type == TokenType::kMinus) {
      Next();
      if (!ParseUnary(output, string_literal)) return false;
      *output = Value(-output->ToNumber());
      *string_literal = false;
      return true;
    }
    if (token_.type == TokenType::kPlus) {
      Next();
      if (!ParseUnary(output, string_literal)) return false;
      *output = Value(output->ToNumber());
      *string_literal = false;
      return true;
    }
    return ParsePrimary(output, string_literal);
  }

  bool ParsePrimary(Value* output, bool* string_literal) {
    if (token_.type == TokenType::kNumber) {
      *output = Value(token_.number);
      *string_literal = false;
      Next();
      return true;
    }
    if (token_.type == TokenType::kString) {
      *output = Value(token_.text);
      *string_literal = true;
      Next();
      return true;
    }
    if (token_.type == TokenType::kIdentifier) {
      if (token_.text == "true") *output = Value(true);
      else if (token_.text == "false") *output = Value(false);
      else if (token_.text == "nil" || token_.text == "null") *output = Value();
      else *output = variables_ != nullptr ? variables_->Get(token_.text) : Value();
      *string_literal = false;
      Next();
      return true;
    }
    if (token_.type == TokenType::kLeftParen) {
      Next();
      if (!ParseOr(output, string_literal)) return false;
      if (token_.type != TokenType::kRightParen) {
        return Fail("missing closing parenthesis", token_.offset);
      }
      Next();
      return true;
    }
    return Fail("expected a value", token_.offset);
  }

  std::string source_;
  const VariableStore* variables_ = nullptr;
  bool first_number_is_variable_ = false;
  size_t cursor_ = 0;
  Token token_;
  ExpressionError* error_ = nullptr;
};

}  // namespace

double Value::ToNumber(bool* converted) const {
  bool success = true;
  double result = 0;
  if (const auto* number = std::get_if<double>(&value_)) result = *number;
  else if (const auto* boolean = std::get_if<bool>(&value_)) result = *boolean ? 1 : 0;
  else if (const auto* string = std::get_if<std::string>(&value_)) {
    success = ParseNumber(*string, &result);
    if (!success) result = 0;
  } else {
    success = false;
  }
  if (converted != nullptr) *converted = success;
  return result;
}

bool Value::ToBoolean() const {
  if (const auto* boolean = std::get_if<bool>(&value_)) return *boolean;
  if (const auto* number = std::get_if<double>(&value_)) return *number != 0;
  if (const auto* string = std::get_if<std::string>(&value_)) {
    if (string->empty() || *string == "0" || *string == "false") return false;
    return true;
  }
  return false;
}

std::string Value::ToString() const {
  if (const auto* string = std::get_if<std::string>(&value_)) return *string;
  if (const auto* boolean = std::get_if<bool>(&value_)) return *boolean ? "1" : "0";
  if (const auto* number = std::get_if<double>(&value_)) {
    if (std::isfinite(*number) && std::floor(*number) == *number &&
        *number >= static_cast<double>(std::numeric_limits<int64_t>::min()) &&
        *number <= static_cast<double>(std::numeric_limits<int64_t>::max())) {
      return std::to_string(static_cast<int64_t>(*number));
    }
    std::ostringstream output;
    output << std::setprecision(15) << *number;
    return output.str();
  }
  return "0";
}

Value VariableStore::Get(const std::string& name) const {
  // CArtemisVariables::GetVariant only consults the live (back) local frame
  // before falling back to the persistent variable table.  Caller frames are
  // saved script-stack state, not lexical parent scopes, so walking through
  // them lets stale temporary values shadow a result just written globally.
  if (!locals_.empty()) {
    const auto found = locals_.back().find(name);
    if (found != locals_.back().end()) return found->second;
  }
  const auto found = values_.find(name);
  return found != values_.end() ? found->second : Value(int64_t{0});
}

bool VariableStore::Exists(const std::string& name) const {
  if (!locals_.empty() && locals_.back().find(name) != locals_.back().end()) {
    return true;
  }
  return values_.find(name) != values_.end();
}

bool VariableStore::ExistsLocal(const std::string& name) const {
  return !locals_.empty() &&
         locals_.back().find(name) != locals_.back().end();
}

void VariableStore::Set(const std::string& name, Value value, bool local) {
  if (local && !locals_.empty()) locals_.back()[name] = std::move(value);
  else values_[name] = std::move(value);
}

bool VariableStore::Delete(const std::string& name, bool local_only) {
  if (!locals_.empty()) {
    auto& local = locals_.back();
    const auto found = local.find(name);
    if (found != local.end()) {
      local.erase(found);
      return true;
    }
  }
  return !local_only && values_.erase(name) != 0;
}

size_t VariableStore::DeleteTree(const std::string& name, bool local_only) {
  const std::string prefix = name + ".";
  auto erase_matches = [&](Frame* frame) {
    size_t erased = 0;
    for (auto iterator = frame->begin(); iterator != frame->end();) {
      if (iterator->first == name || iterator->first.rfind(prefix, 0) == 0) {
        iterator = frame->erase(iterator);
        ++erased;
      } else {
        ++iterator;
      }
    }
    return erased;
  };
  size_t erased = 0;
  if (!locals_.empty()) erased += erase_matches(&locals_.back());
  if (!local_only) erased += erase_matches(&values_);
  return erased;
}

size_t VariableStore::DeleteWithoutGlobalAndSystem() {
  size_t erased = 0;
  for (auto iterator = values_.begin(); iterator != values_.end();) {
    const std::string& name = iterator->first;
    if (name == "g" || name == "s" || name.rfind("g.", 0) == 0 ||
        name.rfind("s.", 0) == 0) {
      ++iterator;
    } else {
      iterator = values_.erase(iterator);
      ++erased;
    }
  }
  return erased;
}

void VariableStore::PushLocalFrame(Frame values) {
  locals_.push_back(std::move(values));
}

void VariableStore::PopLocalFrame() {
  if (!locals_.empty()) locals_.pop_back();
}

bool ExpressionEvaluator::ExpandDynamicNames(const std::string& source,
                                             std::string* expanded,
                                             ExpressionError* error,
                                             size_t recursion_depth) const {
  if (recursion_depth > 32u) {
    if (error != nullptr) error->message = "dynamic variable nesting is too deep";
    return false;
  }
  *expanded = source;
  for (size_t cursor = 0; cursor < expanded->size(); ++cursor) {
    if ((*expanded)[cursor] != '(' || cursor == 0) continue;
    const unsigned char previous = static_cast<unsigned char>((*expanded)[cursor - 1u]);
    if (!IsIdentifierByte(previous)) continue;
    size_t depth = 1;
    char quote = 0;
    size_t end = cursor + 1u;
    for (; end < expanded->size(); ++end) {
      const char value = (*expanded)[end];
      if (quote != 0) {
        if (value == '\\' && end + 1u < expanded->size()) ++end;
        else if (value == quote) quote = 0;
      } else if (value == '\'' || value == '"') {
        quote = value;
      } else if (value == '(') {
        ++depth;
      } else if (value == ')' && --depth == 0) {
        break;
      }
    }
    if (end == expanded->size()) {
      if (error != nullptr) {
        error->offset = cursor;
        error->message = "dynamic variable segment is not closed";
      }
      return false;
    }
    const std::string inner = expanded->substr(cursor + 1u, end - cursor - 1u);
    Value value;
    ExpressionError inner_error;
    std::string dynamic_expression = "$" + inner;
    if (!Evaluate(dynamic_expression, &value, &inner_error)) {
      if (error != nullptr) *error = std::move(inner_error);
      return false;
    }
    expanded->replace(cursor, end - cursor + 1u, value.ToString());
    if (cursor != 0) --cursor;
  }
  return true;
}

bool ExpressionEvaluator::Evaluate(const std::string& source, Value* output,
                                   ExpressionError* error) const {
  if (error != nullptr) *error = {};
  if (output == nullptr) {
    if (error != nullptr) error->message = "expression output is null";
    return false;
  }
  size_t begin = 0;
  while (begin < source.size() &&
         std::isspace(static_cast<unsigned char>(source[begin])) != 0) {
    ++begin;
  }
  if (begin == source.size() || source[begin] != '$') {
    if (error != nullptr) error->message = "Artemis expression must start with $";
    return false;
  }
  ++begin;
  bool indirect = false;
  if (begin < source.size() && source[begin] == '$') {
    indirect = true;
    ++begin;
  }
  std::string expression = source.substr(begin);
  std::string expanded;
  if (!ExpandDynamicNames(expression, &expanded, error, 0)) return false;

  bool first_number_is_variable = false;
  size_t digit_end = 0;
  while (digit_end < expanded.size() &&
         std::isdigit(static_cast<unsigned char>(expanded[digit_end])) != 0) {
    ++digit_end;
  }
  if (digit_end != 0 && variables_ != nullptr) {
    first_number_is_variable = variables_->Exists(expanded.substr(0, digit_end));
  }
  Parser parser(std::move(expanded), variables_, first_number_is_variable);
  if (!parser.Parse(output, error)) return false;
  if (indirect) {
    *output = variables_ != nullptr ? variables_->Get(output->ToString()) : Value();
  }
  return true;
}

Value ExpressionEvaluator::EvaluateOrLiteral(const std::string& source,
                                             ExpressionError* error) const {
  const auto first = std::find_if_not(source.begin(), source.end(), [](unsigned char c) {
    return std::isspace(c) != 0;
  });
  if (first == source.end() || *first != '$') {
    if (error != nullptr) *error = {};
    return Value(source);
  }
  Value result;
  if (!Evaluate(source, &result, error)) return Value();
  return result;
}

}  // namespace aetherinternal::artemis::script
