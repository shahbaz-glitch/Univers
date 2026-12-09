#include <SDL3/SDL.h>
#include <SDL3/SDL_filesystem.h>

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/FileInterface.h>
#include <RmlUi/Core/Log.h>
#include <RmlUi/Debugger.h>

#include "RmlUi_Platform_SDL.h"
#include "api.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr const char* kUiDirectory    = "ui";
constexpr const char* kFontsDirectory = "fonts";
constexpr const char* kContextName    = "main";

// -----------------------------------------------------------------------------
// Startup Diagnostic Capture (Auto-Opens Visual Debugger Only on Errors)
// -----------------------------------------------------------------------------

bool g_startup_check_active = false;
std::vector<std::string> g_startup_issues;

void RecordStartupIssue(std::string issue) {
    if (!g_startup_check_active || issue.empty()) {
        return;
    }
    constexpr size_t kMaxIssues = 64;
    if (g_startup_issues.size() < kMaxIssues) {
        g_startup_issues.push_back(std::move(issue));
    }
}

// -----------------------------------------------------------------------------
// Minimal SDL3 System Interface (Keyboard Decoupled to core/keyboard.cpp)
// -----------------------------------------------------------------------------

class MinimalSystemInterface_SDL final : public SystemInterface_SDL {
public:
    explicit MinimalSystemInterface_SDL(SDL_Window* window)
        : SystemInterface_SDL(window) {}

    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override {
        if (g_startup_check_active &&
            (type == Rml::Log::LT_ERROR || type == Rml::Log::LT_ASSERT)) {
            RecordStartupIssue(std::string(message.c_str(), message.size()));
        }
        return SystemInterface_SDL::LogMessage(type, message);
    }

    // Handled independently by core/keyboard.cpp
    void ActivateKeyboard(Rml::Vector2f /*caret_position*/, float /*line_height*/) override {}
    void DeactivateKeyboard() override {}
};

// -----------------------------------------------------------------------------
// SDL3 Asset / File Interface
// -----------------------------------------------------------------------------

class SDLFileInterface final : public Rml::FileInterface {
private:
    static SDL_IOStream* ToStream(Rml::FileHandle file) {
        return reinterpret_cast<SDL_IOStream*>(file);
    }

public:
    Rml::FileHandle Open(const Rml::String& path) override {
        SDL_IOStream* stream = SDL_IOFromFile(path.c_str(), "rb");
        if (stream == nullptr) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "RmlUi: unable to open '%s': %s",
                        path.c_str(), SDL_GetError());
            SDL_ClearError();
            return 0;
        }
        return reinterpret_cast<Rml::FileHandle>(stream);
    }

    void Close(Rml::FileHandle file) override {
        if (file != 0) {
            SDL_CloseIO(ToStream(file));
        }
    }

    size_t Read(void* buffer, size_t size, Rml::FileHandle file) override {
        if (file == 0 || buffer == nullptr || size == 0) {
            return 0;
        }
        return SDL_ReadIO(ToStream(file), buffer, size);
    }

    bool Seek(Rml::FileHandle file, long offset, int origin) override {
        if (file == 0) {
            return false;
        }
        SDL_IOWhence whence;
        switch (origin) {
            case SEEK_SET: whence = SDL_IO_SEEK_SET; break;
            case SEEK_CUR: whence = SDL_IO_SEEK_CUR; break;
            case SEEK_END: whence = SDL_IO_SEEK_END; break;
            default: return false;
        }
        return SDL_SeekIO(ToStream(file), static_cast<Sint64>(offset), whence) >= 0;
    }

    size_t Tell(Rml::FileHandle file) override {
        if (file == 0) {
            return 0;
        }
        const Sint64 pos = SDL_TellIO(ToStream(file));
        return pos >= 0 ? static_cast<size_t>(pos) : 0;
    }
};

// -----------------------------------------------------------------------------
// Asset Discovery Helpers (Zero Hardcoded File Names)
// -----------------------------------------------------------------------------

std::string NormalizeSlashes(std::string path) {
    for (char& ch : path) {
        if (ch == '\\') {
            ch = '/';
        }
    }
    return path;
}

