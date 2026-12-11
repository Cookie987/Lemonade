#ifndef LUA_RUNTIME_STUB

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "esphome/components/network/util.h"
#include "esphome/core/application.h"
#include "esphome/core/log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_http_client.h"

#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

#include "lua.hpp"
#include "lua_runtime.h"

namespace {

static const char *const TAG = "lua_http";
static const uint32_t HTTP_DEFAULT_TIMEOUT_MS = 10 * 60 * 1000UL;
// esp_http_client 的 config.buffer_size 同时用于「响应头缓冲区」，512 字节装不下
// CDN 的多条响应头（会出现 "HTTP_HEADER: Buffer length is small to fit all the headers"），
// 这里保持 2048：头解析和请求体走这条，别为下载去动它。
static const size_t HTTP_BUFFER_SIZE = 2048;
// 收体的读写块。esp_http_client_read() 会自己循环把 len 攒满，所以它可以远大于
// buffer_size；8 KB 一块喂 SD，避免 2 KB 碎片写把卡拖慢（400 KB/s 时从 200 次/秒
// 降到 50 次/秒）。不能放栈上：worker 栈只有 20 KB，TLS 握手已经吃掉大半。
static const size_t HTTP_IO_CHUNK_SIZE = 8192;
static const int HTTP_MAX_REDIRECTS = 5;
// HTTPS/TLS + Lua + JSON needs a lot of stack; this worker is separate from the Lua task.
static const uint32_t HTTP_WORKER_STACK = 20480;
static const size_t HTTP_MAX_INFLIGHT = 4;
// esp_http_client 每读 512 字节就会回调一次进度。原样转给 Lua 会把 app 任务打爆
// （5 MB 下载 ≈ 一万次 Lua 调用），所以按时间节流；首个和传输完成时照常放行。
static const uint32_t HTTP_PROGRESS_INTERVAL_MS = 100;

struct LuaHttpHeader {
  std::string name;
  std::string value;
};

struct LuaHttpEventData {
  std::vector<LuaHttpHeader> *response_headers;
  bool debug;
};

struct LuaHttpOptions {
  uint32_t timeout_ms{HTTP_DEFAULT_TIMEOUT_MS};
  bool timeout_forever{false};
  std::string dst;
  std::string adapter;
  bool debug{false};
  bool ipv6{false};
  int callback_ref{LUA_NOREF};
  int userdata_ref{LUA_NOREF};
};

struct HttpRequest {
  std::string method;
  std::string url;
  std::vector<LuaHttpHeader> headers;
  std::string body;
  std::string dst;
  std::string adapter;
  std::string ca_pem;
  std::string client_ca_pem;
  std::string client_key_pem;
  std::string client_password;
  uint32_t timeout_ms{HTTP_DEFAULT_TIMEOUT_MS};
  bool timeout_forever{false};
  bool debug{false};
  bool ipv6{false};
};

struct HttpResult {
  int code{-ESP_FAIL};
  std::vector<LuaHttpHeader> headers;
  std::string body;
  size_t body_len{0};
  bool download{false};
  bool ok{false};
};

// One in-flight async request. The worker owns a shared_ptr, the job table owns another
// one; cancellation just removes the table entry and lets the worker finish/free.
struct HttpJob {
  uint32_t id{0};
  std::string owner;
  HttpRequest req;
  HttpResult result;
  int co_ref{LUA_NOREF};
  std::atomic<bool> cancelled{false};
  bool done{false};        // guarded by g_jobs_lock
  bool dispatched{false};  // guarded by g_jobs_lock

