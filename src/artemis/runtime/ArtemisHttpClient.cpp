#include "ArtemisHttpClient.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <utility>

#include <curl/curl.h>

namespace aetherinternal::artemis::runtime {
namespace {

std::string AttributeString(const RuntimeTag& tag, const std::string& name) {
  const auto found = tag.attributes.find(name);
  return found != tag.attributes.end() ? found->second.ToString()
                                      : std::string();
}

size_t ReceiveData(char* data, size_t size, size_t count, void* opaque) {
  if (data == nullptr || opaque == nullptr || size == 0) return 0;
  if (count > std::string().max_size() / size) return 0;
  const size_t bytes = size * count;
  static_cast<std::string*>(opaque)->append(data, bytes);
  return bytes;
}

void EnsureCurlInitialized() {
  static std::once_flag initialized;
  std::call_once(initialized, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

int TransferProgress(void* opaque, curl_off_t, curl_off_t, curl_off_t,
                     curl_off_t) {
  const auto* cancelled = static_cast<const std::atomic_bool*>(opaque);
  return cancelled != nullptr && cancelled->load() ? 1 : 0;
}

std::string UrlEncode(CURL* curl, const std::string& value) {
  char* encoded =
      curl_easy_escape(curl, value.data(), static_cast<int>(value.size()));
  if (encoded == nullptr) return {};
  std::string result(encoded);
  curl_free(encoded);
  return result;
}

bool IsHttpSuccess(long code) {
  return code >= 200 && code < 300;
}

struct SimpleHttpResult {
  CURLcode status = CURLE_FAILED_INIT;
  long code = 0;
  std::string data;
};

SimpleHttpResult PerformGet(const std::string& url) {
  SimpleHttpResult result;
  CURL* curl = curl_easy_init();
  if (curl == nullptr) return result;
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &ReceiveData);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.data);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "Artemis/AetherKiri");
  result.status = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.code);
  curl_easy_cleanup(curl);
  return result;
}

std::vector<std::string> SplitProtocolResponse(const std::string& response) {
  std::vector<std::string> fields;
  size_t begin = 0;
  for (;;) {
    const size_t comma = response.find(',', begin);
    fields.push_back(response.substr(
        begin, comma == std::string::npos ? std::string::npos : comma - begin));
    if (comma == std::string::npos) break;
    begin = comma + 1u;
  }
  return fields;
}

std::string TransportError(const SimpleHttpResult& result) {
  if (result.status != CURLE_OK) return curl_easy_strerror(result.status);
  if (!IsHttpSuccess(result.code)) {
    return "HTTP status " + std::to_string(result.code);
  }
  return {};
}

}  // namespace

ArtemisHttpClient::~ArtemisHttpClient() {
  if (active_ && future_.valid()) future_.wait();
}

bool ArtemisHttpClient::Start(const RuntimeTag& tag, std::string* error) {
  if (error != nullptr) error->clear();
  if (active_) return true;

  Request request;
  request.post = tag.name == "httppost";
  request.url = AttributeString(tag, "url");
  request.filename = AttributeString(tag, "filename");
  request.varname_code = AttributeString(tag, "varname_code");
  request.varname_data = AttributeString(tag, "varname_data");
  request.header_key = AttributeString(tag, "header_key");
  request.header_value = AttributeString(tag, "header_value");
  cancellation_ = std::make_shared<std::atomic_bool>(false);
  request.cancellation = cancellation_;
  if (request.url.empty()) {
    if (error != nullptr) *error = "Artemis HTTP request has no URL";
    return false;
  }

  for (size_t index = 0;; ++index) {
    const std::string suffix = std::to_string(index);
    const std::string key = AttributeString(tag, "key" + suffix);
    if (key.empty()) break;
    Request::Field field;
    field.key = key;
    field.value = AttributeString(tag, "value" + suffix);
    field.file = AttributeString(tag, "file" + suffix);
    if (!field.file.empty()) {
      if (vfs_ == nullptr ||
          !vfs_->ReadAll(field.file, &field.file_data, nullptr)) {
        if (error != nullptr) {
          *error = "Artemis HTTP upload file was not found: " + field.file;
        }
        return false;
      }
    }
    request.fields.push_back(std::move(field));
  }

  active_ = true;
  future_ = std::async(std::launch::async, &ArtemisHttpClient::Perform,
                       std::move(request));
  return true;
}

