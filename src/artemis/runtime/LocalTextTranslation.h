#pragma once

#include <cstdint>
#include <string>

namespace aetherinternal::translation {

enum class TextTranslationState : uint32_t {
    Disabled = 0,
    Loading = 1,
    Ready = 2,
    Failed = 3,
};

#if defined(AETHERKIRI_INTERNAL_TEXT_TRANSLATION)
bool TransformText(const char* runtime_id, const std::string& input,
                   std::string* output);
void PrefetchText(const char* runtime_id, const std::string& input);
void SetRuntimeSkipping(const char* runtime_id, bool skipping);
TextTranslationState GetTextTranslationState();
#else
inline bool TransformText(const char*, const std::string&, std::string*) {
    return false;
}
inline void PrefetchText(const char*, const std::string&) {}
inline void SetRuntimeSkipping(const char*, bool) {}
inline TextTranslationState GetTextTranslationState() {
    return TextTranslationState::Disabled;
}
#endif

}  // namespace aetherinternal::translation