  // 进度回调的引用和最新数值。worker 只写数值 + 发消息，回调本身由 app 任务
  // （lua_http_dispatch）执行，worker 永远不碰 Lua 状态。
  std::atomic<int> callback_ref{LUA_NOREF};
  std::atomic<int> userdata_ref{LUA_NOREF};
  std::atomic<size_t> progress_content{0};
  std::atomic<size_t> progress_body{0};
  std::atomic<bool> progress_pending{false};
  std::atomic<bool> progress_error_logged{false};
};

static SemaphoreHandle_t g_jobs_lock = nullptr;
static std::unordered_map<uint32_t, std::shared_ptr<HttpJob>> g_jobs;
static uint32_t g_next_job_id = 1;

// Persistent worker pool. Creating and deleting a 20 KB task per request churned PSRAM and
// dominated the cost of rapid successive requests (e.g. looking up several words in a row),
// so workers are created on demand, capped at HTTP_WORKER_POOL_MAX, and then kept alive
// waiting on this queue. Queue items are owning references (`std::shared_ptr<HttpJob> *`)
// so the worker owns the job for as long as it runs it.
static QueueHandle_t g_queue = nullptr;
static int g_worker_count = 0;  // guarded by g_jobs_lock
static const int HTTP_WORKER_POOL_MAX = HTTP_MAX_INFLIGHT;
static const int HTTP_QUEUE_LEN = 16;

static void ensure_jobs_lock() {
  if (g_jobs_lock == nullptr) g_jobs_lock = xSemaphoreCreateMutex();
}

static std::string to_upper(std::string s) {
  for (auto &ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  return s;
}

static esp_err_t lua_http_event_handler(esp_http_client_event_t *evt) {
  auto *user_data = static_cast<LuaHttpEventData *>(evt->user_data);
  if (user_data == nullptr || user_data->response_headers == nullptr) {
    return ESP_OK;
  }

  if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key != nullptr && evt->header_value != nullptr) {
    user_data->response_headers->push_back({evt->header_key, evt->header_value});
    if (user_data->debug) {
      ESP_LOGD(TAG, "response header: %s=%s", evt->header_key, evt->header_value);
    }
  }
  return ESP_OK;
}

static void lua_http_cleanup_refs(lua_State *L, LuaHttpOptions &opts) {
  if (opts.callback_ref != LUA_NOREF) {
    luaL_unref(L, LUA_REGISTRYINDEX, opts.callback_ref);
    opts.callback_ref = LUA_NOREF;
  }
  if (opts.userdata_ref != LUA_NOREF) {
    luaL_unref(L, LUA_REGISTRYINDEX, opts.userdata_ref);
    opts.userdata_ref = LUA_NOREF;
  }
}

// 释放一个 job 持有的 Lua 引用（协程 + 进度回调）。只能在这个脚本自己的 Lua 任务上
// 调用；workers 从不碰 Lua 状态。
static void lua_http_release_job_refs(lua_State *L, HttpJob &job) {
  int callback_ref = job.callback_ref.exchange(LUA_NOREF);
  if (callback_ref != LUA_NOREF) {
    luaL_unref(L, LUA_REGISTRYINDEX, callback_ref);
  }
  int userdata_ref = job.userdata_ref.exchange(LUA_NOREF);
  if (userdata_ref != LUA_NOREF) {
    luaL_unref(L, LUA_REGISTRYINDEX, userdata_ref);
  }
}

static bool lua_http_parse_headers(lua_State *L, int idx, std::vector<LuaHttpHeader> &headers, std::string &error) {
  idx = lua_absindex(L, idx);
  if (lua_isnoneornil(L, idx)) {
    return true;
  }
  if (!lua_istable(L, idx)) {
    error = "headers must be a table or nil";
    return false;
  }

  lua_pushnil(L);
  while (lua_next(L, idx) != 0) {
    size_t key_len = 0;
    size_t value_len = 0;

    const char *key = luaL_tolstring(L, -2, &key_len);
    std::string key_copy = key != nullptr ? std::string(key, key_len) : std::string();
    lua_pop(L, 1);

    const char *value = luaL_tolstring(L, -1, &value_len);
    std::string value_copy = value != nullptr ? std::string(value, value_len) : std::string();
    lua_pop(L, 1);

    headers.push_back({key_copy, value_copy});
    lua_pop(L, 1);
  }

  return true;
}

static bool lua_http_parse_opts(lua_State *L, int idx, LuaHttpOptions &opts, std::string &error) {
  idx = lua_absindex(L, idx);
  if (lua_isnoneornil(L, idx)) {
    return true;
  }
  if (!lua_istable(L, idx)) {
    error = "opts must be a table or nil";
    return false;
  }

  lua_getfield(L, idx, "timeout");
  if (!lua_isnil(L, -1)) {
    lua_Integer timeout_ms = luaL_checkinteger(L, -1);
    if (timeout_ms < 0) {
      lua_pop(L, 1);
      error = "opts.timeout must be >= 0";
      return false;
    }
    if (timeout_ms == 0) {
      opts.timeout_forever = true;
      opts.timeout_ms = std::numeric_limits<uint32_t>::max();
    } else {
      opts.timeout_ms = static_cast<uint32_t>(timeout_ms);
    }
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "dst");
  if (!lua_isnil(L, -1)) {
    size_t len = 0;
    const char *dst = luaL_checklstring(L, -1, &len);
    opts.dst.assign(dst, len);
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "adapter");
  if (!lua_isnil(L, -1)) {
    size_t len = 0;
    const char *adapter = luaL_checklstring(L, -1, &len);
    opts.adapter.assign(adapter, len);
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "debug");
  if (!lua_isnil(L, -1)) {
    opts.debug = lua_toboolean(L, -1);
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "ipv6");
  if (!lua_isnil(L, -1)) {
    opts.ipv6 = lua_toboolean(L, -1);
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "callback");
  if (!lua_isnil(L, -1)) {
    if (!lua_isfunction(L, -1)) {
      lua_pop(L, 1);
      error = "opts.callback must be a function";
      return false;
    }
    lua_pushvalue(L, -1);
    opts.callback_ref = luaL_ref(L, LUA_REGISTRYINDEX);
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "userdata");
  if (!lua_isnil(L, -1)) {
    lua_pushvalue(L, -1);
    opts.userdata_ref = luaL_ref(L, LUA_REGISTRYINDEX);
  }
  lua_pop(L, 1);

  return true;
}

static bool lua_http_parse_request(lua_State *L, HttpRequest &req, LuaHttpOptions &opts, std::string &error) {
  size_t method_len = 0;
  size_t url_len = 0;
  const char *method_arg = luaL_checklstring(L, 1, &method_len);
  const char *url_arg = luaL_checklstring(L, 2, &url_len);
  req.method.assign(method_arg, method_len);
  req.url.assign(url_arg, url_len);

  if (!lua_http_parse_headers(L, 3, req.headers, error)) {
    return false;
  }
  if (!lua_http_parse_opts(L, 5, opts, error)) {
    return false;
  }

  req.timeout_ms = opts.timeout_ms;
  req.timeout_forever = opts.timeout_forever;
  // Move (not copy) so that yielding out of http.request cannot leak these strings: the
  // coroutine's C frame is longjmp'd and its C++ destructors do not run.
  req.dst = std::move(opts.dst);
  req.adapter = std::move(opts.adapter);
  req.debug = opts.debug;
  req.ipv6 = opts.ipv6;

  if (!lua_isnoneornil(L, 4)) {
    size_t body_len = 0;
    const char *body = luaL_checklstring(L, 4, &body_len);
    req.body.assign(body, body_len);
  }

  auto copy_arg = [L, &error](int idx, std::string &out) {
    if (lua_isnoneornil(L, idx)) return;
    size_t len = 0;
    const char *value = luaL_checklstring(L, idx, &len);
    if (value == nullptr) {
      error = "PEM argument must be a string";
      return;
    }
    out.assign(value, len);
  };
  copy_arg(6, req.ca_pem);
  copy_arg(7, req.client_ca_pem);
  copy_arg(8, req.client_key_pem);
  copy_arg(9, req.client_password);

  return error.empty();
}

static bool lua_http_parse_method(const std::string &method, esp_http_client_method_t &method_idf) {
  const std::string upper = to_upper(method);
  if (upper == "GET") method_idf = HTTP_METHOD_GET;
  else if (upper == "POST") method_idf = HTTP_METHOD_POST;
  else if (upper == "PUT") method_idf = HTTP_METHOD_PUT;
  else if (upper == "PATCH") method_idf = HTTP_METHOD_PATCH;
  else if (upper == "DELETE") method_idf = HTTP_METHOD_DELETE;
  else if (upper == "HEAD") method_idf = HTTP_METHOD_HEAD;
  else if (upper == "OPTIONS") method_idf = HTTP_METHOD_OPTIONS;
  else if (upper == "COPY") method_idf = HTTP_METHOD_COPY;
  else if (upper == "MOVE") method_idf = HTTP_METHOD_MOVE;
  else if (upper == "LOCK") method_idf = HTTP_METHOD_LOCK;
  else if (upper == "UNLOCK") method_idf = HTTP_METHOD_UNLOCK;
  else if (upper == "PROPFIND") method_idf = HTTP_METHOD_PROPFIND;
  else if (upper == "PROPPATCH") method_idf = HTTP_METHOD_PROPPATCH;
  else if (upper == "MKCOL") method_idf = HTTP_METHOD_MKCOL;
  else if (upper == "REPORT") method_idf = HTTP_METHOD_REPORT;
  else if (upper == "NOTIFY") method_idf = HTTP_METHOD_NOTIFY;
  else if (upper == "SUBSCRIBE") method_idf = HTTP_METHOD_SUBSCRIBE;
  else if (upper == "UNSUBSCRIBE") method_idf = HTTP_METHOD_UNSUBSCRIBE;
  else return false;
  return true;
}

static bool lua_http_is_complete(int status_code, bool chunked, size_t content_length, size_t bytes_read,
                                 esp_http_client_handle_t client) {
  if ((status_code >= 100 && status_code < 200) || status_code == 204 || status_code == 205 || status_code == 304) {
    return true;
  }
  if (!chunked) {
    return bytes_read >= content_length;
  }
  return esp_http_client_is_complete_data_received(client);
}

static bool lua_http_invoke_progress(lua_State *L, int callback_ref, int userdata_ref, size_t content_length,
                                     size_t body_length, std::string &error) {
  if (callback_ref == LUA_NOREF) {
    return true;
  }

  lua_rawgeti(L, LUA_REGISTRYINDEX, callback_ref);
  lua_pushinteger(L, static_cast<lua_Integer>(content_length));
  lua_pushinteger(L, static_cast<lua_Integer>(body_length));
  if (userdata_ref != LUA_NOREF) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, userdata_ref);
  } else {
    lua_pushnil(L);
  }

  if (lua_pcall(L, 3, 0, 0) != LUA_OK) {
    const char *err = lua_tostring(L, -1);
    error = err != nullptr ? err : "progress callback failed";
    lua_pop(L, 1);
    return false;
  }

  return true;
}

