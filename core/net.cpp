#include "net.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_system.h>

#include <jni.h>

#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace {

constexpr const char* kJavaClassName   = "com.shahbazglitch.ultron.UltronNet";
constexpr int kDefaultConnectTimeoutMs = 15000;
constexpr int kDefaultReadTimeoutMs    = 30000;
constexpr int kDefaultMaxResponseBytes = 32 * 1024 * 1024;
constexpr int kHardMaxResponseBytes    = 64 * 1024 * 1024;

// -----------------------------------------------------------------------------
// String & Header Helpers
// -----------------------------------------------------------------------------

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) {
            return false;
        }
    }
    return true;
}

std::string_view TrimAscii(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

net::Headers ParseHeaders(std::string_view raw) {
    net::Headers out;
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t nl = raw.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
            ? raw.substr(pos)
            : raw.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? raw.size() : (nl + 1);

        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            continue;
        }
        const std::string_view key = TrimAscii(line.substr(0, colon));
        if (key.empty()) {
            continue;
        }
        const std::string_view val = TrimAscii(line.substr(colon + 1));
        out.emplace_back(std::string(key), std::string(val));
    }
    return out;
}

bool HasHeader(const net::Headers& headers, std::string_view name) noexcept {
    for (const auto& [k, _] : headers) {
        if (EqualsIgnoreCase(k, name)) {
            return true;
        }
    }
    return false;
}

// -----------------------------------------------------------------------------
// JNI Utilities & Cached References (Main-Thread Owned)
// -----------------------------------------------------------------------------

template <typename T>
struct LocalRef {
    JNIEnv* env = nullptr;
    T ref = nullptr;

    LocalRef() = default;
    LocalRef(JNIEnv* e, T r) noexcept : env(e), ref(r) {}

    ~LocalRef() { reset(); }

    LocalRef(const LocalRef&) = delete;
    LocalRef& operator=(const LocalRef&) = delete;

    void reset(T next = nullptr) noexcept {
        if (env != nullptr && ref != nullptr) {
            env->DeleteLocalRef(ref);
        }
        ref = next;
    }

    explicit operator bool() const noexcept { return ref != nullptr; }
    T get() const noexcept { return ref; }
};

bool ClearJniException(JNIEnv* env, const char* context) {
    if (env == nullptr || !env->ExceptionCheck()) {
        return false;
    }
    env->ExceptionClear();
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Net: JNI exception in %s.", context);
    return true;
}

std::string JStringToString(JNIEnv* env, jstring jstr) {
    if (env == nullptr || jstr == nullptr) {
        return {};
    }
    const char* chars = env->GetStringUTFChars(jstr, nullptr);
    if (chars == nullptr) {
        ClearJniException(env, "GetStringUTFChars");
        return {};
    }
    const jsize len = env->GetStringUTFLength(jstr);
    std::string out = (len > 0) ? std::string(chars, static_cast<size_t>(len)) : std::string();
    env->ReleaseStringUTFChars(jstr, chars);
    return out;
}

std::string JByteArrayToString(JNIEnv* env, jbyteArray arr, jsize max_len = -1) {
    if (env == nullptr || arr == nullptr) {
        return {};
    }
    const jsize total = env->GetArrayLength(arr);
    if (total <= 0) {
        return {};
    }
    const jsize copy_len = (max_len >= 0 && max_len < total) ? max_len : total;
    if (copy_len <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(copy_len), '\0');
    env->GetByteArrayRegion(arr, 0, copy_len, reinterpret_cast<jbyte*>(out.data()));
    if (ClearJniException(env, "GetByteArrayRegion")) {
        return {};
    }
    return out;
}

jclass g_net_cls             = nullptr;
jmethodID g_mid_is_available = nullptr;
jmethodID g_mid_request      = nullptr;
jmethodID g_mid_cancel       = nullptr;
jmethodID g_mid_cancel_all   = nullptr;
bool g_jni_ready             = false;

void ShutdownJni() {
    g_jni_ready = false;
    g_mid_is_available = nullptr;
    g_mid_request = nullptr;
    g_mid_cancel = nullptr;
    g_mid_cancel_all = nullptr;

    if (g_net_cls != nullptr) {
        if (auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())) {
            env->DeleteGlobalRef(g_net_cls);
        }
        g_net_cls = nullptr;
    }
}