bool StartsWith(const std::string& str, const std::string& prefix) {
    return str.size() >= prefix.size() &&
           str.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWithCaseInsensitive(const std::string& path, const char* ext) {
    const size_t ext_len = std::char_traits<char>::length(ext);
    if (path.size() < ext_len) {
        return false;
    }
    const size_t offset = path.size() - ext_len;
    for (size_t i = 0; i < ext_len; ++i) {
        if (std::tolower(static_cast<unsigned char>(path[offset + i])) !=
            std::tolower(static_cast<unsigned char>(ext[i]))) {
            return false;
        }
    }
    return true;
}

std::string ResolveAssetPath(const char* dir, const char* discovered) {
    if (discovered == nullptr || discovered[0] == '\0') {
        return {};
    }
    std::string path = NormalizeSlashes(discovered);
    while (StartsWith(path, "./")) {
        path.erase(0, 2);
    }
    const std::string prefix = std::string(dir) + "/";
    if ((!path.empty() && path[0] == '/') || StartsWith(path, prefix)) {
        return path;
    }
    return prefix + path;
}

std::vector<std::string> DiscoverFiles(const char* dir, const char* pattern, const char* ext) {
    std::vector<std::string> results;
    int count = 0;
    char** list = SDL_GlobDirectory(dir, pattern, SDL_GLOB_CASEINSENSITIVE, &count);
    if (list == nullptr) {
        SDL_ClearError();
        return results;
    }

    results.reserve(count > 0 ? static_cast<size_t>(count) : 0);
    for (int i = 0; i < count; ++i) {
        if (list[i] == nullptr) {
            continue;
        }
        std::string full = ResolveAssetPath(dir, list[i]);
        if (!full.empty() && EndsWithCaseInsensitive(full, ext)) {
            results.push_back(std::move(full));
        }
    }
    SDL_free(list);

    std::sort(results.begin(), results.end());
    results.erase(std::unique(results.begin(), results.end()), results.end());
    return results;
}

void AutoLoadFonts() {
    std::vector<std::string> fonts = DiscoverFiles(kFontsDirectory, "*.ttf", ".ttf");
    std::vector<std::string> otfs  = DiscoverFiles(kFontsDirectory, "*.otf", ".otf");
    fonts.insert(fonts.end(),
                 std::make_move_iterator(otfs.begin()),
                 std::make_move_iterator(otfs.end()));

    std::sort(fonts.begin(), fonts.end());
    fonts.erase(std::unique(fonts.begin(), fonts.end()), fonts.end());

    size_t loaded = 0;
    for (const std::string& path : fonts) {
        if (Rml::LoadFontFace(path.c_str())) {
            ++loaded;
        } else {
            RecordStartupIssue("Failed to load font: " + path);
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "RmlUi: failed to load font '%s'.", path.c_str());
        }
    }

    if (!fonts.empty()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "RmlUi: loaded %zu/%zu font(s).", loaded, fonts.size());
    }
}

void AutoLoadDocuments(Rml::Context* context) {
    if (context == nullptr) {
        return;
    }

    const std::vector<std::string> rml_files = DiscoverFiles(kUiDirectory, "*.rml", ".rml");
    if (rml_files.empty()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "RmlUi: no .rml files in '%s'; starting with empty context.", kUiDirectory);
        return;
    }

    Rml::ElementDocument* first_doc = nullptr;
    size_t loaded = 0;

    for (const std::string& path : rml_files) {
        Rml::ElementDocument* doc = context->LoadDocument(path.c_str());
        if (doc == nullptr) {
            RecordStartupIssue("Failed to load RML: " + path);
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "RmlUi: failed to load '%s'.", path.c_str());
            continue;
        }
        doc->Hide();
        if (first_doc == nullptr) {
            first_doc = doc;
        }
        ++loaded;
    }

    if (first_doc != nullptr) {
        first_doc->Show();
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "RmlUi: loaded %zu/%zu screen(s).", loaded, rml_files.size());
}