static bool lua_http_call_progress(lua_State *L, const LuaHttpOptions &opts, size_t content_length, size_t body_length,
                                   std::string &error) {
  return lua_http_invoke_progress(L, opts.callback_ref, opts.userdata_ref, content_length, body_length, error);
}

// 执行某个 job 待投递的进度。必须在本脚本的 Lua 任务上调用，且不能持有 g_jobs_lock
// （回调里可能再次发起 http.request，那会去拿同一把锁）。
static void lua_http_flush_job_progress(lua_State *L, const std::shared_ptr<HttpJob> &job) {
  if (!job->progress_pending.exchange(false)) {
    return;
  }
  const int callback_ref = job->callback_ref.load();
  if (callback_ref == LUA_NOREF) {
    return;
  }

  std::string error;
  if (!lua_http_invoke_progress(L, callback_ref, job->userdata_ref.load(), job->progress_content.load(),
                                job->progress_body.load(), error)) {
    // 和阻塞路径不同：进度回调出错不中止传输，只记一次日志，避免每拍都刷屏。
    if (!job->progress_error_logged.exchange(true)) {
      ESP_LOGE(TAG, "progress callback error: %s", error.c_str());
    }
  }
}

// 把 owner 名下所有待投递的进度都执行掉。先在锁内快照，再在锁外调 Lua。
static void lua_http_flush_owner_progress(lua_State *L, const std::string &owner) {
  std::vector<std::shared_ptr<HttpJob>> pending;
  {
    xSemaphoreTake(g_jobs_lock, portMAX_DELAY);
    for (const auto &entry : g_jobs) {
      if (entry.second->owner == owner && entry.second->progress_pending.load()) {
        pending.push_back(entry.second);
      }
    }
    xSemaphoreGive(g_jobs_lock);
  }
  for (const auto &job : pending) {
    lua_http_flush_job_progress(L, job);
  }
}