bool InitJni() {
    if (g_jni_ready) {
        return true;
    }

    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    LocalRef<jobject> activity(env, static_cast<jobject>(SDL_GetAndroidActivity()));
    if (env == nullptr || !activity) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Net: Android JNIEnv/Activity unavailable.");
        return false;
    }

    // Load via Activity's ClassLoader so resolution works reliably on SDL's worker thread.
    LocalRef<jclass> act_cls(env, env->GetObjectClass(activity.get()));
    jmethodID get_cl = act_cls
        ? env->GetMethodID(act_cls.get(), "getClassLoader", "()Ljava/lang/ClassLoader;")
        : nullptr;
    if (ClearJniException(env, "GetMethodID(getClassLoader)") || get_cl == nullptr) {
        return false;
    }

    LocalRef<jobject> class_loader(env, env->CallObjectMethod(activity.get(), get_cl));
    if (ClearJniException(env, "getClassLoader") || !class_loader) {
        return false;
    }

    LocalRef<jclass> cl_cls(env, env->FindClass("java/lang/ClassLoader"));
    if (ClearJniException(env, "FindClass(ClassLoader)") || !cl_cls) {
        return false;
    }

    jmethodID load_cls = env->GetMethodID(
        cl_cls.get(), "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    if (ClearJniException(env, "GetMethodID(loadClass)") || load_cls == nullptr) {
        return false;
    }

    LocalRef<jstring> j_name(env, env->NewStringUTF(kJavaClassName));
    if (ClearJniException(env, "NewStringUTF(UltronNet)") || !j_name) {
        return false;
    }

    LocalRef<jobject> loaded(env, env->CallObjectMethod(class_loader.get(), load_cls, j_name.get()));
    if (ClearJniException(env, "loadClass(UltronNet)") || !loaded) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Net: failed to load %s.", kJavaClassName);
        return false;
    }

    auto local_cls = static_cast<jclass>(loaded.get());
    g_net_cls = static_cast<jclass>(env->NewGlobalRef(local_cls));
    if (ClearJniException(env, "NewGlobalRef(UltronNet)") || g_net_cls == nullptr) {
        ShutdownJni();
        return false;
    }

    auto lookup_static = [env](const char* name, const char* sig) -> jmethodID {
        jmethodID mid = env->GetStaticMethodID(g_net_cls, name, sig);
        if (ClearJniException(env, name) || mid == nullptr) {
            return nullptr;
        }
        return mid;
    };

    g_mid_is_available = lookup_static(
        "isNetworkAvailable", "(Landroid/content/Context;)Z");
    if (g_mid_is_available == nullptr) {
        ShutdownJni();
        return false;
    }

    g_mid_request = lookup_static(
        "request",
        "(JLjava/lang/String;Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;"
        "[BLjava/lang/String;Ljava/lang/String;ZIII)V");
    if (g_mid_request == nullptr) {
        ShutdownJni();
        return false;
    }

    g_mid_cancel = lookup_static("cancel", "(J)V");
    if (g_mid_cancel == nullptr) {
        ShutdownJni();
        return false;
    }

    g_mid_cancel_all = lookup_static("cancelAll", "()V");
    if (g_mid_cancel_all == nullptr) {
        ShutdownJni();
        return false;
    }

    g_jni_ready = true;
    return true;
}

// -----------------------------------------------------------------------------
// Active Request Tracking (Function-Local Statics Prevent Teardown Order Bugs)
// -----------------------------------------------------------------------------

struct RequestSlot {
    std::atomic_bool cancelled{false};
    net::Callbacks cb; // Read/written strictly on the main thread
};

std::mutex& RequestsMutex() {
    static std::mutex m;
    return m;
}

std::unordered_map<net::RequestId, std::shared_ptr<RequestSlot>>& Requests() {
    static std::unordered_map<net::RequestId, std::shared_ptr<RequestSlot>> map;
    return map;
}

// Monotonic across Android Activity re-entries to prevent stale ID collisions.
std::atomic<net::RequestId> g_next_request_id{1};

std::shared_ptr<RequestSlot> FindRequest(net::RequestId id) {
    if (id == 0) {
        return nullptr;
    }
    std::lock_guard lock(RequestsMutex());
    const auto it = Requests().find(id);
    return (it != Requests().end()) ? it->second : nullptr;
}

std::shared_ptr<RequestSlot> TakeRequest(net::RequestId id) {
    if (id == 0) {
        return nullptr;
    }
    std::lock_guard lock(RequestsMutex());
    const auto it = Requests().find(id);
    if (it == Requests().end()) {
        return nullptr;
    }
    auto slot = std::move(it->second);
    Requests().erase(it);
    return slot;
}

