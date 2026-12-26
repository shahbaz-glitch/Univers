#if !defined(__ANDROID__)
#error "ai.cpp targets Android only."
#endif

#include "api.h"
#include "net.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_system.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Exact POD contract matching action/home.cpp ("chat_ai" service)
using ChatAiSendFn  = void (*)(const char* message);
using ChatAiResetFn = void (*)();

struct ChatAiService {
    uint32_t version = 1;
    void (*set_callbacks)(ChatAiSendFn on_send, ChatAiResetFn on_reset) = nullptr;
    uint64_t (*begin_ai_message)(const char* initial_text) = nullptr;
    void (*update_ai_message)(uint64_t id, const char* text) = nullptr;
    void (*remove_ai_message)(uint64_t id) = nullptr;
};

namespace {

constexpr const char* kChatAiServiceName = "chat_ai";
constexpr const char* kConfigFileName    = "ai_config.txt";

constexpr const char* kDefaultUrl =
    "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions";
constexpr const char* kDefaultModel = "gemini-2.5-flash";

constexpr size_t kMaxHistoryMessages = 20;          // 10 user + 10 assistant turns
constexpr size_t kMaxNonSseBuffer    = 2u * 1024u * 1024u;
constexpr int kMaxJsonDepth          = 64;
constexpr int kConnectTimeoutMs      = 15000;
constexpr int kStreamReadTimeoutMs   = 60000;

struct ChatMessage {
    std::string role;
    std::string content;
};

struct AiConfig {
    std::string url   = kDefaultUrl;
    std::string key;
    std::string model = kDefaultModel;
    std::string system_prompt;
};

struct AiState {
    AiConfig config;
    std::vector<ChatMessage> history;

    net::RequestId active_req_id = 0;
    uint64_t active_ui_id        = 0;
    uint64_t generation          = 1;