static void lua_http_push_headers(lua_State *L, const std::vector<LuaHttpHeader> &headers) {
  lua_newtable(L);
  for (const auto &header : headers) {
    lua_pushlstring(L, header.name.data(), header.name.size());
    lua_pushlstring(L, header.value.data(), header.value.size());
    lua_settable(L, -3);
  }
}

static int lua_http_push_error(lua_State *L, int code) {
  lua_pushinteger(L, code);
  lua_pushnil(L);
  lua_pushnil(L);
  return 3;
}

// 进度回调节流器。首帧（拿到 content_length）和传输完成时必须放行，否则 UI 拿不到
// 总大小、也停不到 100%。
class LuaHttpProgressGate {
 public:
  bool allow(size_t content_length, size_t body_length) {
    const uint32_t now = esphome::millis();
    const bool complete = content_length > 0 && body_length >= content_length;
    if (this->called_ && !complete && now - this->last_ms_ < HTTP_PROGRESS_INTERVAL_MS) {
      return false;
    }
    this->called_ = true;
    this->last_ms_ = now;
    return true;
  }

 private:
  uint32_t last_ms_{0};
  bool called_{false};
};

// Pure C++ request core, used by both the blocking path (Lua task) and the async worker.
static void lua_http_perform(const HttpRequest &req, HttpResult &out, const std::function<bool()> &should_abort,
                             const std::function<bool(size_t, size_t)> &progress) {
  out.download = !req.dst.empty();
  out.code = -ESP_FAIL;
  out.ok = false;

  LuaHttpProgressGate progress_gate;
  auto report_progress = [&](size_t content_length, size_t body_length) {
    if (!progress || !progress_gate.allow(content_length, body_length)) {
      return true;
    }
    return progress(content_length, body_length);
  };

  esp_http_client_method_t method_idf = HTTP_METHOD_GET;
  if (!lua_http_parse_method(req.method, method_idf)) {
    out.code = -ESP_ERR_INVALID_ARG;
    return;
  }

  if (!esphome::network::is_connected()) {
    if (req.debug) {
      ESP_LOGW(TAG, "request skipped because network is disconnected");
    }
    out.code = -ESP_ERR_INVALID_STATE;
    return;
  }

  if (!req.adapter.empty()) {
    ESP_LOGW(TAG, "adapter option is not implemented yet, ignored: %s", req.adapter.c_str());
  }

  // 落盘下载整个传输期间都在写 SD 卡，声明"长占用"：usb_msc 会因此拒绝切进读卡器
  // 模式，而不是在写文件的中途把 FATFS 拆掉（那会崩在 FatFs 里）。拿不到说明卡已经
  // 交给电脑了 —— 写进去也没人看得见，直接失败。
  bool storage_held = false;
  if (out.download) {
    storage_held = esphome::lua_runtime::lua_storage_long_begin();
    if (!storage_held) {
      out.code = -ESP_ERR_INVALID_STATE;
      return;
    }
  }

  const bool secure = req.url.rfind("https://", 0) == 0;
  if (req.debug) {
    ESP_LOGI(TAG, "request %s %s (body=%u bytes, download=%s, ipv6=%s)", req.method.c_str(), req.url.c_str(),
             static_cast<unsigned>(req.body.size()), req.dst.empty() ? "no" : "yes", YESNO(req.ipv6));
  }

  LuaHttpEventData event_data{&out.headers, req.debug};
  esp_http_client_config_t config = {};
  config.url = req.url.c_str();
  config.method = method_idf;
  config.timeout_ms = req.timeout_forever ? std::numeric_limits<int>::max() : static_cast<int>(req.timeout_ms);
  config.disable_auto_redirect = true;
  config.max_redirection_count = HTTP_MAX_REDIRECTS;
  config.user_agent = "Lemonade Lua HTTP";
  config.auth_type = HTTP_AUTH_TYPE_NONE;
  config.buffer_size = HTTP_BUFFER_SIZE;
  config.buffer_size_tx = HTTP_BUFFER_SIZE;
  config.event_handler = lua_http_event_handler;
  config.user_data = &event_data;
  config.addr_type = req.ipv6 ? HTTP_ADDR_TYPE_INET6 : HTTP_ADDR_TYPE_UNSPEC;

  if (secure) {
    if (!req.ca_pem.empty()) {
      config.cert_pem = req.ca_pem.c_str();
      config.cert_len = req.ca_pem.size() + 1;
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    } else {
      config.crt_bundle_attach = esp_crt_bundle_attach;
#endif
    }

    if (!req.client_ca_pem.empty()) {
      config.client_cert_pem = req.client_ca_pem.c_str();
      config.client_cert_len = req.client_ca_pem.size() + 1;
    }
    if (!req.client_key_pem.empty()) {
      config.client_key_pem = req.client_key_pem.c_str();
      config.client_key_len = req.client_key_pem.size() + 1;
    }
    if (!req.client_password.empty()) {
      config.client_key_password = req.client_password.c_str();
      config.client_key_password_len = req.client_password.size();
    }
  }

  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    out.code = -ESP_ERR_NO_MEM;
    return;
  }

  int result_code = -ESP_FAIL;
  size_t content_length = 0;
  size_t total_body_len = 0;
  bool chunked = false;
  bool ok = false;
  std::string response_body;
  FILE *out_file = nullptr;
  uint8_t *io_buffer = nullptr;

  for (const auto &header : req.headers) {
    esp_http_client_set_header(client, header.name.c_str(), header.value.c_str());
  }

  do {
    if (should_abort()) {
      result_code = -ESP_ERR_INVALID_STATE;
      break;
    }

    esp_err_t err = esp_http_client_open(client, static_cast<int>(req.body.size()));
    if (err != ESP_OK) {
      result_code = -err;
      break;
    }

    if (!req.body.empty()) {
      int remaining = static_cast<int>(req.body.size());
      int offset = 0;
      while (remaining > 0) {
        if (should_abort()) {
          result_code = -ESP_ERR_INVALID_STATE;
          break;
        }
        int written = esp_http_client_write(client, req.body.data() + offset, remaining);
        if (written < 0) {
          result_code = written;
          break;
        }
        remaining -= written;
        offset += written;
      }
      if (remaining > 0) {
        break;
      }
    }

    content_length = static_cast<size_t>(esp_http_client_fetch_headers(client));
    chunked = esp_http_client_is_chunked_response(client);
    result_code = esp_http_client_get_status_code(client);

    int redirects_left = HTTP_MAX_REDIRECTS;
    while ((result_code == 301 || result_code == 302 || result_code == 303 || result_code == 307 || result_code == 308) &&
           redirects_left > 0) {
      if (req.debug) {
        ESP_LOGI(TAG, "redirect status=%d", result_code);
      }
      out.headers.clear();
      err = esp_http_client_set_redirection(client);
      if (err != ESP_OK) {
        result_code = -err;
        break;
      }
      err = esp_http_client_open(client, 0);
      if (err != ESP_OK) {
        result_code = -err;
        break;
      }
      content_length = static_cast<size_t>(esp_http_client_fetch_headers(client));
      chunked = esp_http_client_is_chunked_response(client);
      result_code = esp_http_client_get_status_code(client);
      redirects_left--;
    }

    if (result_code < 100) {
      break;
    }

    if (out.download) {
      // FILE* 而不是 std::ofstream：ofstream 会把 locale/codecvt 一整套 facet 链进固件
      // （约 130KB .text）。这里只写裸字节，用不上任何本地化，顺带能用 setvbuf 给足缓冲。
      out_file = fopen(req.dst.c_str(), "wb");
      if (out_file == nullptr) {
        result_code = -ESP_FAIL;
        break;
      }
      setvbuf(out_file, nullptr, _IOFBF, HTTP_IO_CHUNK_SIZE);
    } else if (content_length > 0 && content_length < (256 * 1024) &&
               heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT) > content_length + 64 * 1024) {
      // 预留失败会 throw bad_alloc，而本固件关了异常（new 失败直接 abort 重启），
      // 所以只在确认拿得到连续块时才预留；拿不到就不预留，让 append 按需增长。
      response_body.reserve(content_length);
    }

    if (!report_progress(content_length, total_body_len)) {
      result_code = -ESP_FAIL;
      break;
    }

    // 收体块从 PSRAM 借（≥256B 的分配在 SPIRAM_USE_MALLOC 下本来也多半落那边），
    // 失败再退回内部堆；循环退出后统一 free。
    io_buffer = static_cast<uint8_t *>(heap_caps_malloc(HTTP_IO_CHUNK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (io_buffer == nullptr) {
      io_buffer = static_cast<uint8_t *>(std::malloc(HTTP_IO_CHUNK_SIZE));
    }
    if (io_buffer == nullptr) {
      result_code = -ESP_ERR_NO_MEM;
      break;
    }

    uint32_t last_data_time = esphome::millis();
    while (true) {
      if (should_abort()) {
        result_code = -ESP_ERR_INVALID_STATE;
        break;
      }
      int read_len = esp_http_client_read(client, reinterpret_cast<char *>(io_buffer), HTTP_IO_CHUNK_SIZE);
      // 这里**不能**调 App.feed_wdt()：本函数跑在 HTTP worker（异步）或 Lua 任务（阻塞
      // 路径）上，两者都不是 WDT 订阅任务。esp_task_wdt_reset() 对它们无效（串口每秒
      // 一条 task not found），而 Application::feed_wdt_slow_() 仍会更新全局的
      // last_wdt_feed_，把主循环的喂狗限流窗口一起吃掉 —— 结果就是 UI 完全正常，
      // 主循环却 5 秒喂不到狗被杀。主循环自己会喂。

      if (read_len > 0) {
        total_body_len += static_cast<size_t>(read_len);
        last_data_time = esphome::millis();
        if (out.download) {
          if (fwrite(io_buffer, 1, static_cast<size_t>(read_len), out_file) != static_cast<size_t>(read_len)) {
            result_code = -ESP_FAIL;
            break;
          }
        } else {
          // std::string 扩容是约 2 倍的连续分配，失败同样会 abort 整机（-fno-exceptions）。
          // 内存不够时让这次请求失败，把错误码交回 Lua，而不是把设备重启掉。
          const size_t projected = response_body.size() + static_cast<size_t>(read_len);
          // 内存型响应的硬上限。dispatch 时还要 lua_pushlstring 再复制一份，峰值是 2 倍，
          // 所以这里不能给太大：0.5MB 已经够 roadmap（255KB）这类 JSON，再大就该走 dst 落盘。
          constexpr size_t kMaxInMemoryBody = 512 * 1024;
          if (projected > kMaxInMemoryBody ||
              heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT) < projected * 2 + 64 * 1024) {
            ESP_LOGW(TAG, "响应体过大或连续内存不足（已收 %u，本块 %d），中止请求", (unsigned) response_body.size(),
                     read_len);
            result_code = -ESP_ERR_NO_MEM;
            break;
          }
          response_body.append(reinterpret_cast<const char *>(io_buffer), read_len);
        }

        if (!report_progress(content_length, total_body_len)) {
          result_code = -ESP_FAIL;
          break;
        }
        continue;
      }

      if (read_len < 0) {
        result_code = read_len;
        break;
      }

      if (lua_http_is_complete(result_code, chunked, content_length, total_body_len, client)) {
        ok = true;
        break;
      }

      if (!req.timeout_forever && esphome::millis() - last_data_time >= req.timeout_ms) {
        result_code = -ESP_ERR_TIMEOUT;
        break;
      }

      vTaskDelay(pdMS_TO_TICKS(1));
    }
  } while (false);

  std::free(io_buffer);

  // 收尾补一拍进度：短下载（不到一个节流窗口）和 chunked（content_length 未知）否则
  // 可能永远看不到 100%。重复上报同样的数值对调用方无副作用。
  if (ok && progress) {
    progress(content_length, total_body_len);
  }

  if (out_file != nullptr) {
    // fclose 会把 setvbuf 的缓冲区刷出去；失败也算这次下载失败（数据没落全）。
    if (fclose(out_file) != 0) {
      ok = false;
      result_code = -ESP_FAIL;
    }
    out_file = nullptr;
  }
  esp_http_client_close(client);
  esp_http_client_cleanup(client);

  out.code = result_code;
  out.ok = ok;
  out.body = std::move(response_body);
  out.body_len = total_body_len;

  if (req.debug) {
    if (ok) {
      ESP_LOGI(TAG, "request finished: code=%d, body=%u bytes, chunked=%s", result_code,
               static_cast<unsigned>(total_body_len), YESNO(chunked));
    } else {
      ESP_LOGW(TAG, "request failed: code=%d", result_code);
    }
  }
  if (storage_held) esphome::lua_runtime::lua_storage_long_end();
}