// -----------------------------------------------------------------------------
// Plug-in Module (Initializes Before UI/Actions, Shuts Down After Them)
// -----------------------------------------------------------------------------

class NetModule final : public api::Module {
public:
    const char* name() const override { return "net"; }

    void onInit() override {
        if (!InitJni()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Net: service disabled (JNI init failed).");
            return;
        }
        api::provide(net::kServiceName, &m_service);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Net: service ready.");
    }

    void onShutdown() override {
        api::removeService(net::kServiceName);
        m_service.cancelAll();
        ShutdownJni();
    }

private:
    net::Service m_service;
};

} // namespace

// -----------------------------------------------------------------------------
// JNI Callbacks (Invoked From UltronNet Background Threads)
// -----------------------------------------------------------------------------

extern "C" JNIEXPORT void JNICALL
Java_com_shahbazglitch_ultron_UltronNet_nativeOnChunk(
    JNIEnv* env, jclass, jlong request_id, jbyteArray data, jint length) {
    if (request_id <= 0 || data == nullptr || length <= 0) {
        return;
    }

    auto slot = FindRequest(static_cast<net::RequestId>(request_id));
    if (!slot || slot->cancelled.load(std::memory_order_acquire)) {
        return;
    }

    // Copy immediately: UltronNet reuses the byte[] buffer once this function returns.
    std::string chunk = JByteArrayToString(env, data, static_cast<jsize>(length));
    if (chunk.empty()) {
        return;
    }

    const bool posted = api::post([slot = std::move(slot), chunk = std::move(chunk)]() {
        if (slot->cancelled.load(std::memory_order_acquire)) {
            return;
        }
        if (slot->cb.on_chunk) {
            slot->cb.on_chunk(chunk);
        }
    });

    if (!posted) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Net: dropped chunk for request %lld (main-thread queue unavailable).",
                    static_cast<long long>(request_id));
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_shahbazglitch_ultron_UltronNet_nativeOnProgress(
    JNIEnv*, jclass, jlong request_id, jlong transferred, jlong total, jboolean is_upload) {
    if (request_id <= 0) {
        return;
    }

    auto slot = FindRequest(static_cast<net::RequestId>(request_id));
    if (!slot || slot->cancelled.load(std::memory_order_acquire)) {
        return;
    }

    const int64_t done = static_cast<int64_t>(transferred);
    const int64_t expected = static_cast<int64_t>(total);
    const bool upload = (is_upload == JNI_TRUE);

    (void)api::post([slot = std::move(slot), done, expected, upload]() {
        if (slot->cancelled.load(std::memory_order_acquire)) {
            return;
        }
        if (slot->cb.on_progress) {
            slot->cb.on_progress(done, expected, upload);
        }
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_shahbazglitch_ultron_UltronNet_nativeOnComplete(
    JNIEnv* env, jclass, jlong request_id, jint status_code,
    jbyteArray body, jstring response_headers, jstring error) {
    if (request_id <= 0) {
        return;
    }

    const auto id = static_cast<net::RequestId>(request_id);
    // Keep entry in Requests() until the main-thread callback runs so a concurrent
    // cancel() on the main thread can still mark it cancelled before dispatch.
    auto slot = FindRequest(id);
    if (!slot || slot->cancelled.load(std::memory_order_acquire)) {
        return;
    }

    net::Response res{};
    res.status = static_cast<int>(status_code);
    res.body = JByteArrayToString(env, body);
    res.headers = ParseHeaders(JStringToString(env, response_headers));
    res.error = JStringToString(env, error);
    res.cancelled = (res.status == -1 && res.error == "cancelled");

    const bool posted = api::post([id, slot = std::move(slot), res = std::move(res)]() mutable {
        (void)TakeRequest(id);
        if (slot->cancelled.load(std::memory_order_acquire)) {
            return;
        }
        slot->cancelled.store(true, std::memory_order_release);
        net::CompleteFn fn = std::move(slot->cb.on_complete);
        slot->cb = {};
        if (fn) {
            fn(std::move(res));
        }
    });

    if (!posted) {
        if (auto dropped = TakeRequest(id)) {
            dropped->cancelled.store(true, std::memory_order_release);
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Net: dropped completion for request %lld (main-thread queue unavailable).",
                    static_cast<long long>(request_id));
    }
}

// -----------------------------------------------------------------------------
// net::Response & net::Service Implementation
// -----------------------------------------------------------------------------

namespace net {

std::string Response::header(std::string_view name) const {
    for (const auto& [k, v] : headers) {
        if (EqualsIgnoreCase(k, name)) {
            return v;
        }
    }
    return {};
}

bool Service::isOnline() const {
    if (!g_jni_ready) {
        return false;
    }
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    LocalRef<jobject> activity(env, static_cast<jobject>(SDL_GetAndroidActivity()));
    if (env == nullptr || !activity) {
        return false;
    }
    const jboolean online = env->CallStaticBooleanMethod(
        g_net_cls, g_mid_is_available, activity.get());
    if (ClearJniException(env, "isNetworkAvailable")) {
        return false;
    }
    return online == JNI_TRUE;
}

RequestId Service::send(const Request& req, Callbacks cb) {
    if (!g_jni_ready || req.url.empty()) {
        if (req.url.empty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Net: send() called with empty URL.");
        }
        return 0;
    }

    const bool use_upload_file = !req.upload_file.empty();
    if (!use_upload_file && req.body.size() > static_cast<size_t>(std::numeric_limits<jsize>::max())) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Net: request body too large; use upload_file instead.");
        return 0;
    }
    if (req.headers.size() > static_cast<size_t>(std::numeric_limits<jsize>::max())) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Net: too many request headers.");
        return 0;
    }

    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    if (env == nullptr) {
        return 0;
    }

    const char* method = req.method.empty() ? "GET" : req.method.c_str();
    LocalRef<jstring> j_method(env, env->NewStringUTF(method));
    if (ClearJniException(env, "NewStringUTF(method)") || !j_method) {
        return 0;
    }
    LocalRef<jstring> j_url(env, env->NewStringUTF(req.url.c_str()));
    if (ClearJniException(env, "NewStringUTF(url)") || !j_url) {
        return 0;
    }

    LocalRef<jobjectArray> j_keys(env, nullptr);
    LocalRef<jobjectArray> j_vals(env, nullptr);
    if (!req.headers.empty()) {
        LocalRef<jclass> str_cls(env, env->FindClass("java/lang/String"));
        if (ClearJniException(env, "FindClass(String)") || !str_cls) {
            return 0;
        }
        const auto count = static_cast<jsize>(req.headers.size());
        j_keys.reset(env->NewObjectArray(count, str_cls.get(), nullptr));
        if (ClearJniException(env, "NewObjectArray(keys)") || !j_keys) {
            return 0;
        }
        j_vals.reset(env->NewObjectArray(count, str_cls.get(), nullptr));
        if (ClearJniException(env, "NewObjectArray(vals)") || !j_vals) {
            return 0;
        }
        for (jsize i = 0; i < count; ++i) {
            const auto& [k, v] = req.headers[static_cast<size_t>(i)];
            LocalRef<jstring> jk(env, env->NewStringUTF(k.c_str()));
            if (ClearJniException(env, "NewStringUTF(headerKey)") || !jk) {
                return 0;
            }
            LocalRef<jstring> jv(env, env->NewStringUTF(v.c_str()));
            if (ClearJniException(env, "NewStringUTF(headerVal)") || !jv) {
                return 0;
            }
            env->SetObjectArrayElement(j_keys.get(), i, jk.get());
            env->SetObjectArrayElement(j_vals.get(), i, jv.get());
        }
    }

    LocalRef<jbyteArray> j_body(env, nullptr);
    if (!use_upload_file && !req.body.empty()) {
        const auto len = static_cast<jsize>(req.body.size());
        j_body.reset(env->NewByteArray(len));
        if (ClearJniException(env, "NewByteArray(body)") || !j_body) {
            return 0;
        }
        env->SetByteArrayRegion(j_body.get(), 0, len, reinterpret_cast<const jbyte*>(req.body.data()));
        if (ClearJniException(env, "SetByteArrayRegion(body)")) {
            return 0;
        }
    }

    LocalRef<jstring> j_upload(env, nullptr);
    if (use_upload_file) {
        j_upload.reset(env->NewStringUTF(req.upload_file.c_str()));
        if (ClearJniException(env, "NewStringUTF(upload_file)") || !j_upload) {
            return 0;
        }
    }

    LocalRef<jstring> j_download(env, nullptr);
    if (!req.download_file.empty()) {
        j_download.reset(env->NewStringUTF(req.download_file.c_str()));
        if (ClearJniException(env, "NewStringUTF(download_file)") || !j_download) {
            return 0;
        }
    }

    const int connect_timeout_ms = (req.connect_timeout_ms > 0)
        ? req.connect_timeout_ms
        : kDefaultConnectTimeoutMs;
    const int read_timeout_ms = (req.read_timeout_ms >= 0)
        ? req.read_timeout_ms
        : kDefaultReadTimeoutMs;
    const int max_response_bytes = (req.max_response_bytes > 0)
        ? (req.max_response_bytes < kHardMaxResponseBytes
               ? req.max_response_bytes
               : kHardMaxResponseBytes)
        : kDefaultMaxResponseBytes;

    const jboolean stream_chunks =
        (req.download_file.empty() && (req.stream || static_cast<bool>(cb.on_chunk)))
            ? JNI_TRUE
            : JNI_FALSE;

    const RequestId id = g_next_request_id.fetch_add(1, std::memory_order_relaxed);
    auto slot = std::make_shared<RequestSlot>();
    slot->cb = std::move(cb);

    // Register BEFORE dispatching to Java so an immediate completion cannot race past lookup.
    {
        std::lock_guard lock(RequestsMutex());
        Requests().emplace(id, slot);
    }

    env->CallStaticVoidMethod(
        g_net_cls,
        g_mid_request,
        static_cast<jlong>(id),
        j_method.get(),
        j_url.get(),
        j_keys.get(),
        j_vals.get(),
        j_body.get(),
        j_upload.get(),
        j_download.get(),
        stream_chunks,
        static_cast<jint>(connect_timeout_ms),
        static_cast<jint>(read_timeout_ms),
        static_cast<jint>(max_response_bytes));

    if (ClearJniException(env, "UltronNet.request")) {
        if (auto failed = TakeRequest(id)) {
            failed->cancelled.store(true, std::memory_order_release);
            failed->cb = {};
        }
        return 0;
    }

    return id;
}

void Service::cancel(RequestId id) {
    if (id == 0) {
        return;
    }
    if (auto slot = TakeRequest(id)) {
        slot->cancelled.store(true, std::memory_order_release);
        slot->cb = {};
    }
    if (g_jni_ready) {
        if (auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())) {
            env->CallStaticVoidMethod(g_net_cls, g_mid_cancel, static_cast<jlong>(id));
            ClearJniException(env, "UltronNet.cancel");
        }
    }
}

void Service::cancelAll() {
    std::unordered_map<RequestId, std::shared_ptr<RequestSlot>> pending;
    {
        std::lock_guard lock(RequestsMutex());
        pending.swap(Requests());
    }
    for (auto& [_, slot] : pending) {
        if (slot) {
            slot->cancelled.store(true, std::memory_order_release);
            slot->cb = {};
        }
    }
    if (g_jni_ready) {
        if (auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())) {
            env->CallStaticVoidMethod(g_net_cls, g_mid_cancel_all);
            ClearJniException(env, "UltronNet.cancelAll");
        }
    }
}

