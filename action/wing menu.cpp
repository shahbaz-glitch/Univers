#if !defined(__ANDROID__)
#error "wing_menu.cpp targets Android only."
#endif

#include "api.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// -----------------------------------------------------------------------------
// Shared Service Contracts (Exact POD Layouts — Zero Hard Linkage)
// -----------------------------------------------------------------------------

struct KeyboardService {
    uint32_t version = 1;
    float top_inset = 0.0f;
    float ime_bottom = 0.0f;
    float ime_target = 0.0f;
    bool ime_visible = false;
    bool pause_insets_poll = false;
    void (*dismiss)() = nullptr;
    void (*refresh_insets)() = nullptr;
};

struct WingMenuService {
    uint32_t version = 1;
    void (*toggle)() = nullptr;
    void (*close)() = nullptr;
};

// Optional hook for future independent feature modules
// ("wing_file", "wing_camera", "wing_screen").
struct WingActionService {
    uint32_t version = 1;
    void (*open)() = nullptr;
};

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

constexpr float kBaseBottomUnits    = 24.4f;
constexpr float kKeyboardGapDp      = 12.0f;
constexpr float kGeometryEpsilon    = 0.5f;

struct MenuState {
    bool initialized = false;
    bool bound = false;
    bool editing_api = false;
    float last_bar_bottom = -1.0f;

    Rml::ElementDocument* doc = nullptr;
    Rml::Element* backdrop = nullptr;
    Rml::Element* bar = nullptr;
    Rml::Element* icons_row = nullptr;
    Rml::Element* api_row = nullptr;
    Rml::Element* btn_file = nullptr;
    Rml::Element* btn_camera = nullptr;
    Rml::Element* btn_screen = nullptr;
    Rml::Element* btn_api = nullptr;
    Rml::Element* api_masked = nullptr;
    Rml::ElementFormControlInput* api_input = nullptr;
    Rml::Element* btn_edit = nullptr;
    Rml::Element* btn_save = nullptr;
    Rml::Element* btn_cancel = nullptr;

    std::vector<api::Handle> handles;
};

MenuState g_state;

KeyboardService* GetKeyboard() {
    auto* kb = api::get<KeyboardService>("keyboard");
    return (kb != nullptr && kb->version == 1) ? kb : nullptr;
}

AiConfigService* GetAiConfig() {
    auto* cfg = api::get<AiConfigService>("ai_config");
    return (cfg != nullptr && cfg->version == 1) ? cfg : nullptr;
}

WingActionService* GetAction(const char* name) {
    auto* act = api::get<WingActionService>(name);
    return (act != nullptr && act->version == 1) ? act : nullptr;
}

std::string TrimCopy(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
        s.remove_suffix(1);
    }
    return std::string(s);
}

void SetClass(Rml::Element* el, const char* cls, bool enabled) {
    if (el != nullptr && el->IsClassSet(cls) != enabled) {
        el->SetClass(cls, enabled);
    }
}

void SetElementText(Rml::ElementDocument* doc, Rml::Element* el, const std::string& text) {
    if (doc == nullptr || el == nullptr) {
        return;
    }
    if (el->GetNumChildren(true) > 0) {
        if (Rml::Element* child = el->GetChild(0);
            child != nullptr && child->GetTagName() == "#text") {
            static_cast<Rml::ElementText*>(child)->SetText(text);
            return;
        }
    }
    while (el->GetNumChildren(false) > 0) {
        el->RemoveChild(el->GetChild(0));
    }
    if (Rml::ElementPtr node = doc->CreateTextNode(text)) {
        el->AppendChild(std::move(node));
    }
}

void DismissKeyboard() {
    if (g_state.api_input != nullptr) {
        g_state.api_input->Blur();
    }
    if (KeyboardService* kb = GetKeyboard(); kb != nullptr && kb->dismiss != nullptr) {
        kb->dismiss();
    }
}

void SyncBarPosition() {
    if (!g_state.bound || g_state.doc == nullptr || g_state.bar == nullptr) {
        return;
    }
    if (!g_state.doc->IsVisible()) {
        return;
    }
    Rml::Context* ctx = g_state.doc->GetContext();
    if (ctx == nullptr) {
        return;
    }

    KeyboardService* kb = GetKeyboard();
    const float ime_bottom = (kb != nullptr) ? std::max(0.0f, kb->ime_bottom) : 0.0f;

    if (ime_bottom <= kGeometryEpsilon) {
        if (g_state.last_bar_bottom >= 0.0f) {
            g_state.bar->RemoveProperty("bottom");
            g_state.last_bar_bottom = -1.0f;
            g_state.doc->UpdateDocument();
        }
        return;
    }

    const Rml::Vector2i dims = ctx->GetDimensions();
    const float unit = static_cast<float>(std::min(dims.x, dims.y)) / 100.0f;
    const float dp = std::max(ctx->GetDensityIndependentPixelRatio(), 1.0f);
    const float base_bottom = kBaseBottomUnits * unit;
    const float target_bottom = std::max(base_bottom, ime_bottom + kKeyboardGapDp * dp);

    if (std::fabs(target_bottom - g_state.last_bar_bottom) > kGeometryEpsilon) {
        g_state.bar->SetProperty("bottom", std::to_string(target_bottom) + "px");
        g_state.last_bar_bottom = target_bottom;
        g_state.doc->UpdateDocument();
    }
}