static int lua_http_yield_cont(lua_State *L, int status, lua_KContext ctx) {
  (void) status;
  (void) ctx;
  // The resume arguments are on the stack; they become the return values of http.request.
  return lua_gettop(L);
}

static void lua_http_worker(void *arg);

// Creates one more worker if the pool is not full yet. Caller holds g_jobs_lock.
static bool ensure_worker_locked() {
  if (g_worker_count >= HTTP_WORKER_POOL_MAX) return true;
  BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(lua_http_worker, "lua_http", HTTP_WORKER_STACK, nullptr, 1, nullptr, 0,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (ok != pdPASS) {
    ok = xTaskCreatePinnedToCore(lua_http_worker, "lua_http", HTTP_WORKER_STACK, nullptr, 1, nullptr, 0);
  }
  if (ok != pdPASS) {
    ESP_LOGE(TAG, "Failed to create HTTP worker task (pool size %d)", g_worker_count);
    return false;
  }
  g_worker_count++;
  return true;
}

// Starts a request on the worker pool. Returns 0 when the job was queued (the caller must
// then yield with lua_http_yield_cont), or 3 with an error result already pushed. Takes
// ownership of the two registry refs: on success they belong to the job, on failure they
// are released here so the caller never has to unref them.
static int lua_http_start_async(lua_State *L, HttpRequest &req, int callback_ref, int userdata_ref) {
  auto fail = [&](int code) {
    if (callback_ref != LUA_NOREF) {
      luaL_unref(L, LUA_REGISTRYINDEX, callback_ref);
      callback_ref = LUA_NOREF;
    }
    if (userdata_ref != LUA_NOREF) {
      luaL_unref(L, LUA_REGISTRYINDEX, userdata_ref);
      userdata_ref = LUA_NOREF;
    }
    return lua_http_push_error(L, code);
  };

  const std::string owner = esphome::lua_runtime::lua_runtime_script_path(L);
  if (owner.empty()) {
    return fail(-ESP_ERR_INVALID_STATE);
  }

  ensure_jobs_lock();
  if (g_jobs_lock == nullptr) {
    return fail(-ESP_ERR_NO_MEM);
  }
  auto job = std::make_shared<HttpJob>();
  job->owner = owner;
  job->req = std::move(req);
  job->callback_ref.store(callback_ref);
  job->userdata_ref.store(userdata_ref);
  lua_pushthread(L);
  job->co_ref = luaL_ref(L, LUA_REGISTRYINDEX);

  {
    xSemaphoreTake(g_jobs_lock, portMAX_DELAY);
    if (g_queue == nullptr) {
      g_queue = xQueueCreate(HTTP_QUEUE_LEN, sizeof(std::shared_ptr<HttpJob> *));
    }
    if (g_queue == nullptr) {
      xSemaphoreGive(g_jobs_lock);
      luaL_unref(L, LUA_REGISTRYINDEX, job->co_ref);
      return fail(-ESP_ERR_NO_MEM);
    }

    // Per-script limit (it used to count every script's jobs together, so one app could eat
    // another app's quota).
    size_t inflight = 0;
    for (const auto &entry : g_jobs) {
      if (entry.second->owner == owner && !entry.second->done) inflight++;
    }
    if (inflight >= HTTP_MAX_INFLIGHT) {
      xSemaphoreGive(g_jobs_lock);
      luaL_unref(L, LUA_REGISTRYINDEX, job->co_ref);
      return fail(-ESP_ERR_NO_MEM);
    }

    if (!ensure_worker_locked()) {
      xSemaphoreGive(g_jobs_lock);
      luaL_unref(L, LUA_REGISTRYINDEX, job->co_ref);
      return fail(-ESP_ERR_NO_MEM);
    }

    job->id = g_next_job_id++;
    g_jobs[job->id] = job;

    auto *holder = new std::shared_ptr<HttpJob>(job);
    if (xQueueSend(g_queue, &holder, 0) != pdTRUE) {
      delete holder;
      g_jobs.erase(job->id);
      xSemaphoreGive(g_jobs_lock);
      luaL_unref(L, LUA_REGISTRYINDEX, job->co_ref);
      return fail(-ESP_ERR_NO_MEM);
    }
    xSemaphoreGive(g_jobs_lock);
  }

  return 0;
}

static int lua_http_request(lua_State *L) {
  HttpRequest req;
  LuaHttpOptions opts;
  std::string parse_error;

  if (!lua_http_parse_request(L, req, opts, parse_error)) {
    lua_http_cleanup_refs(L, opts);
    return luaL_error(L, "%s", parse_error.c_str());
  }

  // 协程里一律走 worker：请求在 worker 上跑，完成时由 MSG_HTTP 唤醒协程；进度回调
  // 也以消息形式回到 app 任务执行（见 lua_http_dispatch），所以 dst + callback +
  // 异步可以同时用，不再退化成阻塞实现。
  //
  // 只有不可 yield 的调用点（main.lua 顶层、LVGL 事件回调）才会走下面的阻塞路径。
  if (lua_isyieldable(L)) {
    int started = lua_http_start_async(L, req, opts.callback_ref, opts.userdata_ref);
    if (started == 0) {
      // 两个 registry 引用已经移交 job，由 dispatch/cancel_owner 负责释放。
      opts.callback_ref = LUA_NOREF;
      opts.userdata_ref = LUA_NOREF;
      lua_settop(L, 0);
      return lua_yieldk(L, 0, 0, lua_http_yield_cont);
    }
    // 启动失败时 start_async 已经把引用释放掉了，这里不能再 cleanup。
    return started;
  }

  HttpResult result;
  // Never raise from inside esp_http_client: the client has to be closed and this frame's
  // destructors have to run first, otherwise every aborted transfer leaks the socket, the
  // TLS context and every std::string in this frame.
  auto should_abort = [L]() { return esphome::lua_runtime::lua_stop_pending(L); };
  auto progress = [L, &opts](size_t content_length, size_t body_length) {
    std::string callback_error;
    bool ok = lua_http_call_progress(L, opts, content_length, body_length, callback_error);
    if (!ok) {
      ESP_LOGE(TAG, "callback error: %s", callback_error.c_str());
    }
    return ok;
  };

  lua_http_perform(req, result, should_abort, progress);
  lua_http_cleanup_refs(L, opts);

  // Everything is closed and freed by now, so unwinding is safe. This is what actually stops
  // a script that was blocked in a synchronous request (per-app stop, abort_all, OTA).
  esphome::lua_runtime::lua_abort_if_stopped(L);

  if (!result.ok) {
    return lua_http_push_error(L, result.code);
  }

  lua_pushinteger(L, result.code);
  lua_http_push_headers(L, result.headers);
  if (result.download) {
    lua_pushinteger(L, static_cast<lua_Integer>(result.body_len));
  } else {
    lua_pushlstring(L, result.body.data(), result.body.size());
  }
  return 3;
}

// Persistent worker: pulls one job at a time and never exits, so a burst of requests does
// not pay for task creation per request.
static void lua_http_worker(void *arg) {
  (void) arg;
  while (true) {
    std::shared_ptr<HttpJob> *holder = nullptr;
    if (xQueueReceive(g_queue, &holder, portMAX_DELAY) != pdTRUE) continue;
    if (holder == nullptr) continue;
    std::shared_ptr<HttpJob> job = *holder;
    delete holder;
    if (!job) continue;

    HttpResult result;
    auto should_abort = [&job]() { return job->cancelled.load(std::memory_order_acquire); };
    // 进度只写数值并发 MSG_HTTP，真正调 Lua 在 app 任务上（lua_http_dispatch）。节流在
    // lua_http_perform 里做，这里每次被调用都是已经允许上报的一拍。
    auto report_progress = [&job](size_t content_length, size_t body_length) {
      if (job->callback_ref.load() == LUA_NOREF) {
        return true;
      }
      job->progress_content.store(content_length);
      job->progress_body.store(body_length);
      // 队列里已经有一条待投递的进度就不再发：app 队列只有 16 格，每秒 10 条的进度
      // 通知会把别的消息挤掉。dispatch 取走（exchange 成 false）后下一拍才会再发。
      if (!job->progress_pending.exchange(true)) {
        esphome::lua_runtime::lua_http_notify(job->owner);
      }
      return true;
    };
    lua_http_perform(job->req, result, should_abort, report_progress);
    job->result = std::move(result);

    {
      if (g_jobs_lock != nullptr) {
        xSemaphoreTake(g_jobs_lock, portMAX_DELAY);
        job->done = true;
        xSemaphoreGive(g_jobs_lock);
      }
    }

    esphome::lua_runtime::lua_http_notify(job->owner);
  }
}

// 中止本脚本所有在途请求（下载大文件时用户点「取消」用）。
// 只取消 HTTP job、不中止脚本：工作线程在下一个分片检查点看到 cancelled 就收尾。
static int lua_http_cancel(lua_State *L) {
    esphome::lua_runtime::lua_http_cancel_owner(
        L, esphome::lua_runtime::lua_runtime_script_path(L));
    lua_pushboolean(L, 1);
    return 1;
}

static const luaL_Reg HTTP_FUNCS[] = {
    {"request", lua_http_request},
    {"request_async", lua_http_request},
    {"cancel", lua_http_cancel},
    {nullptr, nullptr},
};

}  // namespace

