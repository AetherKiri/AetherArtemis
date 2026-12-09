#ifndef AETHERARTEMIS_SCRIPT_EXPRESSION_H_
#define AETHERARTEMIS_SCRIPT_EXPRESSION_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace aetherinternal::artemis::script {

class Value {
 public:
  Value() = default;
  Value(double value) : value_(value) {}
  Value(int64_t value) : value_(static_cast<double>(value)) {}
  Value(bool value) : value_(value) {}
  Value(std::string value) : value_(std::move(value)) {}
  Value(const char* value) : value_(std::string(value != nullptr ? value : "")) {}

  bool is_null() const { return std::holds_alternative<std::monostate>(value_); }
  bool is_number() const { return std::holds_alternative<double>(value_); }
  bool is_bool() const { return std::holds_alternative<bool>(value_); }
  bool is_string() const { return std::holds_alternative<std::string>(value_); }

  double ToNumber(bool* converted = nullptr) const;
  bool ToBoolean() const;
  std::string ToString() const;

 private:
  std::variant<std::monostate, double, bool, std::string> value_;
};

class VariableStore {
 public:
  using Frame = std::unordered_map<std::string, Value>;

  Value Get(const std::string& name) const;
  bool Exists(const std::string& name) const;
  bool ExistsLocal(const std::string& name) const;
  void Set(const std::string& name, Value value, bool local = false);
  bool Delete(const std::string& name, bool local_only = false);
  size_t DeleteTree(const std::string& name, bool local_only = false);
  size_t DeleteWithoutGlobalAndSystem();

  void PushLocalFrame(Frame values = {});
  void PopLocalFrame();
  size_t local_depth() const { return locals_.size(); }

  const Frame& persistent_values() const { return values_; }
  Frame& persistent_values() { return values_; }
  const std::vector<Frame>& local_values() const { return locals_; }
  void Replace(Frame persistent, std::vector<Frame> locals) {
    values_ = std::move(persistent);
    locals_ = std::move(locals);
  }

 private:
  Frame values_;
  std::vector<Frame> locals_;
};

struct ExpressionError {
  size_t offset = 0;
  std::string message;
  explicit operator bool() const { return !message.empty(); }
};

class ExpressionEvaluator {
 public:
  explicit ExpressionEvaluator(const VariableStore* variables)
      : variables_(variables) {}

  bool Evaluate(const std::string& source, Value* output,
                ExpressionError* error = nullptr) const;
  Value EvaluateOrLiteral(const std::string& source,
                          ExpressionError* error = nullptr) const;

 private:
  bool ExpandDynamicNames(const std::string& source, std::string* expanded,
                          ExpressionError* error, size_t recursion_depth) const;

  const VariableStore* variables_ = nullptr;
};

}  // namespace aetherinternal::artemis::script

#endif  // AETHERARTEMIS_SCRIPT_EXPRESSION_H_
