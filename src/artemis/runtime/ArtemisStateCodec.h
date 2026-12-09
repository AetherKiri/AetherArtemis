#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_STATE_CODEC_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_STATE_CODEC_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <map>
#include <set>
#include <vector>

#include "Expression.h"
#include "LuaRuntime.h"

namespace aetherinternal::artemis::runtime {

struct ArtemisSavedScriptFrame {
  std::string file;
  uint64_t node = 0;
  uint64_t branch_entry = UINT64_MAX;
  bool macro = false;
  std::string macro_name;
  bool event_frame = false;
  uint32_t event_resume_state = 0;
};

// CBackLog is serialized as three parallel page deques plus four shared
// transition vectors. Keeping the native shape in the snapshot lets a save
// imported from any of the three Android runtimes restore completed pages
// without executing their script blocks a second time.
struct ArtemisSavedBacklogPage {
  float left = 0;
  float top = 0;
  float right = 0;
  float bottom = 0;
  std::string annotation;
  std::vector<script::RuntimeTag> font_properties;
  std::vector<script::RuntimeTag> script_blocks;
};

struct ArtemisStateSnapshot {
  std::map<std::string, std::set<uint32_t>> read_script_nodes;
  script::VariableStore::Frame persistent_variables;
  std::vector<script::VariableStore::Frame> local_variables;
  std::vector<ArtemisSavedScriptFrame> script_frames;
  std::vector<script::RuntimeTag> command_queue;
  std::vector<uint32_t> command_queue_depths;
  std::vector<script::RuntimeTag> runtime_journal;
  bool native_backlog_present = false;
  std::vector<ArtemisSavedBacklogPage> native_backlog_pages;
  std::array<std::vector<script::RuntimeTag>, 4> native_backlog_tweens;
  uint32_t script_state = 0;
  uint64_t wait_remaining_ms = 0;
  uint64_t frame_number = 0;
};

class ArtemisStateCodec final {
 public:
  static bool Encode(const ArtemisStateSnapshot& snapshot,
                     std::vector<uint8_t>* output,
                     std::string* error = nullptr);
  // Native CSaveData persists variables outside ordinary BOWS slots:
  // BOWG contains the g.* namespace and BOWX contains the s.* namespace.
  // `native_version` is 1002 for compatible and 1003 for the current/v2
  // runtimes.
  static bool EncodeNativeVariables(
      const script::VariableStore::Frame& variables, uint8_t native_type,
      uint32_t native_version, std::vector<uint8_t>* output,
      std::string* error = nullptr,
      const std::map<std::string, std::set<uint32_t>>& read_nodes = {});
  // Reduce a chronological command stream to the current CSaveData graph
  // without serializing the script/caret extension.
  static bool CompactRuntimeJournal(
      const std::vector<script::RuntimeTag>& journal,
      std::vector<script::RuntimeTag>* output,
      std::string* error = nullptr);
  static bool Decode(const void* data, size_t size,
                     ArtemisStateSnapshot* output,
                     std::string* error = nullptr);
};

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_STATE_CODEC_H_