    std::string sse_buffer;
    std::string non_sse_buffer;
    std::string reply_buffer;
    bool saw_sse = false;
};

AiState& State() {
    static AiState st;
    return st;
}

ChatAiService* GetChatAi() {
    auto* svc = api::get<ChatAiService>(kChatAiServiceName);
    return (svc != nullptr && svc->version == 1) ? svc : nullptr;
}

void ShowInfoMessage(const std::string& text) {
    if (ChatAiService* chat = GetChatAi(); chat != nullptr && chat->begin_ai_message != nullptr) {
        (void)chat->begin_ai_message(text.c_str());
    }
}

// -----------------------------------------------------------------------------
// String Helpers
// -----------------------------------------------------------------------------

std::string_view Trim(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

std::string ToLower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

bool ContainsIgnoreCase(std::string_view haystack, std::string_view needle) {
    if (needle.empty() || needle.size() > haystack.size()) {
        return false;
    }
    const std::string h = ToLower(haystack);
    const std::string n = ToLower(needle);
    return h.find(n) != std::string::npos;
}

std::string MaskKey(std::string_view key) {
    if (key.empty()) {
        return "(not set)";
    }
    if (key.size() <= 8) {
        return "****";
    }
    return std::string(key.substr(0, 4)) + "..." + std::string(key.substr(key.size() - 4));
}

bool LooksLikeCloudHost(std::string_view url) {
    return ContainsIgnoreCase(url, "googleapis.com") ||
           ContainsIgnoreCase(url, "groq.com") ||
           ContainsIgnoreCase(url, "openai.com") ||
           ContainsIgnoreCase(url, "openrouter.ai");
}

// -----------------------------------------------------------------------------
// Private Internal Storage Config (key=value, atomic write)
// -----------------------------------------------------------------------------

std::string EscapeConfigValue(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        if (ch == '\\') {
            out += "\\\\";
        } else if (ch == '\n') {
            out += "\\n";
        } else if (ch == '\r') {
            out += "\\r";
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

std::string UnescapeConfigValue(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char next = s[++i];
            if (next == 'n') {
                out.push_back('\n');
            } else if (next == 'r') {
                out.push_back('\r');
            } else {
                out.push_back(next);
            }
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string GetConfigPath() {
    const char* dir = SDL_GetAndroidInternalStoragePath();
    if (dir == nullptr || dir[0] == '\0') {
        return {};
    }
    std::string path(dir);
    if (path.back() != '/') {
        path.push_back('/');
    }
    path += kConfigFileName;
    return path;
}

void LoadConfig(AiConfig& cfg) {
    const std::string path = GetConfigPath();
    if (path.empty()) {
        return;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) {
            continue;
        }
        const std::string_view k(line.data(), eq);
        const std::string v = UnescapeConfigValue(
            std::string_view(line.data() + eq + 1, line.size() - eq - 1));
        if (k == "url" && !v.empty()) {
            cfg.url = v;
        } else if (k == "key") {
            cfg.key = v;
        } else if (k == "model" && !v.empty()) {
            cfg.model = v;
        } else if (k == "system") {
            cfg.system_prompt = v;
        }
    }
}

bool SaveConfig(const AiConfig& cfg) {
    const std::string path = GetConfigPath();
    if (path.empty()) {
        return false;
    }
    const std::string tmp_path = path + ".tmp";
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        out << "url="    << EscapeConfigValue(cfg.url)           << '\n'
            << "key="    << EscapeConfigValue(cfg.key)           << '\n'
            << "model="  << EscapeConfigValue(cfg.model)         << '\n'
            << "system=" << EscapeConfigValue(cfg.system_prompt) << '\n';
        out.flush();
        if (!out.good()) {
            return false;
        }
    }
    if (std::rename(tmp_path.c_str(), path.c_str()) != 0) {
        std::remove(path.c_str());
        if (std::rename(tmp_path.c_str(), path.c_str()) != 0) {
            std::remove(tmp_path.c_str());
            return false;
        }
    }
    return true;
}

// -----------------------------------------------------------------------------
// Minimal Dependency-Free JSON Encoder / Decoder (UTF-8 + Surrogate Pairs)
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
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void AppendUtf8(std::string& out, uint32_t cp) {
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

bool ParseHex4(std::string_view s, size_t pos, uint32_t& out) {
    if (pos + 4 > s.size()) {
        return false;
    }
    uint32_t val = 0;
    for (size_t i = 0; i < 4; ++i) {
        const char ch = s[pos + i];
        uint32_t digit = 0;
        if (ch >= '0' && ch <= '9') {
            digit = static_cast<uint32_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            digit = 10u + static_cast<uint32_t>(ch - 'a');
        } else if (ch >= 'A' && ch <= 'F') {
            digit = 10u + static_cast<uint32_t>(ch - 'A');
        } else {
            return false;
        }
        val = (val << 4) | digit;
    }
    out = val;
    return true;
}

void SkipWs(std::string_view s, size_t& pos) noexcept {
    while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) {
        ++pos;
    }
}

bool ParseJsonString(std::string_view s, size_t& pos, std::string& out) {
    SkipWs(s, pos);
    if (pos >= s.size() || s[pos] != '"') {
        return false;
    }
    ++pos;
    out.clear();
    while (pos < s.size()) {
        const char ch = s[pos++];
        if (ch == '"') {
            return true;
        }
        if (ch != '\\') {
            out.push_back(ch);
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
                uint32_t u1 = 0;
                if (!ParseHex4(s, pos, u1)) {
                    return false;
                }
                pos += 4;
                if (u1 >= 0xD800u && u1 <= 0xDBFFu &&
                    pos + 6 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                    uint32_t u2 = 0;
                    if (ParseHex4(s, pos + 2, u2) && u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                        pos += 6;
                        const uint32_t cp = 0x10000u + ((u1 - 0xD800u) << 10) + (u2 - 0xDC00u);
                        AppendUtf8(out, cp);
                        break;
                    }
                }
                AppendUtf8(out, u1);
                break;
            }
            default:
                out.push_back(esc);
                break;
        }
    }
    return false;
}

bool SkipJsonValue(std::string_view s, size_t& pos, int depth) {
    if (depth > kMaxJsonDepth) {
        return false;
    }
    SkipWs(s, pos);
    if (pos >= s.size()) {
        return false;
    }
    const char ch = s[pos];
    if (ch == '"') {
        std::string dummy;
        return ParseJsonString(s, pos, dummy);
    }
    if (ch == '{') {
        ++pos;
        SkipWs(s, pos);
        if (pos < s.size() && s[pos] == '}') {
            ++pos;
            return true;
        }
        while (pos < s.size()) {
            std::string key;
            if (!ParseJsonString(s, pos, key)) {
                return false;
            }
            SkipWs(s, pos);
            if (pos >= s.size() || s[pos] != ':') {
                return false;
            }
            ++pos;
            if (!SkipJsonValue(s, pos, depth + 1)) {
                return false;
            }
            SkipWs(s, pos);
            if (pos >= s.size()) {
                return false;
            }
            if (s[pos] == '}') {
                ++pos;
                return true;
            }
            if (s[pos] != ',') {
                return false;
            }
            ++pos;
        }
        return false;
    }
    if (ch == '[') {
        ++pos;
        SkipWs(s, pos);
        if (pos < s.size() && s[pos] == ']') {
            ++pos;
            return true;
        }
        while (pos < s.size()) {
            if (!SkipJsonValue(s, pos, depth + 1)) {
                return false;
            }
            SkipWs(s, pos);
            if (pos >= s.size()) {
                return false;
            }
            if (s[pos] == ']') {
                ++pos;
                return true;
            }
            if (s[pos] != ',') {
                return false;
            }
            ++pos;
        }
        return false;
    }
    while (pos < s.size()) {
        const char c = s[pos];
        if (c == ',' || c == '}' || c == ']' || std::isspace(static_cast<unsigned char>(c))) {
            break;
        }
        ++pos;
    }
    return true;
}

bool FindObjectField(std::string_view obj, std::string_view target, std::string_view& out_val) {
    size_t pos = 0;
    SkipWs(obj, pos);
    if (pos >= obj.size() || obj[pos] != '{') {
        return false;
    }
    ++pos;
    SkipWs(obj, pos);
    if (pos < obj.size() && obj[pos] == '}') {
        return false;
    }
    std::string key;
    while (pos < obj.size()) {
        if (!ParseJsonString(obj, pos, key)) {
            return false;
        }
        SkipWs(obj, pos);
        if (pos >= obj.size() || obj[pos] != ':') {
            return false;
        }
        ++pos;
        SkipWs(obj, pos);
        const size_t val_start = pos;
        if (!SkipJsonValue(obj, pos, 0)) {
            return false;
        }
        if (key == target) {
            out_val = obj.substr(val_start, pos - val_start);
            return true;
        }
        SkipWs(obj, pos);
        if (pos >= obj.size() || obj[pos] == '}') {
            return false;
        }
        if (obj[pos] != ',') {
            return false;
        }
        ++pos;
    }
    return false;
}

bool GetFirstArrayElement(std::string_view arr, std::string_view& out_elem) {
    size_t pos = 0;
    SkipWs(arr, pos);
    if (pos >= arr.size() || arr[pos] != '[') {
        return false;
    }
    ++pos;
    SkipWs(arr, pos);
    if (pos >= arr.size() || arr[pos] == ']') {
        return false;
    }
    const size_t start = pos;
    if (!SkipJsonValue(arr, pos, 0)) {
        return false;
    }
    out_elem = arr.substr(start, pos - start);
    return true;
}

bool ExtractChoiceContent(std::string_view json, std::string_view container_key, std::string& out) {
    std::string_view choices;
    std::string_view first;
    std::string_view container;
    std::string_view content;
    if (!FindObjectField(json, "choices", choices) ||
        !GetFirstArrayElement(choices, first) ||
        !FindObjectField(first, container_key, container) ||
        !FindObjectField(container, "content", content)) {
        return false;
    }
    size_t pos = 0;
    return ParseJsonString(content, pos, out);
}

std::string ExtractErrorMessage(std::string_view body) {
    std::string_view err_val;
    std::string msg;
    if (FindObjectField(body, "error", err_val)) {
        size_t pos = 0;
        if (ParseJsonString(err_val, pos, msg) && !msg.empty()) {
            return msg;
        }
        std::string_view msg_val;
        if (FindObjectField(err_val, "message", msg_val)) {
            pos = 0;
            if (ParseJsonString(msg_val, pos, msg) && !msg.empty()) {
                return msg;
            }
        }
    }
    std::string_view msg_val;
    if (FindObjectField(body, "message", msg_val)) {
        size_t pos = 0;
        if (ParseJsonString(msg_val, pos, msg) && !msg.empty()) {
            return msg;
        }
    }
    const std::string_view trimmed = Trim(body);
    if (trimmed.size() > 240) {
        return std::string(trimmed.substr(0, 240)) + "...";
    }
    return std::string(trimmed);
}

std::string BuildRequestJson(const AiConfig& cfg, const std::vector<ChatMessage>& history) {
    std::string body;
    body.reserve(512);
    body += "{\"model\":";
    AppendJsonEscaped(body, cfg.model);
    body += ",\"stream\":true,\"messages\":[";

    bool first = true;
    auto append_msg = [&](std::string_view role, std::string_view content) {
        if (!first) {
            body.push_back(',');
        }
        first = false;
        body += "{\"role\":";
        AppendJsonEscaped(body, role);
        body += ",\"content\":";
        AppendJsonEscaped(body, content);
        body.push_back('}');
    };

    if (!cfg.system_prompt.empty()) {
        append_msg("system", cfg.system_prompt);
    }
    for (const ChatMessage& m : history) {
        append_msg(m.role, m.content);
    }

    body += "]}";
    return body;
}

// -----------------------------------------------------------------------------
// Streaming & Request Lifecycle
// -----------------------------------------------------------------------------

void CancelActiveRequest(bool remove_empty_ui_block) {
    AiState& st = State();
    ++st.generation;

    if (st.active_req_id != 0) {
        if (net::Service* http = net::get()) {
            http->cancel(st.active_req_id);
        }
        st.active_req_id = 0;
    }

    if (remove_empty_ui_block && st.active_ui_id != 0 && st.reply_buffer.empty()) {
        if (ChatAiService* chat = GetChatAi();
            chat != nullptr && chat->remove_ai_message != nullptr) {
            chat->remove_ai_message(st.active_ui_id);
        }
    }

    st.active_ui_id = 0;
    st.sse_buffer.clear();
    st.non_sse_buffer.clear();
    st.reply_buffer.clear();
    st.saw_sse = false;
}

void TrimHistory(std::vector<ChatMessage>& history) {
    if (history.size() > kMaxHistoryMessages) {
        history.erase(
            history.begin(),
            history.begin() + static_cast<std::ptrdiff_t>(history.size() - kMaxHistoryMessages));
    }
}

void ProcessStreamLine(AiState& st, std::string_view raw_line, bool& updated) {
    if (!raw_line.empty() && raw_line.back() == '\r') {
        raw_line.remove_suffix(1);
    }
    if (raw_line.empty()) {
        return;
    }

    constexpr std::string_view kDataPrefix = "data:";
    if (raw_line.size() >= kDataPrefix.size() &&
        raw_line.substr(0, kDataPrefix.size()) == kDataPrefix) {
        st.saw_sse = true;
        const std::string_view payload = Trim(raw_line.substr(kDataPrefix.size()));
        if (payload.empty() || payload == "[DONE]") {
            return;
        }
        std::string delta;
        if (ExtractChoiceContent(payload, "delta", delta) && !delta.empty()) {
            st.reply_buffer += delta;
            updated = true;
        } else if (st.reply_buffer.empty() &&
                   ExtractChoiceContent(payload, "message", delta) && !delta.empty()) {
            st.reply_buffer += delta;
            updated = true;
        }
        return;
    }

    // Ignore SSE comments/event/id/retry lines; keep raw JSON fallback if server ignores stream:true
    if (!st.saw_sse && st.non_sse_buffer.size() + raw_line.size() < kMaxNonSseBuffer) {
        st.non_sse_buffer.append(raw_line.data(), raw_line.size());
        st.non_sse_buffer.push_back('\n');
    }
}

void HandleChunk(uint64_t gen, std::string_view chunk) {
    AiState& st = State();
    if (gen != st.generation || st.active_ui_id == 0) {
        return;
    }

    st.sse_buffer.append(chunk.data(), chunk.size());

    bool updated = false;
    size_t start = 0;
    while (start < st.sse_buffer.size()) {
        const size_t nl = st.sse_buffer.find('\n', start);
        if (nl == std::string::npos) {
            break;
        }
        ProcessStreamLine(
            st, std::string_view(st.sse_buffer.data() + start, nl - start), updated);
        start = nl + 1;
    }
    if (start > 0) {
        st.sse_buffer.erase(0, start);
    }

    if (updated) {
        if (ChatAiService* chat = GetChatAi();
            chat != nullptr && chat->update_ai_message != nullptr) {
            chat->update_ai_message(st.active_ui_id, st.reply_buffer.c_str());
        }
    }
}

void HandleComplete(uint64_t gen, net::Response res) {
    AiState& st = State();
    if (gen != st.generation) {
        return;
    }

    const uint64_t ui_id = st.active_ui_id;
    st.active_req_id = 0;

    if (!st.sse_buffer.empty()) {
        bool updated = false;
        ProcessStreamLine(st, st.sse_buffer, updated);
        st.sse_buffer.clear();
    }

    if (res.ok() && !st.saw_sse && st.reply_buffer.empty()) {
        const std::string_view raw = !st.non_sse_buffer.empty()
            ? std::string_view(st.non_sse_buffer)
            : std::string_view(res.body);
        std::string full;
        if (ExtractChoiceContent(raw, "message", full)) {
            st.reply_buffer = std::move(full);
        }
    }

    ChatAiService* chat = GetChatAi();
    if (res.ok()) {
        if (!st.reply_buffer.empty()) {
            st.history.push_back(ChatMessage{"assistant", st.reply_buffer});
            TrimHistory(st.history);
            if (chat != nullptr && ui_id != 0 && chat->update_ai_message != nullptr) {
                chat->update_ai_message(ui_id, st.reply_buffer.c_str());
            }
        } else {
            if (!st.history.empty() && st.history.back().role == "user") {
                st.history.pop_back();
            }
            if (chat != nullptr && ui_id != 0 && chat->update_ai_message != nullptr) {
                chat->update_ai_message(ui_id, "(Empty response from AI)");
            }
        }
    } else if (!res.cancelled) {
        if (!st.history.empty() && st.history.back().role == "user") {
            st.history.pop_back();
        }
        std::string err = "Error";
        if (res.status > 0) {
            err += " (" + std::to_string(res.status) + ")";
        }
        const std::string detail = !res.body.empty()
            ? ExtractErrorMessage(res.body)
            : res.error;
        if (!detail.empty()) {
            err += ": " + detail;
        }
        if (chat != nullptr && ui_id != 0 && chat->update_ai_message != nullptr) {
            chat->update_ai_message(ui_id, err.c_str());
        }
    }

    st.active_ui_id = 0;
    st.non_sse_buffer.clear();
    st.reply_buffer.clear();
    st.saw_sse = false;
}

// -----------------------------------------------------------------------------
// Slash Commands (/preset, /key, /url, /model, /system, /status, /stop, /clear)
// -----------------------------------------------------------------------------

bool ApplyPreset(AiConfig& cfg, std::string_view name) {
    const std::string p = ToLower(Trim(name));
    if (p == "gemini") {
        cfg.url   = "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions";
        cfg.model = "gemini-2.5-flash";
        return true;
    }
    if (p == "groq") {
        cfg.url   = "https://api.groq.com/openai/v1/chat/completions";
        cfg.model = "llama-3.3-70b-versatile";
        return true;
    }
    if (p == "openrouter") {
        cfg.url   = "https://openrouter.ai/api/v1/chat/completions";
        cfg.model = "openrouter/auto";
        return true;
    }
    if (p == "openai") {
        cfg.url   = "https://api.openai.com/v1/chat/completions";
        cfg.model = "gpt-4o-mini";
        return true;
    }
    if (p == "ollama") {
        cfg.url   = "http://192.168.1.5:11434/v1/chat/completions";
        cfg.model = "llama3.2";
        return true;
    }
    return false;
}

bool HandleCommand(std::string_view input) {
    if (input.empty() || input.front() != '/') {
        return false;
    }

    size_t sp = 0;
    while (sp < input.size() && !std::isspace(static_cast<unsigned char>(input[sp]))) {
        ++sp;
    }
    const std::string cmd = ToLower(input.substr(0, sp));
    const std::string_view arg = Trim(input.substr(sp));

    AiState& st = State();

    if (cmd == "/help") {
        ShowInfoMessage(
            "Commands:\n"
            "/preset gemini | groq | openrouter | openai | ollama\n"
            "/key <api_key>\n"
            "/url <endpoint_url>\n"
            "/model <model_name>\n"
            "/system <prompt | clear>\n"
            "/status\n"
            "/stop\n"
            "/clear");
        return true;
    }

    if (cmd == "/status") {
        const net::Service* http = net::get();
        const char* net_status = (http == nullptr) ? "unavailable" : (http->isOnline() ? "online" : "offline");
        std::string out =
            "AI Status:\n"
            "URL: " + st.config.url + "\n"
            "Model: " + st.config.model + "\n"
            "Key: " + MaskKey(st.config.key) + "\n"
            "Network: " + net_status;
        if (!st.config.system_prompt.empty()) {
            out += "\nSystem: " + st.config.system_prompt;
        }
        ShowInfoMessage(out);
        return true;
    }

    if (cmd == "/stop") {
        if (st.active_req_id != 0) {
            CancelActiveRequest(true);
            ShowInfoMessage("Stopped.");
        } else {
            ShowInfoMessage("No active request.");
        }
        return true;
    }

    if (cmd == "/clear") {
        CancelActiveRequest(true);
        st.history.clear();
        ShowInfoMessage("AI memory cleared.");
        return true;
    }

    if (cmd == "/preset") {
        if (!ApplyPreset(st.config, arg)) {
            ShowInfoMessage("Unknown preset. Use: gemini, groq, openrouter, openai, ollama");
            return true;
        }
        const bool saved = SaveConfig(st.config);
        std::string msg = "Preset set.\nURL: " + st.config.url + "\nModel: " + st.config.model;
        if (ToLower(arg) == "ollama") {
            msg += "\nTip: Replace 192.168.1.5 with your laptop IP using /url.";
        } else if (st.config.key.empty()) {
            msg += "\nNow set your key with: /key <api_key>";
        }
        if (!saved) {
            msg += "\n(Warning: could not save to storage.)";
        }
        ShowInfoMessage(msg);
        return true;
    }

    if (cmd == "/key") {
        if (arg.empty()) {
            ShowInfoMessage("Usage: /key <api_key>  (or /key clear)");
            return true;
        }
        if (ToLower(arg) == "clear") {
            st.config.key.clear();
            (void)SaveConfig(st.config);
            ShowInfoMessage("API key cleared.");
            return true;
        }
        st.config.key = std::string(arg);
        const bool saved = SaveConfig(st.config);
        std::string msg = "API key saved (" + MaskKey(st.config.key) + ").";
        msg += "\nPull up from bottom to start a fresh chat and hide the key bubble.";
        if (!saved) {
            msg += "\n(Warning: could not save to storage.)";
        }
        ShowInfoMessage(msg);
        return true;
    }

    if (cmd == "/url") {
        if (arg.empty()) {
            ShowInfoMessage("Usage: /url https://...");
            return true;
        }
        st.config.url = std::string(arg);
        const bool saved = SaveConfig(st.config);
        ShowInfoMessage(saved ? ("URL saved: " + st.config.url) : "URL updated (save failed).");
        return true;
    }

    if (cmd == "/model") {
        if (arg.empty()) {
            ShowInfoMessage("Usage: /model <model_name>");
            return true;
        }
        st.config.model = std::string(arg);
        const bool saved = SaveConfig(st.config);
        ShowInfoMessage(saved ? ("Model saved: " + st.config.model) : "Model updated (save failed).");
        return true;
    }

    if (cmd == "/system") {
        if (arg.empty() || ToLower(arg) == "clear") {
            st.config.system_prompt.clear();
            (void)SaveConfig(st.config);
            ShowInfoMessage("System prompt cleared.");
            return true;
        }
        st.config.system_prompt = std::string(arg);
        const bool saved = SaveConfig(st.config);
        ShowInfoMessage(saved ? "System prompt saved." : "System prompt updated (save failed).");
        return true;
    }

    ShowInfoMessage("Unknown command. Type /help to see commands.");
    return true;
}

// -----------------------------------------------------------------------------
// ChatAiService Callbacks (Main Thread)
// -----------------------------------------------------------------------------

void OnChatSend(const char* raw_message) {
    if (raw_message == nullptr) {
        return;
    }
    const std::string_view trimmed = Trim(raw_message);
    if (trimmed.empty()) {
        return;
    }

    if (HandleCommand(trimmed)) {
        return;
    }

    AiState& st = State();
    if (st.config.url.empty() || st.config.model.empty()) {
        ShowInfoMessage("AI not configured. Type /preset gemini and /key <api_key>.");
        return;
    }
    if (st.config.key.empty() && LooksLikeCloudHost(st.config.url)) {
        ShowInfoMessage("API key missing. Set it with: /key <api_key>");
        return;
    }

    net::Service* http = net::get();
    if (http == nullptr) {
        ShowInfoMessage("Network service is unavailable.");
        return;
    }
    if (!http->isOnline()) {
        ShowInfoMessage("No internet connection.");
        return;
    }

    ChatAiService* chat = GetChatAi();
    if (chat == nullptr || chat->begin_ai_message == nullptr) {
        return;
    }

    // Cancel any previous in-flight reply before starting a new one.
    if (st.active_req_id != 0) {
        CancelActiveRequest(true);
    }

    st.history.push_back(ChatMessage{"user", std::string(trimmed)});
    TrimHistory(st.history);

    const uint64_t ui_id = chat->begin_ai_message("...");
    if (ui_id == 0) {
        st.history.pop_back();
        return;
    }

    net::Request req{};
    req.method = "POST";
    req.url = st.config.url;
    req.body = BuildRequestJson(st.config, st.history);
    req.stream = true;
    req.connect_timeout_ms = kConnectTimeoutMs;
    req.read_timeout_ms = kStreamReadTimeoutMs;
    req.headers.emplace_back("Content-Type", "application/json; charset=utf-8");
    req.headers.emplace_back("Accept", "text/event-stream");
    if (!st.config.key.empty()) {
        req.headers.emplace_back("Authorization", "Bearer " + st.config.key);
    }

    const uint64_t gen = ++st.generation;
    st.active_ui_id = ui_id;
    st.sse_buffer.clear();
    st.non_sse_buffer.clear();
    st.reply_buffer.clear();
    st.saw_sse = false;

    net::Callbacks cb{};
    cb.on_chunk = [gen](std::string_view chunk) { HandleChunk(gen, chunk); };
    cb.on_complete = [gen](net::Response res) { HandleComplete(gen, std::move(res)); };

    const net::RequestId req_id = http->send(req, std::move(cb));
    if (req_id == 0) {
        st.history.pop_back();
        st.active_ui_id = 0;
        if (chat->update_ai_message != nullptr) {
            chat->update_ai_message(ui_id, "Failed to start network request.");
        }
        return;
    }

    st.active_req_id = req_id;
}

void OnChatReset() {
    CancelActiveRequest(false);
    State().history.clear();
}

// -----------------------------------------------------------------------------
// Plug-in Module (InitPriority = 110: after net=-20 and chat=100)
// -----------------------------------------------------------------------------

class AiChatModule final : public api::Module {
public:
    const char* name() const override { return "ai_chat"; }

    void onInit() override {
        State() = AiState{};
        LoadConfig(State().config);

        if (ChatAiService* chat = GetChatAi();
            chat != nullptr && chat->set_callbacks != nullptr) {
            chat->set_callbacks(&OnChatSend, &OnChatReset);
            m_bound = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "AI: chat module ready.");
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "AI: chat_ai service not found (update action/home.cpp).");
        }
    }

    void onShutdown() override {
        CancelActiveRequest(false);
        if (m_bound) {
            if (ChatAiService* chat = GetChatAi();
                chat != nullptr && chat->set_callbacks != nullptr) {
                chat->set_callbacks(nullptr, nullptr);
            }
            m_bound = false;
        }
        State() = AiState{};
    }

private:
    bool m_bound = false;
};

} // namespace

REGISTER_MODULE_EX(AiChatModule, 110, 0)
