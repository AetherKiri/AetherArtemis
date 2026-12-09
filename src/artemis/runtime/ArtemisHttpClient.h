#ifndef AETHERARTEMIS_RUNTIME_ARTEMIS_HTTP_CLIENT_H_
#define AETHERARTEMIS_RUNTIME_ARTEMIS_HTTP_CLIENT_H_

#include <atomic>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ArtemisScriptEngine.h"
#include "ArtemisVfs.h"

namespace aetherinternal::artemis::runtime {

struct ArtemisHttpResult {
  int code = 0;
  std::string data;
  std::string filename;
  std::string varname_code;
  std::string varname_data;
  std::string error;
  bool cancelled = false;
};

// Single-request asynchronous client matching CArtemisHttp. Native Artemis
// serializes requests, changes the script status to HTTP wait, and dispatches
// varname_code/varname_data when the request finishes.
class ArtemisHttpClient {
 public:
  explicit ArtemisHttpClient(storage::ArtemisVfs* vfs) : vfs_(vfs) {}
  ~ArtemisHttpClient();

  ArtemisHttpClient(const ArtemisHttpClient&) = delete;
  ArtemisHttpClient& operator=(const ArtemisHttpClient&) = delete;

  bool Start(const RuntimeTag& tag, std::string* error);
  // CSaveData::Unison is deliberately synchronous in all three native
  // libraries. An empty string means success; a non-empty string is the
  // protocol or transport error copied to s.result by CommandUnison.
  std::string Unison(const RuntimeTag& tag);
  void Cancel();
  bool active() const { return active_; }
  std::optional<ArtemisHttpResult> Poll();

 private:
  struct Request {
    bool post = false;
    std::string url;
    std::string filename;
    std::string varname_code;
    std::string varname_data;
    std::string header_key;
    std::string header_value;
    std::shared_ptr<std::atomic_bool> cancellation;
    struct Field {
      std::string key;
      std::string value;
      std::string file;
      std::vector<uint8_t> file_data;
    };
    std::vector<Field> fields;
  };

  static ArtemisHttpResult Perform(Request request);

  storage::ArtemisVfs* vfs_ = nullptr;
  std::future<ArtemisHttpResult> future_;
  std::shared_ptr<std::atomic_bool> cancellation_;
  bool active_ = false;
};

}  // namespace aetherinternal::artemis::runtime

#endif  // AETHERARTEMIS_RUNTIME_ARTEMIS_HTTP_CLIENT_H_