// -----------------------------------------------------------------------------
// Multi-Touch Tracking (UI Hit-Test vs 3D Pass-Through)
// -----------------------------------------------------------------------------

struct TouchKey {
    SDL_TouchID touch_id{};
    SDL_FingerID finger_id{};
    bool operator==(const TouchKey&) const = default;
};

struct TouchKeyHash {
    size_t operator()(const TouchKey& k) const noexcept {
        const size_t h1 = std::hash<SDL_TouchID>{}(k.touch_id);
        const size_t h2 = std::hash<SDL_FingerID>{}(k.finger_id);
        return h1 ^ (h2 + static_cast<size_t>(0x9e3779b9U) + (h1 << 6U) + (h1 >> 2U));
    }
};

struct ActiveTouch {
    Rml::TouchId rml_id = 0;
    bool captured_by_ui = false;
};

// -----------------------------------------------------------------------------
// Independent RmlUi Host Module (InitPriority = 0, RenderLayer = 999)
// -----------------------------------------------------------------------------

class RmlUiAutoModule final : public api::Module {
public:
    const char* name() const override { return "rml_ui_auto"; }

    void onInit() override {
        SDL_Window* win = api::window();
        if (win == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "RmlUi: SDL window unavailable.");
            return;
        }

        if (Rml::GetRenderInterface() == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "RmlUi: RenderInterface not registered before RmlUiAutoModule.");
            return;
        }

        m_system = std::make_unique<MinimalSystemInterface_SDL>(win);
        m_file   = std::make_unique<SDLFileInterface>();

        Rml::SetSystemInterface(m_system.get());
        Rml::SetFileInterface(m_file.get());

        g_startup_issues.clear();
        g_startup_check_active = true;

        if (!Rml::Initialise()) {
            g_startup_check_active = false;
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "RmlUi: Rml::Initialise failed.");
            CleanupInterfaces();
            return;
        }
        m_initialized = true;

        const int w = std::max(1, api::width());
        const int h = std::max(1, api::height());
        m_context = Rml::CreateContext(kContextName, Rml::Vector2i(w, h));
        if (m_context == nullptr) {
            g_startup_check_active = false;
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "RmlUi: Rml::CreateContext failed.");
            onShutdown();
            return;
        }

        if (api::dpi() > 0.0f) {
            m_context->SetDensityIndependentPixelRatio(api::dpi());
        }

        api::setRml(m_context);

        AutoLoadFonts();
        AutoLoadDocuments(m_context);

        m_context->Update();
        g_startup_check_active = false;

        if (!g_startup_issues.empty()) {
            if (Rml::Debugger::Initialise(m_context)) {
                for (const std::string& issue : g_startup_issues) {
                    Rml::Log::Message(Rml::Log::LT_ERROR, "[Startup] %s", issue.c_str());
                }
                Rml::Debugger::SetVisible(true);
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "RmlUi: %zu startup issue(s); Visual Debugger enabled.",
                            g_startup_issues.size());
            }
        }
        g_startup_issues.clear();
    }

    bool onEvent(const SDL_Event& event) override {
        if (m_context == nullptr) {
            return false;
        }

        switch (event.type) {
            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_MOTION:
            case SDL_EVENT_FINGER_UP:
            case SDL_EVENT_FINGER_CANCELED:
                return HandleTouch(event);

            case SDL_EVENT_MOUSE_BUTTON_DOWN: {
                SDL_Window* win = api::window();
                const float scale = PixelScale(win);
                const bool hit = IsInteractiveElement(
                    m_context->GetElementAtPoint(
                        Rml::Vector2f(event.button.x * scale, event.button.y * scale)));
                m_mouse_captured = hit;

                SDL_Event mutable_ev = event;
                RmlSDL::InputEventHandler(m_context, win, mutable_ev);
                return hit;
            }

            case SDL_EVENT_MOUSE_MOTION: {
                SDL_Event mutable_ev = event;
                RmlSDL::InputEventHandler(m_context, api::window(), mutable_ev);
                return m_mouse_captured;
            }

            case SDL_EVENT_MOUSE_BUTTON_UP: {
                const bool was_captured = m_mouse_captured;
                SDL_Event mutable_ev = event;
                RmlSDL::InputEventHandler(m_context, api::window(), mutable_ev);
                if (SDL_GetMouseState(nullptr, nullptr) == 0) {
                    m_mouse_captured = false;
                }
                return was_captured;
            }

            case SDL_EVENT_MOUSE_WHEEL: {
                SDL_Event mutable_ev = event;
                RmlSDL::InputEventHandler(m_context, api::window(), mutable_ev);
                return m_mouse_captured || IsInteractiveElement(m_context->GetHoverElement());
            }

            case SDL_EVENT_WINDOW_FOCUS_LOST:
            case SDL_EVENT_WINDOW_HIDDEN:
                m_mouse_captured = false;
                CancelAllTouches();
                m_context->ProcessMouseLeave();
                return false;

            case SDL_EVENT_KEY_DOWN:
                if (event.key.key == SDLK_AC_BACK && !event.key.repeat) {
                    return DismissTopVisibleOverlayDocument();
                }
                return false;

            default:
                return false;
        }
    }

    void onUpdate(float /*dt*/) override {
        if (m_context != nullptr) {
            m_context->Update();
        }
    }

    void onResize(int w, int h, float dpi) override {
        if (m_context == nullptr) {
            return;
        }
        if (w > 0 && h > 0) {
            m_context->SetDimensions(Rml::Vector2i(w, h));
        }
        if (dpi > 0.0f) {
            m_context->SetDensityIndependentPixelRatio(dpi);
        }
    }

    void onPause(bool paused) override {
        if (paused && m_context != nullptr) {
            m_mouse_captured = false;
            CancelAllTouches();
            if (Rml::Element* focused = m_context->GetFocusElement()) {
                focused->Blur();
            }
            m_context->ProcessMouseLeave();
        }
    }

    void onShutdown() override {
        m_mouse_captured = false;
        CancelAllTouches();

        if (m_context != nullptr) {
            if (Rml::Element* focused = m_context->GetFocusElement()) {
                focused->Blur();
            }
            m_context->ProcessMouseLeave();
        }

        // Detach all api::on() listeners BEFORE destroying Rml::Context & documents
        api::setRml(nullptr);

        g_startup_check_active = false;
        g_startup_issues.clear();

        if (m_context != nullptr) {
            m_context = nullptr;
            Rml::RemoveContext(kContextName);
        }

        if (m_initialized) {
            m_initialized = false;
            Rml::Shutdown();
        }

        CleanupInterfaces();
    }

