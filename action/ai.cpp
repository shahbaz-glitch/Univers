#if !defined(__ANDROID__)
#error "ai.cpp targets Android only."
#endif

#include "api.h"
#include "net.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// -----------------------------------------------------------------------------
// Shared Service Contracts (Exact POD Layouts — Zero Hard Linkage)
// -----------------------------------------------------------------------------

struct ChatMessageItem {
    bool is_ai = false;
    const char* text = nullptr;
};

using ChatAiSendFn          = void (*)(const char* message);
using ChatAiResetFn         = void (*)();
using ChatAiInterceptFn     = bool (*)(const char* message);
using ChatAiHistoryLoadedFn = void (*)(
    const ChatMessageItem* items,
    size_t count,
    size_t start_index,
    size_t total_count);

// Provided by action/home.cpp (provider name: "chat_ai").
struct ChatAiService {
    uint32_t version = 1;
    void (*set_callbacks)(ChatAiSendFn on_send, ChatAiResetFn on_reset) = nullptr;
    void (*set_command_interceptor)(ChatAiInterceptFn on_command) = nullptr;
    void (*set_history_loaded_callback)(ChatAiHistoryLoadedFn on_loaded) = nullptr;
    uint64_t (*begin_ai_message)(const char* initial_text) = nullptr;
    void (*update_ai_message)(uint64_t id, const char* text) = nullptr;
    void (*finish_ai_message)(uint64_t id, bool save_to_history) = nullptr;
    void (*remove_ai_message)(uint64_t id) = nullptr;
    void (*append_notice)(const char* text) = nullptr;
    void (*new_chat)() = nullptr;
};

// Provided by action/panel.cpp (provider name: "chat_panel").
struct ChatPanelService {
    uint32_t version = 1;
    uint64_t (*get_active_session_id)() = nullptr;
    size_t (*get_session_message_count)(uint64_t session_id) = nullptr;
    bool (*needs_ai_title)(uint64_t session_id) = nullptr;
    void (*set_ai_title)(uint64_t session_id, const char* title) = nullptr;
    void (*apply_fallback_title)(uint64_t session_id) = nullptr;
};

// Provided by action/ai.cpp (provider name: "ai_config").
// Works for any cloud or local OpenAI-compatible AI GUI.
struct AiConfigService {
    uint32_t version = 1;
    void (*set_api_key)(const char* key) = nullptr;
    void (*clear_api_key)() = nullptr;
    bool (*has_api_key)() = nullptr;
    const char* (*get_masked_key)() = nullptr;
    void (*set_url)(const char* url) = nullptr;
    const char* (*get_url)() = nullptr;
    void (*set_model)(const char* model) = nullptr;
    const char* (*get_model)() = nullptr;
    void (*set_system_prompt)(const char* prompt) = nullptr;
    const char* (*get_system_prompt)() = nullptr;
    void (*set_context_limit)(uint32_t limit) = nullptr;
    uint32_t (*get_context_limit)() = nullptr;
    void (*set_auto_title)(bool enabled) = nullptr;
    bool (*get_auto_title)() = nullptr;
    bool (*apply_preset)(const char* preset) = nullptr;
};

namespace {

constexpr char kConfigMagic[4]      = {'U', 'L', 'T', 'C'};
constexpr uint32_t kConfigVersion   = 2;
constexpr const char* kConfigFile   = "ai_config_v1.dat";
constexpr const char* kConfigTemp   = "ai_config_v1.dat.tmp";

constexpr const char* kDefaultUrl =
    "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions";
constexpr const char* kDefaultModel = "gemini-2.5-flash";
constexpr const char* kDefaultSystemPrompt =
    "You are Ultron, a helpful, direct, and concise assistant.";

constexpr uint32_t kDefaultContextLimit = 24;
constexpr uint32_t kMinContextLimit     = 2;
constexpr uint32_t kMaxContextLimit     = 200;
constexpr size_t kMinContextChars       = 16000;
constexpr size_t kCharsPerMessageScale  = 700;
constexpr size_t kRamHistoryFloor       = 256;

// Message count reminders: first at 1000, then every +500 (1500, 2000, 2500...)
constexpr size_t kFirstReminderMilestone = 1000;
constexpr size_t kReminderStep           = 500;

// Adaptive UI flush & typing pacing (~30 Hz for smooth 60/90/120 FPS rendering)
constexpr double kUiFlushIntervalSec = 0.033;
constexpr size_t kMinCharsPerFlush   = 4;
constexpr size_t kMaxCharsPerFlush   = 320;
constexpr int kTitleReadTimeoutMs    = 20000;
constexpr int kChatConnectTimeoutMs  = 15000;

enum class StreamPhase {
    Idle,
    Waiting,
    Streaming
};

struct AiConfig {
    std::string url = kDefaultUrl;
    std::string api_key;
    std::string model = kDefaultModel;
    std::string system_prompt = kDefaultSystemPrompt;
    uint32_t max_context_messages = kDefaultContextLimit;
    bool auto_title = true;
};

struct HistoryEntry {
    bool is_ai = false;
    std::string text;
};

struct ActiveStream {
    StreamPhase phase = StreamPhase::Idle;
    uint64_t gen = 0;
    net::RequestId req_id = 0;
    uint64_t ui_msg_id = 0;
    uint64_t session_id = 0;

    std::string user_prompt;
    std::string sse_buffer;
    std::string raw_fallback_buffer;
    std::string last_sse_error;
    std::string pending_utf8;
    std::string full_reply;

    size_t displayed_bytes = 0;
    double flush_accum_sec = 0.0;
    bool saw_sse_data = false;
    bool stream_done = false;
    bool pending_save_and_title = false;
};

struct PendingTitleReq {
    net::RequestId req_id = 0;
    uint64_t session_id = 0;
};

struct AiState {
    bool initialized = false;
    bool config_loaded = false;
    bool callbacks_bound = false;

    AiConfig config;
    std::vector<HistoryEntry> history;
    std::string last_error;
    std::string masked_key_cache;

    uint64_t chat_gen = 1;
    ActiveStream stream;
    std::vector<PendingTitleReq> title_reqs;

    uint64_t last_opened_session_id = 0;
    size_t next_reminder_milestone = kFirstReminderMilestone;
    Uint64 last_frame_perf = 0;
};

AiState g_state;

// -----------------------------------------------------------------------------
// Optional Service Lookups
// -----------------------------------------------------------------------------

ChatAiService* GetChatAiService() {
    auto* svc = api::get<ChatAiService>("chat_ai");
    return (svc != nullptr && svc->version == 1) ? svc : nullptr;
}

ChatPanelService* GetChatPanelService() {
    auto* panel = api::get<ChatPanelService>("chat_panel");
    return (panel != nullptr && panel->version == 1) ? panel : nullptr;
}

void ShowNotice(const std::string& text) {
    if (text.empty()) {
        return;
    }
    if (ChatAiService* svc = GetChatAiService(); svc != nullptr && svc->append_notice != nullptr) {
        svc->append_notice(text.c_str());
    }
}

uint64_t ActiveSessionId() {
    if (ChatPanelService* panel = GetChatPanelService();
        panel != nullptr && panel->get_active_session_id != nullptr) {
        return panel->get_active_session_id();
    }
    return 0;
}

size_t SessionMessageCount(uint64_t session_id) {
    if (session_id == 0) {
        return 0;
    }
    if (ChatPanelService* panel = GetChatPanelService();
        panel != nullptr && panel->get_session_message_count != nullptr) {
        return panel->get_session_message_count(session_id);
    }
    return 0;
}

// -----------------------------------------------------------------------------
// String & UTF-8 Safety Helpers (Protects Hindi Matras & Emojis)
// -----------------------------------------------------------------------------

std::string_view TrimView(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
        s.remove_suffix(1);
    }
    return s;
}

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool EndsWithIgnoreCase(std::string_view s, std::string_view suffix) noexcept {
    if (s.size() < suffix.size()) {
        return false;
    }
    const size_t offset = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool StartsWithIgnoreCase(std::string_view s, std::string_view prefix) noexcept {
    if (s.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

size_t Utf8ExpectedLen(unsigned char lead) noexcept {
    if ((lead & 0x80u) == 0x00u) return 1;
    if ((lead & 0xE0u) == 0xC0u) return 2;
    if ((lead & 0xF0u) == 0xE0u) return 3;
    if ((lead & 0xF8u) == 0xF0u) return 4;
    return 1;
}

uint32_t DecodeUtf8(std::string_view s, size_t& pos) noexcept {
    if (pos >= s.size()) {
        return 0;
    }
    const auto b0 = static_cast<unsigned char>(s[pos]);
    const size_t len = Utf8ExpectedLen(b0);
    if (len == 1 || pos + len > s.size()) {
        ++pos;
        return b0;
    }
    for (size_t i = 1; i < len; ++i) {
        if ((static_cast<unsigned char>(s[pos + i]) & 0xC0u) != 0x80u) {
            ++pos;
            return b0;
        }
    }
    uint32_t cp = 0;
    if (len == 2) {
        cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3Fu);
    } else if (len == 3) {
        cp = ((b0 & 0x0Fu) << 12) |
             ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 6) |
             (static_cast<unsigned char>(s[pos + 2]) & 0x3Fu);
    } else {
        cp = ((b0 & 0x07u) << 18) |
             ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 12) |
             ((static_cast<unsigned char>(s[pos + 2]) & 0x3Fu) << 6) |
             (static_cast<unsigned char>(s[pos + 3]) & 0x3Fu);
    }
    pos += len;
    return cp;
}

void AppendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool IsCombiningOrModifier(uint32_t cp) noexcept {
    if ((cp >= 0x0900u && cp <= 0x0903u) ||
        (cp >= 0x093Au && cp <= 0x094Cu) ||
        (cp >= 0x094Eu && cp <= 0x094Fu) ||
        (cp >= 0x0951u && cp <= 0x0957u) ||
        (cp >= 0x0962u && cp <= 0x0963u)) {
        return true;
    }
    return (cp >= 0x0300u && cp <= 0x036Fu) ||
           (cp >= 0xFE00u && cp <= 0xFE0Fu) ||
           (cp >= 0x1F3FBu && cp <= 0x1F3FFu);
}

void AppendUtf8Safe(std::string& pending, std::string& dest, std::string_view incoming) {
    if (incoming.empty()) {
        return;
    }
    std::string combined;
    std::string_view src = incoming;
    if (!pending.empty()) {
        combined = std::move(pending);
        pending.clear();
        combined.append(incoming.data(), incoming.size());
        src = combined;
    }

    const size_t n = src.size();
    const size_t scan_limit = std::min<size_t>(n, 3);
    size_t cut = n;
    for (size_t back = 1; back <= scan_limit; ++back) {
        const auto b = static_cast<unsigned char>(src[n - back]);
        if ((b & 0xC0u) != 0x80u) {
            const size_t expected = Utf8ExpectedLen(b);
            if (expected > back) {
                cut = n - back;
            }
            break;
        }
    }

    dest.append(src.data(), cut);
    if (cut < n) {
        pending.assign(src.data() + cut, n - cut);
    }
}

size_t AdvanceVisualCluster(std::string_view s, size_t pos) noexcept {
    if (pos >= s.size()) {
        return s.size();
    }
    uint32_t cp = DecodeUtf8(s, pos);
    int safety = 0;
    while (pos < s.size() && safety < 16) {
        ++safety;
        if (cp == 0x200Du || cp == 0x094Du) {
            cp = DecodeUtf8(s, pos);
            continue;
        }
        size_t peek = pos;
        const uint32_t next = DecodeUtf8(s, peek);
        if (IsCombiningOrModifier(next) || next == 0x200Du || next == 0x094Du) {
            pos = peek;
            cp = next;
        } else {
            break;
        }
    }
    return pos;
}

std::string TruncateUtf8(std::string_view s, size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return std::string(s);
    }
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(s.substr(0, cut));
}

std::string FlattenSnippet(std::string_view raw, size_t max_bytes) {
    if (raw.empty()) {
        return {};
    }
    const std::string clipped = TruncateUtf8(raw, max_bytes);
    std::string flat;
    flat.reserve(clipped.size());
    bool prev_space = false;
    for (char c : clipped) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            if (!flat.empty() && !prev_space) {
                flat.push_back(' ');
                prev_space = true;
            }
        } else {
            flat.push_back(c);
            prev_space = false;
        }
    }
    std::string result(TrimView(flat));
    if (raw.size() > max_bytes && !result.empty()) {
        result += "...";
    }
    return result;
}

std::string CleanTitle(std::string_view raw) {
    std::string flat = FlattenSnippet(raw, 120);
    std::string_view sv = TrimView(flat);
    while (!sv.empty() &&
           (sv.front() == '"' || sv.front() == '\'' || sv.front() == '`' || sv.front() == '*')) {
        sv.remove_prefix(1);
        sv = TrimView(sv);
    }
    while (!sv.empty() &&
           (sv.back() == '"' || sv.back() == '\'' || sv.back() == '`' || sv.back() == '*' ||
            sv.back() == '.' || sv.back() == '!' || sv.back() == '?' || sv.back() == ':')) {
        sv.remove_suffix(1);
        sv = TrimView(sv);
    }
    return std::string(sv);
}

std::string MaskApiKey(std::string_view key) {
    if (key.empty()) {
        return "(not set)";
    }
    if (key.size() <= 8) {
        return "****";
    }
    return std::string(key.substr(0, 4)) + "..." + std::string(key.substr(key.size() - 4));
}

std::string NormalizeEndpointUrl(std::string_view raw) {
    std::string url(TrimView(raw));
    if (url.empty()) {
        return {};
    }
    if (EndsWithIgnoreCase(url, "/v1") || EndsWithIgnoreCase(url, "/openai")) {
        url += "/chat/completions";
    } else if (EndsWithIgnoreCase(url, "/v1/") || EndsWithIgnoreCase(url, "/openai/")) {
        url += "chat/completions";
    }
    return url;
}

bool IsLocalEndpoint(std::string_view url) {
    const std::string low = ToLowerAscii(url);
    return low.find("://localhost") != std::string::npos ||
           low.find("://127.0.0.1") != std::string::npos ||
           low.find("://0.0.0.0") != std::string::npos ||
           low.find("://192.168.") != std::string::npos ||
           low.find("://10.") != std::string::npos ||
           low.find("://[::1]") != std::string::npos ||
           low.find(".local") != std::string::npos;
}

// -----------------------------------------------------------------------------
// Minimal Self-Contained JSON Escaper & Structural Path Extractor
// -----------------------------------------------------------------------------

void AppendJsonEscaped(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20u) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void SkipJsonWs(std::string_view s, size_t& pos) noexcept {
    while (pos < s.size()) {
        const char c = s[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++pos;
        } else {
            break;
        }
    }
}

