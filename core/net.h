#pragma once

#if !defined(__ANDROID__)
#error "Ultron network module targets Android only."
#endif

#include "api.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace net {

using RequestId = uint64_t; // 0 = invalid / failed to start
using Headers   = std::vector<std::pair<std::string, std::string>>;

inline constexpr const char* kServiceName = "net";

struct Response {
    int status = -1;       // HTTP status (e.g. 200, 404), or -1 on network/local error
    std::string body;      // Buffered response (or error body on HTTP >= 400); empty on file/stream success
    Headers headers;
    std::string error;     // Non-empty on failure or "cancelled"
    bool cancelled = false;

    bool ok() const noexcept {
        return !cancelled && error.empty() && status >= 200 && status < 300;
    }

    // Case-insensitive lookup for the first matching response header.
    std::string header(std::string_view name) const;
};

using ChunkFn    = std::function<void(std::string_view chunk)>;
using ProgressFn = std::function<void(int64_t transferred, int64_t total, bool is_upload)>;
using CompleteFn = std::function<void(Response response)>;

struct Request {
    std::string method = "GET";
    std::string url;
    Headers headers;

    // Request payload (UTF-8 text, JSON, or raw binary bytes). Ignored when upload_file is set.
    std::string body;

    // Optional file paths for OOM-safe disk-to-network streaming.
    std::string upload_file;
    std::string download_file;

    // Auto-enabled when on_chunk is provided and download_file is empty.
    bool stream = false;

    int connect_timeout_ms = 15000;
    int read_timeout_ms    = 30000;            // 0 = no read timeout (useful for long SSE streams)
    int max_response_bytes = 32 * 1024 * 1024; // Applies to buffered responses only (capped at 64 MiB)
};

struct Callbacks {
    ChunkFn on_chunk;       // Called on main thread for each streaming chunk
    ProgressFn on_progress; // Called on main thread during file upload/download
    CompleteFn on_complete; // Called once on main thread unless cancelled or app shuts down
};

// Thread Contract:
// - Call all methods from the runtime main thread (same as api.h UI/module callbacks).
// - All callbacks execute on the main thread via api::post() in exact arrival order.
// - If send() returns 0, the request did not start and no callback will run.
class Service final {
public:
    Service() = default;
    ~Service() = default;

    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    bool isOnline() const;

    RequestId send(const Request& req, Callbacks cb);
    void cancel(RequestId id);
    void cancelAll();

    // Convenience helpers
    RequestId get(
        const std::string& url,
        CompleteFn on_complete,
        Headers headers = {});

    RequestId postJson(
        const std::string& url,
        const std::string& json_body,
        CompleteFn on_complete,
        Headers headers = {});

    RequestId download(
        const std::string& url,
        const std::string& file_path,
        CompleteFn on_complete,
        ProgressFn on_progress = nullptr,
        Headers headers = {});

    RequestId upload(
        const std::string& url,
        const std::string& file_path,
        CompleteFn on_complete,
        ProgressFn on_progress = nullptr,
        Headers headers = {},
        const std::string& method = "POST");
};

// Returns nullptr if the network module is not initialized.
inline Service* get() {
    return api::get<Service>(kServiceName);
}

} // namespace net