namespace esphome {
namespace lua_runtime {

// Called from the Lua task (rtos.receive). 投递该脚本的进度回调，并恢复已经完成的请求
// 所挂起的协程（收到 code, headers, body）。
void lua_http_dispatch(lua_State *L, const std::string &owner) {
  if (g_jobs_lock == nullptr) return;

  // 进度消息和完成消息共用 MSG_HTTP，所以每进来一次都先把进度清掉；这样完成之前的
  // 最后一拍（100%）不会丢。
  lua_http_flush_owner_progress(L, owner);

  while (true) {
    std::shared_ptr<HttpJob> job;
    {
      xSemaphoreTake(g_jobs_lock, portMAX_DELAY);
      for (auto it = g_jobs.begin(); it != g_jobs.end(); ++it) {
        if (it->second->owner == owner && it->second->done && !it->second->dispatched) {
          job = it->second;
          job->dispatched = true;
          g_jobs.erase(it);
          break;
        }
      }
      xSemaphoreGive(g_jobs_lock);
    }
    if (!job) return;

    // 已完成但还没送到 Lua 的最后一拍进度。
    lua_http_flush_job_progress(L, job);

    if (job->co_ref == LUA_NOREF) {
      lua_http_release_job_refs(L, *job);
      continue;
    }

    lua_rawgeti(L, LUA_REGISTRYINDEX, job->co_ref);
    lua_State *co = lua_tothread(L, -1);
    lua_pop(L, 1);
    if (co == nullptr) {
      luaL_unref(L, LUA_REGISTRYINDEX, job->co_ref);
      lua_http_release_job_refs(L, *job);
      continue;
    }

    if (!job->result.ok) {
      lua_pushinteger(co, job->result.code);
      lua_pushnil(co);
      lua_pushnil(co);
    } else {
      lua_pushinteger(co, job->result.code);
      lua_http_push_headers(co, job->result.headers);
      if (job->result.download) {
        lua_pushinteger(co, static_cast<lua_Integer>(job->result.body_len));
      } else {
        lua_pushlstring(co, job->result.body.data(), job->result.body.size());
      }
    }

    int nres = 0;
    int status = lua_resume(co, L, 3, &nres);
    if (status == LUA_OK) {
      lua_settop(co, 0);
    } else if (status != LUA_YIELD) {
      const char *err = lua_tostring(co, -1);
      ESP_LOGE(TAG, "async HTTP coroutine error: %s", err != nullptr ? err : "(unknown)");
      lua_settop(co, 0);
    }
    // On LUA_YIELD the coroutine is kept alive either by the new HTTP job it parked on or
    // by sys.wait/sys.waitUntil's own reference; on completion/error it is dead.
    luaL_unref(L, LUA_REGISTRYINDEX, job->co_ref);
    lua_http_release_job_refs(L, *job);
  }
}

// Called before lua_close: drop every in-flight/completed request of a script and release
// its coroutine refs. Workers keep their own shared_ptr and abort at their next check.
void lua_http_cancel_owner(lua_State *L, const std::string &owner) {
  if (g_jobs_lock == nullptr) return;

  xSemaphoreTake(g_jobs_lock, portMAX_DELAY);
  for (auto it = g_jobs.begin(); it != g_jobs.end();) {
    if (it->second->owner == owner) {
      it->second->cancelled.store(true, std::memory_order_release);
      if (it->second->co_ref != LUA_NOREF) {
        luaL_unref(L, LUA_REGISTRYINDEX, it->second->co_ref);
        it->second->co_ref = LUA_NOREF;
      }
      // 进度回调的引用也要一起放掉，否则脚本关掉后 registry 里留悬引用。
      lua_http_release_job_refs(L, *it->second);
      it = g_jobs.erase(it);
    } else {
      ++it;
    }
  }
  xSemaphoreGive(g_jobs_lock);
}

}  // namespace lua_runtime
}  // namespace esphome

extern "C" int luaopen_http(lua_State *L) {
  luaL_newlib(L, HTTP_FUNCS);
  return 1;
}

#endif  // LUA_RUNTIME_STUB