int HexVal(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool ParseHex4(std::string_view s, size_t pos, uint32_t& out) noexcept {
    if (pos + 4 > s.size()) {
        return false;
    }
    uint32_t val = 0;
    for (size_t i = 0; i < 4; ++i) {
        const int h = HexVal(s[pos + i]);
        if (h < 0) {
            return false;
        }
        val = (val << 4) | static_cast<uint32_t>(h);
    }
    out = val;
    return true;
}

bool ParseJsonString(std::string_view s, size_t& pos, std::string& out) {
    out.clear();
    if (pos >= s.size() || s[pos] != '"') {
        return false;
    }
    ++pos;
    while (pos < s.size()) {
        const char c = s[pos++];
        if (c == '"') {
            return true;
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (pos >= s.size()) {
            return false;
        }
        const char esc = s[pos++];
        switch (esc) {
            case '"':  out.push_back('"');  break;
            case '\\': out.push_back('\\'); break;
            case '/':  out.push_back('/');  break;
            case 'b':  out.push_back('\b'); break;
            case 'f':  out.push_back('\f'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case 'u': {
                uint32_t cp = 0;
                if (!ParseHex4(s, pos, cp)) {
                    return false;
                }
                pos += 4;
                if (cp >= 0xD800u && cp <= 0xDBFFu &&
                    pos + 2 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                    uint32_t low = 0;
                    if (ParseHex4(s, pos + 2, low) && low >= 0xDC00u && low <= 0xDFFFu) {
                        pos += 6;
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                    }
                }
                AppendUtf8Codepoint(out, cp);
                break;
            }
            default:
                out.push_back(esc);
                break;
        }
    }
    return false;
}

bool SkipJsonString(std::string_view s, size_t& pos) noexcept {
    if (pos >= s.size() || s[pos] != '"') {
        return false;
    }
    ++pos;
    while (pos < s.size()) {
        const char c = s[pos++];
        if (c == '"') {
            return true;
        }
        if (c == '\\') {
            if (pos >= s.size()) {
                return false;
            }
            ++pos;
        }
    }
    return false;
}

bool SkipJsonValue(std::string_view s, size_t& pos, int depth = 0) noexcept {
    if (depth > 64) {
        return false;
    }
    SkipJsonWs(s, pos);
    if (pos >= s.size()) {
        return false;
    }
    const char c = s[pos];
    if (c == '"') {
        return SkipJsonString(s, pos);
    }
    if (c == '{') {
        ++pos;
        SkipJsonWs(s, pos);
        if (pos < s.size() && s[pos] == '}') {
            ++pos;
            return true;
        }
        while (pos < s.size()) {
            SkipJsonWs(s, pos);
            if (!SkipJsonString(s, pos)) return false;
            SkipJsonWs(s, pos);
            if (pos >= s.size() || s[pos] != ':') return false;
            ++pos;
            if (!SkipJsonValue(s, pos, depth + 1)) return false;
            SkipJsonWs(s, pos);
            if (pos >= s.size()) return false;
            if (s[pos] == '}') {
                ++pos;
                return true;
            }
            if (s[pos] != ',') return false;
            ++pos;
        }
        return false;
    }
    if (c == '[') {
        ++pos;
        SkipJsonWs(s, pos);
        if (pos < s.size() && s[pos] == ']') {
            ++pos;
            return true;
        }
        while (pos < s.size()) {
            if (!SkipJsonValue(s, pos, depth + 1)) return false;
            SkipJsonWs(s, pos);
            if (pos >= s.size()) return false;
            if (s[pos] == ']') {
                ++pos;
                return true;
            }
            if (s[pos] != ',') return false;
            ++pos;
        }
        return false;
    }
    while (pos < s.size()) {
        const char ch = s[pos];
        if (ch == ',' || ch == '}' || ch == ']' ||
            ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            break;
        }
        ++pos;
    }
    return true;
}

bool FindJsonField(std::string_view s, size_t obj_pos, std::string_view key, size_t& val_pos) {
    SkipJsonWs(s, obj_pos);
    if (obj_pos >= s.size() || s[obj_pos] != '{') {
        return false;
    }
    size_t pos = obj_pos + 1;
    std::string cur_key;
    while (pos < s.size()) {
        SkipJsonWs(s, pos);
        if (pos < s.size() && s[pos] == '}') {
            return false;
        }
        if (!ParseJsonString(s, pos, cur_key)) {
            return false;
        }
        SkipJsonWs(s, pos);
        if (pos >= s.size() || s[pos] != ':') {
            return false;
        }
        ++pos;
        SkipJsonWs(s, pos);
        if (cur_key == key) {
            val_pos = pos;
            return true;
        }
        if (!SkipJsonValue(s, pos)) {
            return false;
        }
        SkipJsonWs(s, pos);
        if (pos >= s.size() || s[pos] != ',') {
            return false;
        }
        ++pos;
    }
    return false;
}

bool FindJsonArrayFirst(std::string_view s, size_t arr_pos, size_t& elem_pos) {
    SkipJsonWs(s, arr_pos);
    if (arr_pos >= s.size() || s[arr_pos] != '[') {
        return false;
    }
    size_t pos = arr_pos + 1;
    SkipJsonWs(s, pos);
    if (pos >= s.size() || s[pos] == ']') {
        return false;
    }
    elem_pos = pos;
    return true;
}

bool ExtractJsonString(
    std::string_view json,
    std::initializer_list<std::string_view> path,
    std::string& out) {
    out.clear();
    size_t pos = 0;
    SkipJsonWs(json, pos);
    for (std::string_view key : path) {
        if (key == "0") {
            if (!FindJsonArrayFirst(json, pos, pos)) {
                return false;
            }
        } else {
            if (!FindJsonField(json, pos, key, pos)) {
                return false;
            }
        }
    }
    SkipJsonWs(json, pos);
    if (pos >= json.size() || json[pos] != '"') {
        return false;
    }
    return ParseJsonString(json, pos, out);
}

// -----------------------------------------------------------------------------
// Corrupt-Proof Atomic Settings Storage (Backward Compatible v1 & v2)
// -----------------------------------------------------------------------------

std::string GetStorageDir() {
    char* pref = SDL_GetPrefPath("Ultron", "ObsidianWing");
    if (pref == nullptr) {
        return {};
    }
    std::string dir(pref);
    SDL_free(pref);
    return dir;
}

bool WriteExact(SDL_IOStream* stream, const void* data, size_t bytes) {
    return bytes == 0 || SDL_WriteIO(stream, data, bytes) == bytes;
}

bool ReadExact(SDL_IOStream* stream, void* data, size_t bytes) {
    return bytes == 0 || SDL_ReadIO(stream, data, bytes) == bytes;
}

bool WriteString(SDL_IOStream* stream, const std::string& s) {
    if (s.size() > 1024u * 1024u) {
        return false;
    }
    const auto len = static_cast<uint32_t>(s.size());
    return WriteExact(stream, &len, sizeof(len)) && WriteExact(stream, s.data(), len);
}

bool ReadString(SDL_IOStream* stream, std::string& out, uint32_t max_len) {
    uint32_t len = 0;
    if (!ReadExact(stream, &len, sizeof(len)) || len > max_len) {
        return false;
    }
    out.resize(len);
    return ReadExact(stream, out.data(), len);
}

bool WriteConfigFile(const std::string& path, const AiConfig& cfg) {
    SDL_IOStream* stream = SDL_IOFromFile(path.c_str(), "wb");
    if (stream == nullptr) {
        return false;
    }
    const uint32_t version = kConfigVersion;
    const uint8_t auto_title = cfg.auto_title ? 1u : 0u;
    const bool ok =
        WriteExact(stream, kConfigMagic, sizeof(kConfigMagic)) &&
        WriteExact(stream, &version, sizeof(version)) &&
        WriteExact(stream, &cfg.max_context_messages, sizeof(cfg.max_context_messages)) &&
        WriteString(stream, cfg.url) &&
        WriteString(stream, cfg.api_key) &&
        WriteString(stream, cfg.model) &&
        WriteString(stream, cfg.system_prompt) &&
        WriteExact(stream, &auto_title, sizeof(auto_title));
    const bool closed = SDL_CloseIO(stream);
    return ok && closed;
}

void SaveConfig() {
    const std::string dir = GetStorageDir();
    if (dir.empty()) {
        return;
    }
    const std::string final_path = dir + kConfigFile;
    const std::string temp_path  = dir + kConfigTemp;
    if (WriteConfigFile(temp_path, g_state.config)) {
        if (std::rename(temp_path.c_str(), final_path.c_str()) != 0) {
            std::remove(final_path.c_str());
            if (std::rename(temp_path.c_str(), final_path.c_str()) != 0) {
                std::remove(temp_path.c_str());
                WriteConfigFile(final_path, g_state.config);
            }
        }
    }
}

void LoadConfig() {
    if (g_state.config_loaded) {
        return;
    }
    g_state.config_loaded = true;

    const std::string dir = GetStorageDir();
    if (dir.empty()) {
        return;
    }
    const std::string path = dir + kConfigFile;
    SDL_IOStream* stream = SDL_IOFromFile(path.c_str(), "rb");
    if (stream == nullptr) {
        SDL_ClearError();
        return;
    }

    char magic[4]{};
    uint32_t version = 0;
    AiConfig loaded{};

    bool ok =
        ReadExact(stream, magic, sizeof(magic)) &&
        std::memcmp(magic, kConfigMagic, sizeof(kConfigMagic)) == 0 &&
        ReadExact(stream, &version, sizeof(version)) &&
        (version == 1 || version == kConfigVersion) &&
        ReadExact(stream, &loaded.max_context_messages, sizeof(loaded.max_context_messages)) &&
        ReadString(stream, loaded.url, 4096u) &&
        ReadString(stream, loaded.api_key, 4096u) &&
        ReadString(stream, loaded.model, 1024u) &&
        ReadString(stream, loaded.system_prompt, 65536u);

    if (ok && version >= 2) {
        uint8_t auto_title = 1u;
        ok = ReadExact(stream, &auto_title, sizeof(auto_title));
        loaded.auto_title = (auto_title != 0u);
    }

    SDL_CloseIO(stream);
    if (ok) {
        loaded.max_context_messages = std::clamp(
            loaded.max_context_messages, kMinContextLimit, kMaxContextLimit);
        g_state.config = std::move(loaded);
    }
}

bool ApplyPresetName(std::string_view preset) {
    const std::string p = ToLowerAscii(TrimView(preset));
    if (p == "gemini") {
        g_state.config.url =
            "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions";
        g_state.config.model = "gemini-2.5-flash";
    } else if (p == "groq") {
        g_state.config.url = "https://api.groq.com/openai/v1/chat/completions";
        g_state.config.model = "llama-3.3-70b-versatile";
    } else if (p == "openai") {
        g_state.config.url = "https://api.openai.com/v1/chat/completions";
        g_state.config.model = "gpt-4o-mini";
    } else if (p == "ollama") {
        g_state.config.url = "http://127.0.0.1:11434/v1/chat/completions";
        g_state.config.model = "llama3.2";
    } else {
        return false;
    }
    SaveConfig();
    return true;
}

// -----------------------------------------------------------------------------
// Message Count Reminders (1000, then +500: 1500, 2000, ... + Reopen)
// -----------------------------------------------------------------------------

size_t NextMilestoneAfter(size_t count) noexcept {
    if (count < kFirstReminderMilestone) {
        return kFirstReminderMilestone;
    }
    const size_t steps = (count - kFirstReminderMilestone) / kReminderStep + 1;
    return kFirstReminderMilestone + steps * kReminderStep;
}

void CheckLiveMilestoneReminder(uint64_t session_id) {
    if (session_id == 0 || session_id != ActiveSessionId()) {
        return;
    }
    const size_t total = SessionMessageCount(session_id);
    if (total < g_state.next_reminder_milestone) {
        return;
    }
    g_state.next_reminder_milestone = NextMilestoneAfter(total);
    ShowNotice(
        "Reminder: " + std::to_string(total) +
        " messages. Nayi chat start kar sakte ho.");
}

// -----------------------------------------------------------------------------
// Smart Context Window & OpenAI-Compatible Payload Builder
// -----------------------------------------------------------------------------

size_t EffectiveMaxContextChars(const AiConfig& cfg) noexcept {
    return std::max<size_t>(
        kMinContextChars,
        static_cast<size_t>(cfg.max_context_messages) * kCharsPerMessageScale);
}

void TrimRamHistory() {
    const size_t cap = std::max<size_t>(g_state.config.max_context_messages, kRamHistoryFloor);
    if (g_state.history.size() > cap) {
        const auto drop = static_cast<std::ptrdiff_t>(g_state.history.size() - cap);
        g_state.history.erase(g_state.history.begin(), g_state.history.begin() + drop);
    }
}

std::string BuildChatPayload(const AiConfig& cfg, const std::vector<HistoryEntry>& history) {
    const size_t max_msgs  = std::clamp(cfg.max_context_messages, kMinContextLimit, kMaxContextLimit);
    const size_t max_chars = EffectiveMaxContextChars(cfg);

    size_t start_idx = history.size();
    size_t selected_msgs = 0;
    size_t selected_chars = 0;

    while (start_idx > 0 && selected_msgs < max_msgs) {
        const size_t next_idx = start_idx - 1;
        const size_t len = history[next_idx].text.size();
        if (selected_msgs > 0 && (selected_chars + len) > max_chars) {
            break;
        }
        selected_chars += len;
        ++selected_msgs;
        start_idx = next_idx;
    }

    std::string body;
    body.reserve(selected_chars + cfg.system_prompt.size() + 512);
    body += "{\"model\":";
    AppendJsonEscaped(body, cfg.model);
    body += ",\"stream\":true,\"messages\":[";

    bool first = true;
    const std::string_view sys = TrimView(cfg.system_prompt);
    if (!sys.empty()) {
        body += "{\"role\":\"system\",\"content\":";
        AppendJsonEscaped(body, sys);
        body += "}";
        first = false;
    }

    for (size_t i = start_idx; i < history.size(); ++i) {
        if (!first) {
            body.push_back(',');
        }
        body += history[i].is_ai ? "{\"role\":\"assistant\",\"content\":"
                                 : "{\"role\":\"user\",\"content\":";
        AppendJsonEscaped(body, history[i].text);
        body.push_back('}');
        first = false;
    }

    body += "]}";
    return body;
}

net::Headers BuildAuthHeaders(const AiConfig& cfg, bool accept_sse) {
    net::Headers headers;
    headers.emplace_back("Content-Type", "application/json; charset=utf-8");
    headers.emplace_back("Accept", accept_sse ? "text/event-stream" : "application/json");
    if (!cfg.api_key.empty()) {
        headers.emplace_back("Authorization", "Bearer " + cfg.api_key);
    }
    return headers;
}

// -----------------------------------------------------------------------------
// Background ChatGPT-Style Auto-Title Generator (max_tokens = 128)
// -----------------------------------------------------------------------------

bool IsTitleRequestPendingFor(uint64_t session_id) {
    for (const PendingTitleReq& req : g_state.title_reqs) {
        if (req.session_id == session_id) {
            return true;
        }
    }
    return false;
}

void RemoveTitleRequest(net::RequestId req_id) {
    std::erase_if(
        g_state.title_reqs,
        [req_id](const PendingTitleReq& r) { return r.req_id == req_id; });
}

void ApplyFallbackTitle(uint64_t session_id) {
    if (session_id == 0) {
        return;
    }
    if (ChatPanelService* panel = GetChatPanelService();
        panel != nullptr && panel->apply_fallback_title != nullptr) {
        panel->apply_fallback_title(session_id);
    }
}

void MaybeStartAiTitleRequest(
    uint64_t session_id,
    const std::string& user_text,
    const std::string& ai_text) {
    if (session_id == 0 || IsTitleRequestPendingFor(session_id)) {
        return;
    }
    ChatPanelService* panel = GetChatPanelService();
    if (panel == nullptr || panel->needs_ai_title == nullptr || !panel->needs_ai_title(session_id)) {
        return;
    }
    if (!g_state.config.auto_title) {
        ApplyFallbackTitle(session_id);
        return;
    }
    net::Service* net_svc = net::get();
    if (net_svc == nullptr || g_state.config.url.empty() || g_state.config.model.empty()) {
        ApplyFallbackTitle(session_id);
        return;
    }

    const std::string snippet =
        "User: " + TruncateUtf8(user_text, 400) +
        "\nAssistant: " + TruncateUtf8(ai_text, 400);

    std::string body;
    body.reserve(snippet.size() + 384);
    body += "{\"model\":";
    AppendJsonEscaped(body, g_state.config.model);
    body += ",\"stream\":false,\"temperature\":0.3,\"max_tokens\":128,\"messages\":[";
    body += "{\"role\":\"system\",\"content\":";
    AppendJsonEscaped(
        body,
        "Create a short 2 to 4 word title for this chat in the same language. "
        "Reply with ONLY the title, no quotes or trailing punctuation.");
    body += "},{\"role\":\"user\",\"content\":";
    AppendJsonEscaped(body, snippet);
    body += "}]}";

    net::Request req{};
    req.method = "POST";
    req.url = g_state.config.url;
    req.headers = BuildAuthHeaders(g_state.config, false);
    req.body = std::move(body);
    req.stream = false;
    req.connect_timeout_ms = kChatConnectTimeoutMs;
    req.read_timeout_ms = kTitleReadTimeoutMs;

    auto slot_id = std::make_shared<net::RequestId>(0);
    net::Callbacks cb{};
    cb.on_complete = [session_id, slot_id](net::Response res) {
        if (!g_state.initialized) {
            return;
        }
        RemoveTitleRequest(*slot_id);
        if (res.cancelled) {
            return;
        }
        std::string raw_title;
        if (res.ok() &&
            ExtractJsonString(res.body, {"choices", "0", "message", "content"}, raw_title)) {
            const std::string clean = CleanTitle(raw_title);
            if (!clean.empty()) {
                if (ChatPanelService* p = GetChatPanelService();
                    p != nullptr && p->set_ai_title != nullptr) {
                    p->set_ai_title(session_id, clean.c_str());
                    return;
                }
            }
        }
        ApplyFallbackTitle(session_id);
    };

    const net::RequestId req_id = net_svc->send(req, std::move(cb));
    if (req_id == 0) {
        ApplyFallbackTitle(session_id);
        return;
    }
    *slot_id = req_id;
    g_state.title_reqs.push_back(PendingTitleReq{req_id, session_id});
}

// -----------------------------------------------------------------------------
// Short Error Messages (Full Detail Saved Quietly for /error)
// -----------------------------------------------------------------------------

std::string ExtractErrorDetail(std::string_view src) {
    if (src.empty()) {
        return {};
    }
    std::string detail;
    if (ExtractJsonString(src, {"error", "message"}, detail) && !detail.empty()) {
        return detail;
    }
    if (ExtractJsonString(src, {"0", "error", "message"}, detail) && !detail.empty()) {
        return detail;
    }
    if (ExtractJsonString(src, {"message"}, detail) && !detail.empty()) {
        return detail;
    }
    return {};
}

std::string FormatErrorMessage(
    const net::Response& res,
    std::string_view fallback_body,
    std::string_view sse_error,
    std::string& out_detail) {
    out_detail.clear();
    if (!sse_error.empty()) {
        out_detail = std::string(sse_error);
    }
    if (out_detail.empty()) {
        out_detail = ExtractErrorDetail(res.body);
    }
    if (out_detail.empty()) {
        out_detail = ExtractErrorDetail(fallback_body);
    }
    if (out_detail.empty()) {
        const std::string_view raw_src =
            !res.body.empty() ? std::string_view(res.body) : fallback_body;
        if (!raw_src.empty()) {
            out_detail = FlattenSnippet(raw_src, 220);
        } else if (!res.error.empty()) {
            out_detail = FlattenSnippet(res.error, 160);
        } else {
            out_detail = "empty response body";
        }
    } else if (out_detail.size() > 220) {
        out_detail = FlattenSnippet(out_detail, 220);
    }

    if (res.status > 0) {
        out_detail = "[HTTP " + std::to_string(res.status) + "] " + out_detail;
    }

    if (res.status == 401 || res.status == 403) {
        return "Invalid API key.";
    }
    if (res.status == 404) {
        return "Invalid URL or model.";
    }
    if (res.status == 429) {
        return "Limit reached. Try later.";
    }
    if (res.status == 503) {
        return "Server busy. Try again.";
    }
    if (res.status >= 500 && res.status < 600) {
        return "Server error. Try again.";
    }
    if (res.status == 400) {
        return "Invalid request.";
    }
    if (res.status < 0) {
        return "Connection failed.";
    }
    return "Request failed.";
}

// -----------------------------------------------------------------------------
// Stream Lifecycle, SSE Line Buffering & Smooth Pacing
// -----------------------------------------------------------------------------

void CancelActiveStream(bool keep_partial_visible, bool remove_if_empty) {
    ActiveStream& st = g_state.stream;
    ++g_state.chat_gen;

    if (st.req_id != 0) {
        if (net::Service* net_svc = net::get()) {
            net_svc->cancel(st.req_id);
        }
        st.req_id = 0;
    }

    if (st.ui_msg_id != 0) {
        if (ChatAiService* svc = GetChatAiService()) {
            if (keep_partial_visible && !st.full_reply.empty()) {
                if (svc->update_ai_message != nullptr) {
                    svc->update_ai_message(st.ui_msg_id, st.full_reply.c_str());
                }
                if (svc->finish_ai_message != nullptr) {
                    svc->finish_ai_message(st.ui_msg_id, false);
                }
            } else if (remove_if_empty && svc->remove_ai_message != nullptr) {
                svc->remove_ai_message(st.ui_msg_id);
            } else if (svc->finish_ai_message != nullptr) {
                svc->finish_ai_message(st.ui_msg_id, false);
            }
        }
        st.ui_msg_id = 0;
    }

    st = ActiveStream{};
}

void FinalizeCompletedReply() {
    ActiveStream& st = g_state.stream;
    if (st.phase == StreamPhase::Idle) {
        return;
    }

    const uint64_t ui_id      = st.ui_msg_id;
    const uint64_t session_id = st.session_id;
    std::string final_reply   = std::move(st.full_reply);
    std::string user_prompt   = std::move(st.user_prompt);
    st = ActiveStream{};

    const bool has_content = !TrimView(final_reply).empty();

    if (ChatAiService* svc = GetChatAiService(); svc != nullptr && ui_id != 0) {
        if (has_content) {
            if (svc->update_ai_message != nullptr) {
                svc->update_ai_message(ui_id, final_reply.c_str());
            }
            if (svc->finish_ai_message != nullptr) {
                svc->finish_ai_message(ui_id, true);
            }
        } else if (svc->remove_ai_message != nullptr) {
            svc->remove_ai_message(ui_id);
        }
    }

    if (has_content) {
        g_state.history.push_back(HistoryEntry{true, final_reply});
        TrimRamHistory();
        CheckLiveMilestoneReminder(session_id);
        MaybeStartAiTitleRequest(session_id, user_prompt, final_reply);
    } else {
        if (!g_state.history.empty() && !g_state.history.back().is_ai) {
            g_state.history.pop_back();
        }
        ShowNotice("No response.");
        CheckLiveMilestoneReminder(session_id);
    }
}

void ProcessSseLine(ActiveStream& st, std::string_view line) {
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }
    if (line.empty() || line.front() == ':') {
        return;
    }
    if (!StartsWithIgnoreCase(line, "data:")) {
        if (st.raw_fallback_buffer.size() < 64u * 1024u) {
            st.raw_fallback_buffer.append(line.data(), line.size());
        }
        return;
    }

    st.saw_sse_data = true;
    line.remove_prefix(5);
    if (!line.empty() && line.front() == ' ') {
        line.remove_prefix(1);
    }
    if (line == "[DONE]") {
        st.stream_done = true;
        return;
    }

    std::string delta;
    if (ExtractJsonString(line, {"choices", "0", "delta", "content"}, delta) && !delta.empty()) {
        AppendUtf8Safe(st.pending_utf8, st.full_reply, delta);
        st.phase = StreamPhase::Streaming;
        return;
    }

    if (st.last_sse_error.empty()) {
        std::string sse_err = ExtractErrorDetail(line);
        if (!sse_err.empty()) {
            st.last_sse_error = std::move(sse_err);
        }
    }
}

void FlushSseBuffer(ActiveStream& st, bool is_final) {
    size_t pos = 0;
    while (pos < st.sse_buffer.size()) {
        const size_t nl = st.sse_buffer.find('\n', pos);
        if (nl == std::string::npos) {
            break;
        }
        ProcessSseLine(st, std::string_view(st.sse_buffer).substr(pos, nl - pos));
        pos = nl + 1;
    }
    if (pos > 0) {
        st.sse_buffer.erase(0, pos);
    }
    if (is_final && !st.sse_buffer.empty()) {
        ProcessSseLine(st, st.sse_buffer);
        st.sse_buffer.clear();
    }
}

void StepTypingPacing(double dt) {
    ActiveStream& st = g_state.stream;
    if (st.phase != StreamPhase::Streaming || st.ui_msg_id == 0) {
        return;
    }

    if (st.pending_save_and_title && st.displayed_bytes >= st.full_reply.size()) {
        FinalizeCompletedReply();
        return;
    }

    if (st.displayed_bytes >= st.full_reply.size()) {
        return;
    }

    st.flush_accum_sec += dt;
    if (st.flush_accum_sec < kUiFlushIntervalSec && !st.pending_save_and_title) {
        return;
    }
    st.flush_accum_sec = 0.0;

    const size_t backlog = st.full_reply.size() - st.displayed_bytes;
    size_t budget = 0;
    if (st.pending_save_and_title && backlog <= 120) {
        budget = backlog;
    } else {
        const size_t proportional = backlog / 3;
        budget = std::clamp(std::max(kMinCharsPerFlush, proportional), kMinCharsPerFlush, kMaxCharsPerFlush);
    }

    const size_t target = std::min(st.full_reply.size(), st.displayed_bytes + budget);
    size_t next = st.displayed_bytes;
    while (next < target) {
        next = AdvanceVisualCluster(st.full_reply, next);
    }
    st.displayed_bytes = next;

    if (ChatAiService* svc = GetChatAiService(); svc != nullptr && svc->update_ai_message != nullptr) {
        if (st.displayed_bytes >= st.full_reply.size()) {
            svc->update_ai_message(st.ui_msg_id, st.full_reply.c_str());
        } else {
            const std::string slice = st.full_reply.substr(0, st.displayed_bytes);
            svc->update_ai_message(st.ui_msg_id, slice.c_str());
        }
    }

    if (st.pending_save_and_title && st.displayed_bytes >= st.full_reply.size()) {
        FinalizeCompletedReply();
    }
}

// -----------------------------------------------------------------------------
// Slash Command Handler (Intercepted Locally — Never Saved to History)
// -----------------------------------------------------------------------------

bool OnCommandIntercept(const char* raw_message) {
    if (!g_state.initialized || raw_message == nullptr || raw_message[0] != '/') {
        return false;
    }
    LoadConfig();

    const std::string_view full = TrimView(raw_message);
    if (full.size() <= 1) {
        return false;
    }

    size_t sp = 1;
    while (sp < full.size() && std::isspace(static_cast<unsigned char>(full[sp])) == 0) {
        ++sp;
    }
    const std::string cmd = ToLowerAscii(full.substr(1, sp - 1));
    const std::string_view arg = TrimView(full.substr(sp));

    if (cmd == "key") {
        if (arg.empty()) {
            ShowNotice("Key: " + MaskApiKey(g_state.config.api_key));
        } else if (ToLowerAscii(arg) == "clear") {
            g_state.config.api_key.clear();
            SaveConfig();
            ShowNotice("Key cleared.");
        } else {
            g_state.config.api_key = std::string(arg);
            SaveConfig();
            ShowNotice("Key saved: " + MaskApiKey(g_state.config.api_key));
        }
        return true;
    }

    if (cmd == "url") {
        if (arg.empty()) {
            ShowNotice("URL: " + g_state.config.url);
        } else {
            g_state.config.url = NormalizeEndpointUrl(arg);
            SaveConfig();
            ShowNotice("URL saved.");
        }
        return true;
    }

    if (cmd == "model") {
        if (arg.empty()) {
            ShowNotice("Model: " + g_state.config.model);
        } else {
            g_state.config.model = std::string(arg);
            SaveConfig();
            ShowNotice("Model saved: " + g_state.config.model);
        }
        return true;
    }

    if (cmd == "preset") {
        if (!ApplyPresetName(arg)) {
            ShowNotice("Presets: gemini | groq | openai | ollama");
            return true;
        }
        ShowNotice("Preset: " + ToLowerAscii(arg) + " (" + g_state.config.model + ")");
        return true;
    }

    if (cmd == "limit") {
        if (arg.empty()) {
            ShowNotice("Limit: " + std::to_string(g_state.config.max_context_messages));
            return true;
        }
        uint64_t val = 0;
        bool valid = true;
        for (char c : arg) {
            if (!std::isdigit(static_cast<unsigned char>(c))) {
                valid = false;
                break;
            }
            val = val * 10 + static_cast<uint64_t>(c - '0');
            if (val > 100000) {
                break;
            }
        }
        if (!valid || val < kMinContextLimit || val > kMaxContextLimit) {
            ShowNotice("Range: " + std::to_string(kMinContextLimit) + "-" +
                       std::to_string(kMaxContextLimit));
            return true;
        }
        g_state.config.max_context_messages = static_cast<uint32_t>(val);
        SaveConfig();
        ShowNotice("Limit saved: " + std::to_string(g_state.config.max_context_messages));
        return true;
    }

    if (cmd == "title") {
        const std::string val = ToLowerAscii(arg);
        if (val.empty()) {
            ShowNotice(std::string("Auto-title: ") + (g_state.config.auto_title ? "on" : "off"));
        } else if (val == "on") {
            g_state.config.auto_title = true;
            SaveConfig();
            ShowNotice("Auto-title: on");
        } else if (val == "off") {
            g_state.config.auto_title = false;
            SaveConfig();
            ShowNotice("Auto-title: off");
        } else {
            ShowNotice("Use: /title on | off");
        }
        return true;
    }

    if (cmd == "system") {
        if (arg.empty()) {
            ShowNotice(g_state.config.system_prompt.empty()
                           ? "System prompt: (empty)"
                           : "System:\n" + g_state.config.system_prompt);
        } else if (ToLowerAscii(arg) == "clear") {
            g_state.config.system_prompt.clear();
            SaveConfig();
            ShowNotice("System prompt cleared.");
        } else {
            g_state.config.system_prompt = std::string(arg);
            SaveConfig();
            ShowNotice("System prompt saved.");
        }
        return true;
    }

    if (cmd == "stop") {
        if (g_state.stream.phase == StreamPhase::Idle) {
            ShowNotice("Nothing running.");
        } else {
            if (!g_state.history.empty() && !g_state.history.back().is_ai) {
                g_state.history.pop_back();
            }
            CancelActiveStream(true, true);
        }
        return true;
    }

    if (cmd == "clear" || cmd == "new") {
        if (ChatAiService* svc = GetChatAiService(); svc != nullptr && svc->new_chat != nullptr) {
            svc->new_chat();
        }
        return true;
    }

    if (cmd == "error") {
        ShowNotice(g_state.last_error.empty() ? "No recent error." : g_state.last_error);
        return true;
    }

    if (cmd == "status") {
        const uint64_t sid = ActiveSessionId();
        const size_t total = SessionMessageCount(sid);
        net::Service* net_svc = net::get();
        const char* net_str = (net_svc == nullptr)
            ? "disabled"
            : (net_svc->isOnline() ? "online" : "offline");

        ShowNotice(
            "Model: " + g_state.config.model +
            "\nURL: " + g_state.config.url +
            "\nKey: " + MaskApiKey(g_state.config.api_key) +
            "\nLimit: " + std::to_string(g_state.config.max_context_messages) +
            "\nAuto-title: " + std::string(g_state.config.auto_title ? "on" : "off") +
            "\nMessages: " + std::to_string(total) +
            "\nNetwork: " + net_str);
        return true;
    }

    if (cmd == "help") {
        ShowNotice(
            "/preset gemini | groq | openai | ollama\n"
            "/key <key | clear>\n"
            "/model <name>\n"
            "/url <endpoint>\n"
            "/limit <2-200>\n"
            "/title on | off\n"
            "/system <text | clear>\n"
            "/status  /error  /stop  /clear");
        return true;
    }

    return false;
}

// -----------------------------------------------------------------------------
// Callbacks Invoked by home.cpp via "chat_ai" Service
// -----------------------------------------------------------------------------

void OnAiReset() {
    if (!g_state.initialized) {
        return;
    }
    CancelActiveStream(false, false);
    g_state.history.clear();
}

void OnAiHistoryLoaded(
    const ChatMessageItem* items,
    size_t count,
    size_t /*start_index*/,
    size_t total_count) {
    if (!g_state.initialized) {
        return;
    }
    LoadConfig();

    g_state.history.clear();
    if (items != nullptr && count > 0) {
        const size_t keep = std::max<size_t>(g_state.config.max_context_messages, kRamHistoryFloor);
        const size_t begin = (count > keep) ? (count - keep) : 0;
        g_state.history.reserve(count - begin);
        for (size_t i = begin; i < count; ++i) {
            if (items[i].text != nullptr && items[i].text[0] != '\0') {
                g_state.history.push_back(HistoryEntry{items[i].is_ai, std::string(items[i].text)});
            }
        }
    }

    const uint64_t sid = ActiveSessionId();
    if (sid == 0) {
        g_state.last_opened_session_id = 0;
        g_state.next_reminder_milestone = kFirstReminderMilestone;
        return;
    }

    const bool newly_opened = (sid != g_state.last_opened_session_id);
    g_state.last_opened_session_id = sid;
    g_state.next_reminder_milestone = NextMilestoneAfter(total_count);

    if (newly_opened && total_count >= kFirstReminderMilestone) {
        ShowNotice(
            "Reminder: " + std::to_string(total_count) +
            " messages. Nayi chat start kar sakte ho.");
    }
}

void OnAiSend(const char* raw_message) {
    if (!g_state.initialized || raw_message == nullptr || raw_message[0] == '\0') {
        return;
    }
    LoadConfig();

    CancelActiveStream(false, false);

    const uint64_t session_id = ActiveSessionId();
    if (session_id != 0 && session_id != g_state.last_opened_session_id) {
        g_state.last_opened_session_id = session_id;
        g_state.next_reminder_milestone = kFirstReminderMilestone;
    }

    if (g_state.config.url.empty() || g_state.config.model.empty()) {
        ShowNotice("URL or model missing.");
        CheckLiveMilestoneReminder(session_id);
        return;
    }
    if (g_state.config.api_key.empty() && !IsLocalEndpoint(g_state.config.url)) {
        ShowNotice("API key missing.");
        CheckLiveMilestoneReminder(session_id);
        return;
    }

    net::Service* net_svc = net::get();
    if (net_svc == nullptr) {
        ShowNotice("Network unavailable.");
        CheckLiveMilestoneReminder(session_id);
        return;
    }
    if (!IsLocalEndpoint(g_state.config.url) && !net_svc->isOnline()) {
        ShowNotice("No internet.");
        ApplyFallbackTitle(session_id);
        CheckLiveMilestoneReminder(session_id);
        return;
    }

    ChatAiService* chat_ai = GetChatAiService();
    if (chat_ai == nullptr || chat_ai->begin_ai_message == nullptr) {
        return;
    }

    const std::string prompt(raw_message);
    g_state.history.push_back(HistoryEntry{false, prompt});
    TrimRamHistory();

    const uint64_t ui_id = chat_ai->begin_ai_message("...");
    if (ui_id == 0) {
        g_state.history.pop_back();
        return;
    }

    const uint64_t gen = ++g_state.chat_gen;
    ActiveStream& st = g_state.stream;
    st = ActiveStream{};
    st.phase = StreamPhase::Waiting;
    st.gen = gen;
    st.ui_msg_id = ui_id;
    st.session_id = session_id;
    st.user_prompt = prompt;

    net::Request req{};
    req.method = "POST";
    req.url = g_state.config.url;
    req.headers = BuildAuthHeaders(g_state.config, true);
    req.body = BuildChatPayload(g_state.config, g_state.history);
    req.stream = true;
    req.connect_timeout_ms = kChatConnectTimeoutMs;
    req.read_timeout_ms = 0;

    net::Callbacks cb{};
    cb.on_chunk = [gen](std::string_view chunk) {
        if (!g_state.initialized || g_state.stream.gen != gen || chunk.empty()) {
            return;
        }
        g_state.stream.sse_buffer.append(chunk.data(), chunk.size());
        FlushSseBuffer(g_state.stream, false);
    };

    cb.on_complete = [gen](net::Response res) {
        if (!g_state.initialized || g_state.stream.gen != gen) {
            return;
        }
        ActiveStream& cur = g_state.stream;
        cur.req_id = 0;
        FlushSseBuffer(cur, true);
        cur.pending_utf8.clear();

        if (res.cancelled) {
            if (!g_state.history.empty() && !g_state.history.back().is_ai) {
                g_state.history.pop_back();
            }
            CancelActiveStream(true, true);
            return;
        }

        if (res.ok() && cur.full_reply.empty()) {
            const std::string_view candidate =
                !res.body.empty() ? std::string_view(res.body)
                                  : std::string_view(cur.raw_fallback_buffer);
            std::string non_stream_reply;
            if (!candidate.empty() &&
                ExtractJsonString(candidate, {"choices", "0", "message", "content"}, non_stream_reply)) {
                cur.full_reply = std::move(non_stream_reply);
                cur.phase = StreamPhase::Streaming;
            }
        }

        std::string wrapped_error;
        if (res.ok() && cur.full_reply.empty()) {
            wrapped_error = cur.last_sse_error;
            if (wrapped_error.empty()) {
                wrapped_error = ExtractErrorDetail(res.body);
            }
            if (wrapped_error.empty()) {
                wrapped_error = ExtractErrorDetail(cur.raw_fallback_buffer);
            }
        }

        if (res.ok() && wrapped_error.empty()) {
            if (cur.phase == StreamPhase::Streaming && cur.displayed_bytes < cur.full_reply.size()) {
                cur.pending_save_and_title = true;
            } else {
                FinalizeCompletedReply();
            }
            return;
        }

        const uint64_t sid = cur.session_id;
        const bool had_partial = !TrimView(cur.full_reply).empty();
        const std::string fallback_body = cur.raw_fallback_buffer;
        const std::string sse_error = cur.last_sse_error;

        std::string detail;
        std::string err_text;
        if (!wrapped_error.empty()) {
            detail = "[HTTP " + std::to_string(res.status) + "] " + FlattenSnippet(wrapped_error, 220);
            err_text = "Request failed.";
        } else {
            err_text = FormatErrorMessage(res, fallback_body, sse_error, detail);
        }
        g_state.last_error = std::move(detail);

        if (!g_state.history.empty() && !g_state.history.back().is_ai) {
            g_state.history.pop_back();
        }

        if (had_partial) {
            CancelActiveStream(true, false);
            ShowNotice(err_text);
        } else {
            const uint64_t target_ui = cur.ui_msg_id;
            cur.ui_msg_id = 0;
            CancelActiveStream(false, false);
            if (ChatAiService* svc = GetChatAiService(); svc != nullptr && target_ui != 0) {
                if (svc->update_ai_message != nullptr) {
                    svc->update_ai_message(target_ui, err_text.c_str());
                }
                if (svc->finish_ai_message != nullptr) {
                    svc->finish_ai_message(target_ui, false);
                }
            }
        }

        ApplyFallbackTitle(sid);
        CheckLiveMilestoneReminder(sid);
    };

    const net::RequestId req_id = net_svc->send(req, std::move(cb));
    if (req_id == 0) {
        g_state.history.pop_back();
        g_state.last_error = "Failed to start network request.";
        st.ui_msg_id = 0;
        CancelActiveStream(false, false);
        if (chat_ai->update_ai_message != nullptr) {
            chat_ai->update_ai_message(ui_id, "Request failed.");
        }
        if (chat_ai->finish_ai_message != nullptr) {
            chat_ai->finish_ai_message(ui_id, false);
        }
        ApplyFallbackTitle(session_id);
        CheckLiveMilestoneReminder(session_id);
        return;
    }
    st.req_id = req_id;
}

void EnsureCallbacksBound() {
    if (g_state.callbacks_bound) {
        return;
    }
    ChatAiService* svc = GetChatAiService();
    if (svc == nullptr) {
        return;
    }
    if (svc->set_callbacks != nullptr) {
        svc->set_callbacks(&OnAiSend, &OnAiReset);
    }
    if (svc->set_command_interceptor != nullptr) {
        svc->set_command_interceptor(&OnCommandIntercept);
    }
    if (svc->set_history_loaded_callback != nullptr) {
        svc->set_history_loaded_callback(&OnAiHistoryLoaded);
    }
    g_state.callbacks_bound = true;
}

// -----------------------------------------------------------------------------
// "ai_config" Service Implementation (For Any Independent Settings / Key GUI)
// -----------------------------------------------------------------------------

void SvcCfgSetApiKey(const char* key) {
    if (key == nullptr) {
        return;
    }
    LoadConfig();
    g_state.config.api_key = std::string(TrimView(key));
    SaveConfig();
}

void SvcCfgClearApiKey() {
    LoadConfig();
    g_state.config.api_key.clear();
    SaveConfig();
}

bool SvcCfgHasApiKey() {
    LoadConfig();
    return !g_state.config.api_key.empty();
}

const char* SvcCfgGetMaskedKey() {
    LoadConfig();
    g_state.masked_key_cache = MaskApiKey(g_state.config.api_key);
    return g_state.masked_key_cache.c_str();
}

void SvcCfgSetUrl(const char* url) {
    if (url == nullptr) {
        return;
    }
    LoadConfig();
    g_state.config.url = NormalizeEndpointUrl(url);
    SaveConfig();
}

const char* SvcCfgGetUrl() {
    LoadConfig();
    return g_state.config.url.c_str();
}

void SvcCfgSetModel(const char* model) {
    if (model == nullptr) {
        return;
    }
    LoadConfig();
    g_state.config.model = std::string(TrimView(model));
    SaveConfig();
}

const char* SvcCfgGetModel() {
    LoadConfig();
    return g_state.config.model.c_str();
}

void SvcCfgSetSystemPrompt(const char* prompt) {
    LoadConfig();
    g_state.config.system_prompt = (prompt != nullptr) ? std::string(prompt) : std::string();
    SaveConfig();
}

const char* SvcCfgGetSystemPrompt() {
    LoadConfig();
    return g_state.config.system_prompt.c_str();
}

void SvcCfgSetContextLimit(uint32_t limit) {
    LoadConfig();
    g_state.config.max_context_messages = std::clamp(limit, kMinContextLimit, kMaxContextLimit);
    SaveConfig();
}

uint32_t SvcCfgGetContextLimit() {
    LoadConfig();
    return g_state.config.max_context_messages;
}

void SvcCfgSetAutoTitle(bool enabled) {
    LoadConfig();
    g_state.config.auto_title = enabled;
    SaveConfig();
}

bool SvcCfgGetAutoTitle() {
    LoadConfig();
    return g_state.config.auto_title;
}

bool SvcCfgApplyPreset(const char* preset) {
    if (preset == nullptr) {
        return false;
    }
    LoadConfig();
    return ApplyPresetName(preset);
}

AiConfigService g_ai_config_service{
    1,
    &SvcCfgSetApiKey,
    &SvcCfgClearApiKey,
    &SvcCfgHasApiKey,
    &SvcCfgGetMaskedKey,
    &SvcCfgSetUrl,
    &SvcCfgGetUrl,
    &SvcCfgSetModel,
    &SvcCfgGetModel,
    &SvcCfgSetSystemPrompt,
    &SvcCfgGetSystemPrompt,
    &SvcCfgSetContextLimit,
    &SvcCfgGetContextLimit,
    &SvcCfgSetAutoTitle,
    &SvcCfgGetAutoTitle,
    &SvcCfgApplyPreset
};

// -----------------------------------------------------------------------------
// Independent AI Chat Module (InitPriority = 140, RenderLayer = 0)
// -----------------------------------------------------------------------------

class AiChatModule final : public api::Module {
public:
    const char* name() const override { return "ai_chat"; }

    void onInit() override {
        g_state = AiState{};
        g_state.initialized = true;
        m_service_provided = false;
        LoadConfig();
        EnsureCallbacksBound();
        api::provide("ai_config", &g_ai_config_service);
        m_service_provided = true;
    }

    void onUpdate(float fallback_dt) override {
        if (!g_state.initialized) {
            return;
        }
        EnsureCallbacksBound();

        if (g_state.last_opened_session_id != 0 && ActiveSessionId() == 0) {
            g_state.last_opened_session_id = 0;
            g_state.next_reminder_milestone = kFirstReminderMilestone;
        }

        const Uint64 now_perf = SDL_GetPerformanceCounter();
        const Uint64 freq     = SDL_GetPerformanceFrequency();
        double dt = static_cast<double>(std::clamp(fallback_dt, 0.0f, 0.05f));
        if (g_state.last_frame_perf != 0 && now_perf > g_state.last_frame_perf && freq > 0) {
            const double measured =
                static_cast<double>(now_perf - g_state.last_frame_perf) / static_cast<double>(freq);
            if (measured > 0.0 && measured <= 0.12) {
                dt = std::clamp(measured, 0.0005, 0.05);
            }
        }
        g_state.last_frame_perf = now_perf;

        StepTypingPacing(dt);
    }

    void onPause(bool paused) override {
        if (!paused) {
            g_state.last_frame_perf = 0;
        }
    }

    void onShutdown() override {
        g_state.initialized = false;
        ++g_state.chat_gen;

        if (m_service_provided) {
            api::removeService("ai_config");
            m_service_provided = false;
        }

        if (net::Service* net_svc = net::get()) {
            if (g_state.stream.req_id != 0) {
                net_svc->cancel(g_state.stream.req_id);
            }
            for (const PendingTitleReq& req : g_state.title_reqs) {
                if (req.req_id != 0) {
                    net_svc->cancel(req.req_id);
                }
            }
        }
        g_state.title_reqs.clear();

        if (g_state.callbacks_bound) {
            if (ChatAiService* svc = GetChatAiService()) {
                if (svc->set_callbacks != nullptr) {
                    svc->set_callbacks(nullptr, nullptr);
                }
                if (svc->set_command_interceptor != nullptr) {
                    svc->set_command_interceptor(nullptr);
                }
                if (svc->set_history_loaded_callback != nullptr) {
                    svc->set_history_loaded_callback(nullptr);
                }
            }
            g_state.callbacks_bound = false;
        }

        g_state = AiState{};
    }

private:
    bool m_service_provided = false;
};

} // namespace

REGISTER_MODULE_EX(AiChatModule, 140, 0)