std::string ArtemisHttpClient::Unison(const RuntimeTag& tag) {
  EnsureCurlInitialized();
  if (vfs_ == nullptr) return "Artemis save storage is unavailable";

  const std::string file = AttributeString(tag, "file");
  const std::string server = AttributeString(tag, "server");
  const std::string appname = AttributeString(tag, "appname");
  const std::string id = AttributeString(tag, "id");
  const std::string pass = AttributeString(tag, "pass");
  if (file.empty() || server.empty()) return "Invalid unison parameters";

  CURL* encoder = curl_easy_init();
  if (encoder == nullptr) return "libcurl initialization failed";
  const std::string remote_filename =
      std::filesystem::path(file).filename().generic_u8string();
  const std::string query =
      "&appname=" + UrlEncode(encoder, appname) +
      "&id=" + UrlEncode(encoder, id) +
      "&pass=" + UrlEncode(encoder, pass) +
      "&filename=" + UrlEncode(encoder, remote_filename);
  curl_easy_cleanup(encoder);

  const SimpleHttpResult info =
      PerformGet(server + "?mode=info" + query);
  if (const std::string transport = TransportError(info);
      !transport.empty()) {
    return transport;
  }
  const std::vector<std::string> fields = SplitProtocolResponse(info.data);
  if (fields.size() >= 2u && fields[0] == "NG") return fields[1];
  if (fields.size() < 2u || fields[0] != "OK") {
    return "Invalid unison server response";
  }

  const std::time_t remote_time =
      static_cast<std::time_t>(std::strtoll(fields[1].c_str(), nullptr, 10));
  std::time_t local_time = 0;
  storage::PfError timestamp_error;
  if (!vfs_->LastWriteTime(file, &local_time, &timestamp_error)) {
    local_time = 0;
  }
  if (remote_time == local_time) return {};

  if (remote_time > local_time) {
    const SimpleHttpResult download =
        PerformGet(server + "?mode=down" + query);
    if (const std::string transport = TransportError(download);
        !transport.empty()) {
      return transport;
    }
    storage::PfError write_error;
    if (!vfs_->WriteAll(file, download.data.data(), download.data.size(),
                        &write_error)) {
      return write_error.message;
    }
    return {};
  }

  std::vector<uint8_t> bytes;
  storage::PfError read_error;
  if (!vfs_->ReadAll(file, &bytes, &read_error)) return read_error.message;

  CURL* curl = curl_easy_init();
  if (curl == nullptr) return "libcurl initialization failed";
  std::string response;
  curl_easy_setopt(curl, CURLOPT_URL, server.c_str());
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &ReceiveData);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "Artemis/AetherKiri");

  curl_mime* mime = curl_mime_init(curl);
  const auto add_text = [mime](const char* name, const std::string& value) {
    curl_mimepart* part = curl_mime_addpart(mime);
    curl_mime_name(part, name);
    curl_mime_data(part, value.data(), value.size());
  };
  add_text("mode", "up");
  add_text("appname", appname);
  add_text("id", id);
  add_text("pass", pass);
  add_text("filename", remote_filename);
  add_text("filetime", std::to_string(local_time));
  curl_mimepart* file_part = curl_mime_addpart(mime);
  curl_mime_name(file_part, "file");
  curl_mime_filename(file_part, remote_filename.c_str());
  curl_mime_data(file_part, reinterpret_cast<const char*>(bytes.data()),
                 bytes.size());
  curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);

  const CURLcode status = curl_easy_perform(curl);
  long response_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
  curl_mime_free(mime);
  curl_easy_cleanup(curl);
  if (status != CURLE_OK) return curl_easy_strerror(status);
  if (!IsHttpSuccess(response_code)) {
    return "HTTP status " + std::to_string(response_code);
  }
  const std::vector<std::string> upload_fields =
      SplitProtocolResponse(response);
  if (upload_fields.size() >= 2u && upload_fields[0] == "NG") {
    return upload_fields[1];
  }
  if (upload_fields.empty() || upload_fields[0] != "OK") {
    return "Invalid unison server response";
  }
  return {};
}

void ArtemisHttpClient::Cancel() {
  if (cancellation_ != nullptr) cancellation_->store(true);
}

std::optional<ArtemisHttpResult> ArtemisHttpClient::Poll() {
  if (!active_ || !future_.valid() ||
      future_.wait_for(std::chrono::milliseconds(0)) !=
          std::future_status::ready) {
    return std::nullopt;
  }
  active_ = false;
  return future_.get();
}

ArtemisHttpResult ArtemisHttpClient::Perform(Request request) {
  EnsureCurlInitialized();
  ArtemisHttpResult result;
  result.filename = request.filename;
  result.varname_code = request.varname_code;
  result.varname_data = request.varname_data;

  CURL* curl = curl_easy_init();
  if (curl == nullptr) {
    result.code = -1;
    result.error = "libcurl initialization failed";
    return result;
  }
  curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &ReceiveData);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.data);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "Artemis/AetherKiri");
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &TransferProgress);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, request.cancellation.get());

  curl_slist* headers = nullptr;
  if (!request.header_key.empty()) {
    const std::string header =
        request.header_key + ": " + request.header_value;
    headers = curl_slist_append(headers, header.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  }

  curl_mime* mime = nullptr;
  std::string form;
  if (request.post) {
    const bool multipart = std::any_of(
        request.fields.begin(), request.fields.end(),
        [](const Request::Field& field) { return !field.file.empty(); });
    if (multipart) {
      mime = curl_mime_init(curl);
      for (const Request::Field& field : request.fields) {
        curl_mimepart* part = curl_mime_addpart(mime);
        curl_mime_name(part, field.key.c_str());
        if (!field.file.empty()) {
          curl_mime_filename(part, field.file.c_str());
          curl_mime_data(part,
                         reinterpret_cast<const char*>(field.file_data.data()),
                         field.file_data.size());
        } else {
          curl_mime_data(part, field.value.data(), field.value.size());
        }
      }
      curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    } else {
      for (const Request::Field& field : request.fields) {
        char* key = curl_easy_escape(curl, field.key.c_str(),
                                     static_cast<int>(field.key.size()));
        char* value = curl_easy_escape(curl, field.value.c_str(),
                                       static_cast<int>(field.value.size()));
        if (!form.empty()) form.push_back('&');
        if (key != nullptr) form += key;
        form.push_back('=');
        if (value != nullptr) form += value;
        curl_free(key);
        curl_free(value);
      }
      curl_easy_setopt(curl, CURLOPT_POST, 1L);
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, form.data());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                       static_cast<long>(form.size()));
    }
  }

  const CURLcode status = curl_easy_perform(curl);
  long response_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
  if (status == CURLE_OK) {
    result.code = static_cast<int>(response_code);
  } else if (status == CURLE_ABORTED_BY_CALLBACK &&
             request.cancellation != nullptr &&
             request.cancellation->load()) {
    result.code = 0;
    result.cancelled = true;
  } else {
    result.code = -static_cast<int>(status);
    result.error = curl_easy_strerror(status);
  }

  curl_mime_free(mime);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  return result;
}

}  // namespace aetherinternal::artemis::runtime