void ShowIconsMode() {
    g_state.editing_api = false;
    SetClass(g_state.icons_row, "hidden", false);
    SetClass(g_state.api_row, "hidden", true);
    if (g_state.api_input != nullptr) {
        g_state.api_input->SetValue("");
        g_state.api_input->Blur();
    }
    g_state.doc->UpdateDocument();
}

void ShowApiMode(bool editing) {
    g_state.editing_api = editing;
    SetClass(g_state.icons_row, "hidden", true);
    SetClass(g_state.api_row, "hidden", false);

    if (editing) {
        SetClass(g_state.api_masked, "hidden", true);
        SetClass(g_state.api_input, "hidden", false);
        SetClass(g_state.btn_edit, "hidden", true);
        SetClass(g_state.btn_save, "hidden", false);

        g_state.api_input->SetValue("");
        g_state.doc->UpdateDocument();
        g_state.api_input->Focus();

        if (KeyboardService* kb = GetKeyboard(); kb != nullptr && kb->refresh_insets != nullptr) {
            kb->refresh_insets();
        }
    } else {
        std::string masked = "(not set)";
        if (AiConfigService* cfg = GetAiConfig();
            cfg != nullptr && cfg->get_masked_key != nullptr) {
            if (const char* m = cfg->get_masked_key(); m != nullptr && m[0] != '\0') {
                masked = m;
            }
        }
        SetElementText(g_state.doc, g_state.api_masked, masked);

        SetClass(g_state.api_masked, "hidden", false);
        SetClass(g_state.api_input, "hidden", true);
        SetClass(g_state.btn_edit, "hidden", false);
        SetClass(g_state.btn_save, "hidden", true);

        g_state.api_input->SetValue("");
        g_state.doc->UpdateDocument();
    }
}

bool EnsureBound();

void CloseMenu() {
    if (!EnsureBound() || g_state.doc == nullptr) {
        return;
    }
    if (!g_state.doc->IsVisible()) {
        return;
    }
    DismissKeyboard();
    ShowIconsMode();
    if (g_state.last_bar_bottom >= 0.0f && g_state.bar != nullptr) {
        g_state.bar->RemoveProperty("bottom");
        g_state.last_bar_bottom = -1.0f;
    }
    g_state.doc->Hide();
}

void OpenMenu() {
    if (!EnsureBound() || g_state.doc == nullptr) {
        return;
    }
    DismissKeyboard();
    ShowIconsMode();
    g_state.doc->Show();
    g_state.doc->PullToFront();
    SyncBarPosition();
}

void ToggleMenu() {
    if (!EnsureBound() || g_state.doc == nullptr) {
        return;
    }
    if (g_state.doc->IsVisible()) {
        CloseMenu();
    } else {
        OpenMenu();
    }
}

void TriggerFeature(const char* service_name) {
    CloseMenu();
    if (WingActionService* act = GetAction(service_name); act != nullptr && act->open != nullptr) {
        act->open();
    }
}

void SaveApiKey() {
    if (!g_state.bound || g_state.api_input == nullptr) {
        return;
    }
    const std::string key = TrimCopy(g_state.api_input->GetValue());
    if (!key.empty()) {
        if (AiConfigService* cfg = GetAiConfig(); cfg != nullptr && cfg->set_api_key != nullptr) {
            cfg->set_api_key(key.c_str());
        }
    }
    CloseMenu();
}

void Track(api::Handle h) {
    if (h != 0) {
        g_state.handles.push_back(h);
    }
}