RequestId Service::get(const std::string& url, CompleteFn on_complete, Headers headers) {
    Request req{};
    req.method = "GET";
    req.url = url;
    req.headers = std::move(headers);
    return send(req, Callbacks{{}, {}, std::move(on_complete)});
}

RequestId Service::postJson(
    const std::string& url,
    const std::string& json_body,
    CompleteFn on_complete,
    Headers headers) {
    if (!HasHeader(headers, "Content-Type")) {
        headers.emplace_back("Content-Type", "application/json; charset=utf-8");
    }
    Request req{};
    req.method = "POST";
    req.url = url;
    req.headers = std::move(headers);
    req.body = json_body;
    return send(req, Callbacks{{}, {}, std::move(on_complete)});
}

RequestId Service::download(
    const std::string& url,
    const std::string& file_path,
    CompleteFn on_complete,
    ProgressFn on_progress,
    Headers headers) {
    Request req{};
    req.method = "GET";
    req.url = url;
    req.headers = std::move(headers);
    req.download_file = file_path;
    return send(req, Callbacks{{}, std::move(on_progress), std::move(on_complete)});
}

RequestId Service::upload(
    const std::string& url,
    const std::string& file_path,
    CompleteFn on_complete,
    ProgressFn on_progress,
    Headers headers,
    const std::string& method) {
    Request req{};
    req.method = method.empty() ? "POST" : method;
    req.url = url;
    req.headers = std::move(headers);
    req.upload_file = file_path;
    return send(req, Callbacks{{}, std::move(on_progress), std::move(on_complete)});
}

} // namespace net

REGISTER_MODULE_EX(NetModule, -20, 0)