private:
    static float PixelScale(SDL_Window* win) {
        if (win == nullptr) {
            return 1.0f;
        }
        const float density = SDL_GetWindowPixelDensity(win);
        return density > 0.0f ? density : 1.0f;
    }

    bool IsInteractiveElement(const Rml::Element* el) const {
        if (m_context == nullptr || el == nullptr) {
            return false;
        }
        return el != m_context->GetRootElement();
    }

    Rml::TouchId AllocateTouchId() {
        for (;;) {
            const Rml::TouchId id = m_next_touch_id++;
            if (id == 0) {
                continue;
            }
            bool in_use = false;
            for (const auto& kv : m_touches) {
                if (kv.second.rml_id == id) {
                    in_use = true;
                    break;
                }
            }
            if (!in_use) {
                return id;
            }
        }
    }

    Rml::Touch MakeTouch(const SDL_Event& ev, Rml::TouchId id) const {
        const Rml::Vector2i dims = m_context->GetDimensions();
        return Rml::Touch{
            id,
            Rml::Vector2f{
                ev.tfinger.x * static_cast<float>(dims.x),
                ev.tfinger.y * static_cast<float>(dims.y)
            }
        };
    }

    void CancelTouch(const TouchKey& key) {
        const auto it = m_touches.find(key);
        if (it == m_touches.end()) {
            return;
        }
        if (m_context != nullptr) {
            Rml::TouchList list;
            list.push_back(Rml::Touch{it->second.rml_id, Rml::Vector2f{0.0f, 0.0f}});
            m_context->ProcessMouseMove(-1, -1, RmlSDL::GetKeyModifierState());
            m_context->ProcessTouchCancel(list);
        }
        m_touches.erase(it);
    }

    void CancelAllTouches() {
        if (m_touches.empty()) {
            return;
        }
        if (m_context != nullptr) {
            Rml::TouchList list;
            list.reserve(m_touches.size());
            for (const auto& kv : m_touches) {
                list.push_back(Rml::Touch{kv.second.rml_id, Rml::Vector2f{0.0f, 0.0f}});
            }
            m_context->ProcessMouseMove(-1, -1, RmlSDL::GetKeyModifierState());
            m_context->ProcessTouchCancel(list);
        }
        m_touches.clear();
    }

    bool HandleTouch(const SDL_Event& ev) {
        const TouchKey key{ev.tfinger.touchID, ev.tfinger.fingerID};

        switch (ev.type) {
            case SDL_EVENT_FINGER_DOWN: {
                if (m_touches.find(key) != m_touches.end()) {
                    CancelTouch(key);
                }
                const Rml::TouchId id = AllocateTouchId();
                const Rml::Touch touch = MakeTouch(ev, id);
                const bool captured = IsInteractiveElement(
                    m_context->GetElementAtPoint(touch.position));

                m_touches.emplace(key, ActiveTouch{id, captured});
                m_context->ProcessTouchStart(Rml::TouchList{touch}, RmlSDL::GetKeyModifierState());
                return captured;
            }

            case SDL_EVENT_FINGER_MOTION: {
                const auto it = m_touches.find(key);
                if (it == m_touches.end()) {
                    return false;
                }
                const Rml::Touch touch = MakeTouch(ev, it->second.rml_id);
                m_context->ProcessTouchMove(Rml::TouchList{touch}, RmlSDL::GetKeyModifierState());
                return it->second.captured_by_ui;
            }

            case SDL_EVENT_FINGER_UP: {
                const auto it = m_touches.find(key);
                if (it == m_touches.end()) {
                    return false;
                }
                const bool captured = it->second.captured_by_ui;
                const Rml::Touch touch = MakeTouch(ev, it->second.rml_id);
                m_context->ProcessTouchEnd(Rml::TouchList{touch}, RmlSDL::GetKeyModifierState());
                m_touches.erase(it);
                return captured;
            }

            case SDL_EVENT_FINGER_CANCELED:
                CancelTouch(key);
                return false;

            default:
                return false;
        }
    }

    // If multiple documents are visible (e.g. a popup/modal overlay shown on top),
    // Back button hides the topmost one while leaving the base document visible.
    bool DismissTopVisibleOverlayDocument() {
        if (m_context == nullptr) {
            return false;
        }
        int visible_count = 0;
        Rml::ElementDocument* top_visible = nullptr;

        const int count = m_context->GetNumDocuments();
        for (int i = 0; i < count; ++i) {
            Rml::ElementDocument* doc = m_context->GetDocument(i);
            if (doc != nullptr && doc->IsVisible()) {
                ++visible_count;
                top_visible = doc;
            }
        }

        if (visible_count > 1 && top_visible != nullptr) {
            top_visible->Hide();
            return true;
        }
        return false;
    }

    void CleanupInterfaces() {
        if (Rml::GetFileInterface() == m_file.get()) {
            Rml::SetFileInterface(nullptr);
        }
        if (Rml::GetSystemInterface() == m_system.get()) {
            Rml::SetSystemInterface(nullptr);
        }
        m_file.reset();
        m_system.reset();
    }

    std::unique_ptr<MinimalSystemInterface_SDL> m_system;
    std::unique_ptr<SDLFileInterface> m_file;
    Rml::Context* m_context = nullptr;
    bool m_initialized = false;
    bool m_mouse_captured = false;

    std::unordered_map<TouchKey, ActiveTouch, TouchKeyHash> m_touches;
    Rml::TouchId m_next_touch_id{1};
};

} // namespace

REGISTER_MODULE_EX(RmlUiAutoModule, 0, 999)