void AttachListeners() {
    Track(api::on(g_state.backdrop, "click", [](Rml::Event& ev) {
        CloseMenu();
        ev.StopPropagation();
    }));

    Track(api::on(g_state.bar, "click", [](Rml::Event& ev) {
        ev.StopPropagation();
    }));

    Track(api::on(g_state.btn_file, "click", [](Rml::Event& ev) {
        TriggerFeature("wing_file");
        ev.StopPropagation();
    }));

    Track(api::on(g_state.btn_camera, "click", [](Rml::Event& ev) {
        TriggerFeature("wing_camera");
        ev.StopPropagation();
    }));

    Track(api::on(g_state.btn_screen, "click", [](Rml::Event& ev) {
        TriggerFeature("wing_screen");
        ev.StopPropagation();
    }));

    Track(api::on(g_state.btn_api, "click", [](Rml::Event& ev) {
        bool has_key = false;
        if (AiConfigService* cfg = GetAiConfig(); cfg != nullptr && cfg->has_api_key != nullptr) {
            has_key = cfg->has_api_key();
        }
        ShowApiMode(!has_key);
        ev.StopPropagation();
    }));

    Track(api::on(g_state.btn_edit, "click", [](Rml::Event& ev) {
        ShowApiMode(true);
        ev.StopPropagation();
    }));

    Track(api::on(g_state.btn_save, "click", [](Rml::Event& ev) {
        SaveApiKey();
        ev.StopPropagation();
    }));

    Track(api::on(g_state.btn_cancel, "click", [](Rml::Event& ev) {
        CloseMenu();
        ev.StopPropagation();
    }));
}

bool EnsureBound() {
    if (g_state.bound) {
        return true;
    }
    Rml::Context* ctx = api::rml();
    if (ctx == nullptr) {
        return false;
    }

    const int count = ctx->GetNumDocuments();
    for (int i = 0; i < count; ++i) {
        Rml::ElementDocument* doc = ctx->GetDocument(i);
        if (doc == nullptr) {
            continue;
        }

        Rml::Element* backdrop   = doc->GetElementById("wm-backdrop");
        Rml::Element* bar        = doc->GetElementById("wm-bar");
        Rml::Element* icons_row  = doc->GetElementById("wm-icons-row");
        Rml::Element* api_row    = doc->GetElementById("wm-api-row");
        Rml::Element* btn_file   = doc->GetElementById("wm-btn-file");
        Rml::Element* btn_camera = doc->GetElementById("wm-btn-camera");
        Rml::Element* btn_screen = doc->GetElementById("wm-btn-screen");
        Rml::Element* btn_api    = doc->GetElementById("wm-btn-api");
        Rml::Element* api_masked = doc->GetElementById("wm-api-masked");
        Rml::Element* api_input  = doc->GetElementById("wm-api-input");
        Rml::Element* btn_edit   = doc->GetElementById("wm-btn-edit");
        Rml::Element* btn_save   = doc->GetElementById("wm-btn-save");
        Rml::Element* btn_cancel = doc->GetElementById("wm-btn-cancel");

        if (!backdrop || !bar || !icons_row || !api_row ||
            !btn_file || !btn_camera || !btn_screen || !btn_api ||
            !api_masked || !api_input || api_input->GetTagName() != "input" ||
            !btn_edit || !btn_save || !btn_cancel) {
            continue;
        }

        g_state.doc        = doc;
        g_state.backdrop   = backdrop;
        g_state.bar        = bar;
        g_state.icons_row  = icons_row;
        g_state.api_row    = api_row;
        g_state.btn_file   = btn_file;
        g_state.btn_camera = btn_camera;
        g_state.btn_screen = btn_screen;
        g_state.btn_api    = btn_api;
        g_state.api_masked = api_masked;
        g_state.api_input  = static_cast<Rml::ElementFormControlInput*>(api_input);
        g_state.btn_edit   = btn_edit;
        g_state.btn_save   = btn_save;
        g_state.btn_cancel = btn_cancel;
        g_state.bound      = true;

        AttachListeners();
        ShowIconsMode();
        doc->Hide();
        return true;
    }
    return false;
}

WingMenuService g_wing_menu_service{
    1,
    &ToggleMenu,
    &CloseMenu
};

class WingMenuModule final : public api::Module {
public:
    const char* name() const override { return "wing_menu"; }

    void onInit() override {
        g_state = MenuState{};
        g_state.initialized = true;
        m_service_provided = false;

        EnsureBound();
        api::provide("wing_menu", &g_wing_menu_service);
        m_service_provided = true;
    }

    void onUpdate(float /*dt*/) override {
        if (!g_state.initialized) {
            return;
        }
        if (!g_state.bound) {
            EnsureBound();
            return;
        }
        SyncBarPosition();
    }

    void onPause(bool paused) override {
        if (paused) {
            CloseMenu();
        }
    }

    void onShutdown() override {
        g_state.initialized = false;
        if (m_service_provided) {
            api::removeService("wing_menu");
            m_service_provided = false;
        }
        for (api::Handle h : g_state.handles) {
            api::off(h);
        }
        g_state.handles.clear();
        g_state = MenuState{};
    }

private:
    bool m_service_provided = false;
};

} // namespace

REGISTER_MODULE_EX(WingMenuModule, 120, 0)
