#if !defined(__ANDROID__)
#error "core/diag.cpp targets Android only."
#endif

#include "api.h"

#include <SDL3/SDL.h>
#include <RmlUi/Core.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

// -----------------------------------------------------------------------------
// Shared Service Contracts (Exact POD Layouts — Zero Hard Linkage)
// -----------------------------------------------------------------------------

struct RenderDiagService {
    uint32_t version = 2;
    const char* (*get_short_report)() = nullptr;
    const char* (*get_full_report)() = nullptr;
    void (*reset_counters)() = nullptr;
};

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

namespace {

constexpr Uint64 kPollIntervalMs = 200;
constexpr Uint64 kBurstStepMs    = 120;
constexpr int kBurstTargetCount  = 8;

bool HitElement(Rml::Element* el, float x, float y) {
    if (el == nullptr || !el->IsVisible()) {
        return false;
    }
    const Rml::Vector2f pos = el->GetAbsoluteOffset(Rml::BoxArea::Border);
    const Rml::Vector2f sz  = el->GetBox().GetSize(Rml::BoxArea::Border);
    if (sz.x <= 0.0f || sz.y <= 0.0f) {
        return false;
    }
    return x >= pos.x && x <= pos.x + sz.x && y >= pos.y && y <= pos.y + sz.y;
}

void SetTextContent(Rml::ElementDocument* doc, Rml::Element* el, const std::string& text) {
    if (doc == nullptr || el == nullptr) {
        return;
    }
    while (el->GetNumChildren(false) > 0) {
        el->RemoveChild(el->GetChild(0));
    }
    if (Rml::ElementPtr tn = doc->CreateTextNode(text.c_str())) {
        el->AppendChild(std::move(tn));
    }
}

class DeepDiagModule final : public api::Module {
public:
    const char* name() const override { return "deep_diag"; }

    void onInit() override {
        m_last_fps_perf = SDL_GetPerformanceCounter();
        TryAttachToHome();
    }

    void onUpdate(float /*dt*/) override {
        UpdateFps();

        if (m_root == nullptr) {
            TryAttachToHome();
            if (m_root == nullptr) {
                return;
            }
        }
        if (m_doc == nullptr || !m_doc->IsVisible()) {
            return;
        }

        const Uint64 now = SDL_GetTicks();

        if (m_test_open && m_burst_spawned < kBurstTargetCount &&
            (now - m_last_burst_ms) >= kBurstStepMs) {
            m_last_burst_ms = now;
            SpawnOneBurstBubble();
        }

        if (m_minimized || m_frozen || m_log_el == nullptr) {
            return;
        }
        if (now - m_last_poll_ms < kPollIntervalMs) {
            return;
        }
        m_last_poll_ms = now;

        std::string next = BuildScreenReport();
        if (next == m_last_screen_report) {
            return;
        }
        m_last_screen_report = std::move(next);
        SetTextContent(m_doc, m_log_el, m_last_screen_report);
        m_doc->UpdateDocument();
    }

    bool onEvent(const SDL_Event& event) override {
        if (m_doc == nullptr || !m_doc->IsVisible() || m_root == nullptr) {
            return false;
        }
        if (event.type != SDL_EVENT_FINGER_DOWN && event.type != SDL_EVENT_FINGER_UP) {
            return false;
        }

        Rml::Context* ctx = api::rml();
        if (ctx == nullptr) {
            return false;
        }
        const Rml::Vector2i dims = ctx->GetDimensions();
        if (dims.x <= 0 || dims.y <= 0) {
            return false;
        }

        const float x = event.tfinger.x * static_cast<float>(dims.x);
        const float y = event.tfinger.y * static_cast<float>(dims.y);

        if (m_minimized) {
            if (!HitElement(m_pill_btn, x, y)) {
                return false;
            }
            if (event.type == SDL_EVENT_FINGER_UP) {
                SetMinimized(false);
            }
            return true;
        }

        const bool on_test   = HitElement(m_test_btn, x, y);
        const bool on_freeze = HitElement(m_freeze_btn, x, y);
        const bool on_copy   = HitElement(m_copy_btn, x, y);
        const bool on_reset  = HitElement(m_reset_btn, x, y);
        const bool on_min    = HitElement(m_min_btn, x, y);

        if (!on_test && !on_freeze && !on_copy && !on_reset && !on_min) {
            return false;
        }

        if (event.type == SDL_EVENT_FINGER_UP) {
            if (on_test) {
                ToggleTestLab();
            } else if (on_freeze) {
                m_frozen = !m_frozen;
                if (m_freeze_btn != nullptr) {
                    m_freeze_btn->SetInnerRML(m_frozen ? "LIVE" : "FREEZE");
                }
                m_doc->UpdateDocument();
            } else if (on_copy) {
                const std::string full = BuildFullClipboardReport();
                SDL_SetClipboardText(full.c_str());
                if (m_copy_btn != nullptr) {
                    m_copy_btn->SetInnerRML("COPIED");
                }
                m_doc->UpdateDocument();
            } else if (on_reset) {
                if (auto* svc = GetRenderDiag(); svc != nullptr && svc->reset_counters != nullptr) {
                    svc->reset_counters();
                }
                if (m_test_open) {
                    CloseTestLab();
                    OpenTestLab();
                }
                m_last_screen_report.clear();
                if (m_copy_btn != nullptr) {
                    m_copy_btn->SetInnerRML("COPY");
                }
                m_doc->UpdateDocument();
            } else if (on_min) {
                SetMinimized(true);
            }
        }
        return true;
    }

    void onShutdown() override {
        CloseTestLab();
        if (m_root != nullptr) {
            if (Rml::Element* parent = m_root->GetParentNode()) {
                parent->RemoveChild(m_root);
            }
        }
        if (m_pill_btn != nullptr) {
            if (Rml::Element* parent = m_pill_btn->GetParentNode()) {
                parent->RemoveChild(m_pill_btn);
            }
        }
        m_doc = nullptr;
        m_root = nullptr;
        m_log_el = nullptr;
        m_test_btn = nullptr;
        m_freeze_btn = nullptr;
        m_copy_btn = nullptr;
        m_reset_btn = nullptr;
        m_min_btn = nullptr;
        m_pill_btn = nullptr;
    }

private:
    RenderDiagService* GetRenderDiag() const {
        auto* svc = api::get<RenderDiagService>("render_diag");
        return (svc != nullptr && svc->version == 2) ? svc : nullptr;
    }

    KeyboardService* GetKeyboard() const {
        auto* kb = api::get<KeyboardService>("keyboard");
        return (kb != nullptr && kb->version == 1) ? kb : nullptr;
    }

    void UpdateFps() {
        ++m_fps_frames;
        const Uint64 now = SDL_GetPerformanceCounter();
        const Uint64 freq = SDL_GetPerformanceFrequency();
        if (freq > 0 && now > m_last_fps_perf) {
            const double sec = static_cast<double>(now - m_last_fps_perf) / static_cast<double>(freq);
            if (sec >= 0.5) {
                m_fps = static_cast<float>(static_cast<double>(m_fps_frames) / sec);
                m_fps_frames = 0;
                m_last_fps_perf = now;
            }
        }
    }

    std::string BuildDomAndEnvSummary() const {
        char buf[384];

        int bubbles = 0;
        int bubbles_vis = 0;
        int ai_msgs = 0;
        int bar_exp = 0;
        float bar_w = 0.0f;
        float bar_h = 0.0f;
        int panel_vis = 0;

        if (m_doc != nullptr) {
            if (Rml::Element* chat = m_doc->GetElementById("chat-area")) {
                const int n = chat->GetNumChildren(false);
                for (int i = 0; i < n; ++i) {
                    Rml::Element* c = chat->GetChild(i);
                    if (c == nullptr) continue;
                    if (c->IsClassSet("chat-message")) {
                        ++bubbles;
                        if (c->IsVisible() && c->GetBox().GetSize(Rml::BoxArea::Border).y > 1.0f) {
                            ++bubbles_vis;
                        }
                    } else if (c->IsClassSet("ai-message")) {
                        ++ai_msgs;
                    }
                }
            }
            if (Rml::Element* bar = m_doc->GetElementById("input-bar")) {
                bar_exp = bar->IsClassSet("expanded") ? 1 : 0;
                const Rml::Vector2f sz = bar->GetBox().GetSize(Rml::BoxArea::Border);
                bar_w = sz.x;
                bar_h = sz.y;
            }
        }

        if (Rml::Context* ctx = api::rml()) {
            const int docs = ctx->GetNumDocuments();
            for (int i = 0; i < docs; ++i) {
                Rml::ElementDocument* d = ctx->GetDocument(i);
                if (d != nullptr && d != m_doc && d->IsVisible() &&
                    d->GetElementById("slide-panel") != nullptr) {
                    panel_vis = 1;
                }
            }
        }

        float top_in = 0.0f, ime_b = 0.0f, ime_t = 0.0f;
        int ime_v = 0, kb_p = 0;
        if (KeyboardService* kb = GetKeyboard()) {
            top_in = kb->top_inset;
            ime_b  = kb->ime_bottom;
            ime_t  = kb->ime_target;
            ime_v  = kb->ime_visible ? 1 : 0;
            kb_p   = kb->pause_insets_poll ? 1 : 0;
        }

        std::snprintf(
            buf, sizeof(buf),
            "SYS %.0ffps %dx%d dpi=%.2f | KB top=%.0f ime=%.0f/%.0f v=%d p=%d\n"
            "DOM bub=%d/%d ai=%d bar=%d(%.0fx%.0f) pnl=%d test=%d(b%d) cssErr=%d",
            m_fps, api::width(), api::height(), api::dpi(),
            top_in, ime_b, ime_t, ime_v, kb_p,
            bubbles_vis, bubbles, ai_msgs, bar_exp, bar_w, bar_h,
            panel_vis, m_test_open ? 1 : 0, m_burst_spawned, m_css_fail_count);
        return std::string(buf);
    }

    std::string BuildScreenReport() const {
        std::string out = BuildDomAndEnvSummary();
        out.push_back('\n');
        if (RenderDiagService* svc = GetRenderDiag();
            svc != nullptr && svc->get_short_report != nullptr) {
            const char* r = svc->get_short_report();
            out += (r != nullptr) ? r : "(null)";
        } else {
            out += "render_diag v2 service missing";
        }
        return out;
    }

    std::string BuildFullClipboardReport() const {
        std::string out = "=== ULTRON DEEP DIAG ===\n";
        out += BuildDomAndEnvSummary();
        out.push_back('\n');
        if (!m_css_fails.empty()) {
            out += "CSS_FAILS: " + m_css_fails + "\n";
        }
        if (RenderDiagService* svc = GetRenderDiag();
            svc != nullptr && svc->get_full_report != nullptr) {
            const char* r = svc->get_full_report();
            out += (r != nullptr) ? r : "(null)";
        } else {
            out += "render_diag v2 service missing";
        }
        return out;
    }

    void SetMinimized(bool min) {
        m_minimized = min;
        if (m_root != nullptr) {
            m_root->SetProperty("visibility", min ? "hidden" : "visible");
        }
        if (m_pill_btn != nullptr) {
            m_pill_btn->SetProperty("visibility", min ? "visible" : "hidden");
        }
        if (m_doc != nullptr) {
            m_doc->UpdateDocument();
        }
    }

    void CheckProp(Rml::Element* el, const char* prop, const char* val) {
        if (el == nullptr) return;
        if (!el->SetProperty(prop, val)) {
            ++m_css_fail_count;
            if (m_css_fails.size() < 200) {
                if (!m_css_fails.empty()) m_css_fails += ", ";
                m_css_fails += prop;
            }
        }
    }

    void ToggleTestLab() {
        if (m_test_open) {
            CloseTestLab();
        } else {
            OpenTestLab();
        }
        if (m_test_btn != nullptr) {
            m_test_btn->SetInnerRML(m_test_open ? "STOP" : "TEST");
        }
        if (m_doc != nullptr) {
            m_doc->UpdateDocument();
        }
    }

    void OpenTestLab() {
        if (m_doc == nullptr || m_test_box != nullptr) {
            return;
        }
        m_css_fail_count = 0;
        m_css_fails.clear();
        m_burst_spawned = 0;
        m_last_burst_ms = SDL_GetTicks();

        Rml::ElementPtr box = m_doc->CreateElement("div");
        if (box == nullptr) return;
        box->SetId("ddiag-test-lab");
        box->SetProperty("position", "absolute");
        box->SetProperty("left", "3%");
        box->SetProperty("top", "306dp");
        box->SetProperty("width", "94%");
        box->SetProperty("background-color", "rgba(2, 4, 5, 245)");
        box->SetProperty("border-width", "1dp");
        box->SetProperty("border-color", "#366c80");
        box->SetProperty("padding", "6dp");
        box->SetProperty("box-sizing", "border-box");
        box->SetProperty("display", "flex");
        box->SetProperty("flex-direction", "column");
        box->SetProperty("z-index", "24000");

        auto make_row = [&]() {
            Rml::ElementPtr r = m_doc->CreateElement("div");
            r->SetProperty("display", "flex");
            r->SetProperty("flex-direction", "row");
            r->SetProperty("margin-bottom", "6dp");
            return r;
        };

        auto make_card = [&](const char* title) {
            Rml::ElementPtr c = m_doc->CreateElement("div");
            c->SetProperty("flex", "1");
            c->SetProperty("height", "40dp");
            c->SetProperty("margin-right", "5dp");
            c->SetProperty("font-size", "9dp");
            c->SetProperty("line-height", "40dp");
            c->SetProperty("text-align", "center");
            c->SetProperty("color", "#e2f8ff");
            c->SetProperty("box-sizing", "border-box");
            c->SetInnerRML(title);
            return c;
        };

        // Row 1: Linear grad, Radial grad, Conic grad, Repeating grad
        Rml::ElementPtr row1 = make_row();
        {
            Rml::ElementPtr c1 = make_card("LIN");
            CheckProp(c1.get(), "decorator", "linear-gradient(to right, transparent 0%, #39b8de 50%, transparent 100%) border-box");
            row1->AppendChild(std::move(c1));

            Rml::ElementPtr c2 = make_card("RAD");
            CheckProp(c2.get(), "decorator", "radial-gradient(circle, #5fd8f5 0%, #102a36 65%, transparent 100%) border-box");
            row1->AppendChild(std::move(c2));

            Rml::ElementPtr c3 = make_card("CON");
            CheckProp(c3.get(), "decorator", "conic-gradient(#12303c, #5fd8f5, #12303c) border-box");
            row1->AppendChild(std::move(c3));

            Rml::ElementPtr c4 = make_card("REP");
            c4->SetProperty("margin-right", "0dp");
            CheckProp(c4.get(), "decorator", "repeating-linear-gradient(45deg, #0d2530 0px, #0d2530 8px, #358ea8 8px, #358ea8 16px) border-box");
            row1->AppendChild(std::move(c4));
        }

        // Row 2: Dual Shadow (exact bubble), Rounded Clip, Mask-Image, Blur Filter
        Rml::ElementPtr row2 = make_row();
        {
            Rml::ElementPtr c1 = make_card("SHDW");
            CheckProp(c1.get(), "background-color", "#020405");
            CheckProp(c1.get(), "border-width", "1dp");
            CheckProp(c1.get(), "border-color", "#5fd8f55c");
            CheckProp(c1.get(), "border-radius", "16dp 6dp 16dp 6dp");
            CheckProp(c1.get(), "box-shadow", "#4ccbe824 0px 0px 5dp, #80ecff1a 0px 0px 4dp inset");
            row2->AppendChild(std::move(c1));

            Rml::ElementPtr c2 = make_card("CLIP");
            CheckProp(c2.get(), "background-color", "#071820");
            CheckProp(c2.get(), "border-width", "1dp");
            CheckProp(c2.get(), "border-color", "#5fd8f5");
            CheckProp(c2.get(), "border-radius", "18dp");
            CheckProp(c2.get(), "overflow", "hidden");
            row2->AppendChild(std::move(c2));

            Rml::ElementPtr c3 = make_card("MASK");
            CheckProp(c3.get(), "background-color", "#45c4e6");
            CheckProp(c3.get(), "mask-image", "linear-gradient(to right, transparent 0%, #000000 35%, #000000 65%, transparent 100%)");
            row2->AppendChild(std::move(c3));

            Rml::ElementPtr c4 = make_card("BLUR");
            c4->SetProperty("margin-right", "0dp");
            CheckProp(c4.get(), "background-color", "#14485c");
            CheckProp(c4.get(), "filter", "blur(2dp)");
            row2->AppendChild(std::move(c4));
        }

        // Row 3: 8-bubble sequential burst stress test (reproduces alternate-bubble border bug)
        Rml::ElementPtr burst_label = m_doc->CreateElement("div");
        burst_label->SetProperty("font-size", "9dp");
        burst_label->SetProperty("color", "#89d6eb");
        burst_label->SetProperty("margin-bottom", "4dp");
        burst_label->SetInnerRML("8-BUBBLE SEQUENTIAL SHADOW BURST (ALL 8 MUST KEEP BORDER):");

        Rml::ElementPtr burst_row = m_doc->CreateElement("div");
        burst_row->SetProperty("display", "flex");
        burst_row->SetProperty("flex-direction", "row");
        burst_row->SetProperty("flex-wrap", "wrap");

        m_burst_row = burst_row.get();
        box->AppendChild(std::move(row1));
        box->AppendChild(std::move(row2));
        box->AppendChild(std::move(burst_label));
        box->AppendChild(std::move(burst_row));

        m_test_box = m_doc->AppendChild(std::move(box));
        m_test_open = true;
    }

    void SpawnOneBurstBubble() {
        if (m_doc == nullptr || m_burst_row == nullptr) {
            return;
        }
        ++m_burst_spawned;
        char label[16];
        std::snprintf(label, sizeof(label), "B%d", m_burst_spawned);

        Rml::ElementPtr b = m_doc->CreateElement("div");
        if (b == nullptr) return;
        b->SetProperty("width", "22%");
        b->SetProperty("height", "28dp");
        b->SetProperty("line-height", "28dp");
        b->SetProperty("text-align", "center");
        b->SetProperty("font-size", "10dp");
        b->SetProperty("color", "#dffaff");
        b->SetProperty("margin-right", "3%");
        b->SetProperty("margin-bottom", "5dp");
        b->SetProperty("box-sizing", "border-box");
        CheckProp(b.get(), "background-color", "#020405");
        CheckProp(b.get(), "border-width", "1dp");
        CheckProp(b.get(), "border-color", "#5fd8f55c");
        CheckProp(b.get(), "border-radius", "14dp 5dp 14dp 5dp");
        CheckProp(b.get(), "box-shadow", "#4ccbe824 0px 0px 5dp, #80ecff1a 0px 0px 4dp inset");
        b->SetInnerRML(label);

        m_burst_row->AppendChild(std::move(b));
        m_doc->UpdateDocument();
    }

    void CloseTestLab() {
        if (m_test_box != nullptr) {
            if (Rml::Element* parent = m_test_box->GetParentNode()) {
                parent->RemoveChild(m_test_box);
            }
            m_test_box = nullptr;
        }
        m_burst_row = nullptr;
        m_test_open = false;
        m_burst_spawned = 0;
    }

    void TryAttachToHome() {
        Rml::Context* ctx = api::rml();
        if (ctx == nullptr) {
            return;
        }

        const int count = ctx->GetNumDocuments();
        for (int i = 0; i < count; ++i) {
            Rml::ElementDocument* doc = ctx->GetDocument(i);
            if (doc == nullptr) {
                continue;
            }
            if (doc->GetElementById("input-bar") == nullptr ||
                doc->GetElementById("chat-area") == nullptr) {
                continue;
            }

            // Flat square panel (zero border-radius, zero box-shadow, zero overflow clip)
            // so the diag overlay itself never triggers offscreen layers or clip masks.
            Rml::ElementPtr box = doc->CreateElement("div");
            if (box == nullptr) return;
            box->SetId("ddiag-box");
            box->SetProperty("position", "absolute");
            box->SetProperty("left", "3%");
            box->SetProperty("top", "40dp");
            box->SetProperty("width", "94%");
            box->SetProperty("height", "260dp");
            box->SetProperty("background-color", "rgba(5, 10, 14, 238)");
            box->SetProperty("border-width", "1dp");
            box->SetProperty("border-color", "#45c8f0");
            box->SetProperty("padding", "6dp");
            box->SetProperty("box-sizing", "border-box");
            box->SetProperty("display", "flex");
            box->SetProperty("flex-direction", "column");
            box->SetProperty("z-index", "25000");

            Rml::ElementPtr log_el = doc->CreateElement("div");
            log_el->SetProperty("flex", "1");
            log_el->SetProperty("font-size", "8dp");
            log_el->SetProperty("line-height", "10.5dp");
            log_el->SetProperty("white-space", "pre-wrap");
            log_el->SetProperty("word-break", "break-all");
            log_el->SetProperty("color", "#dcf6ff");
            log_el->SetInnerRML("Initializing Ultron Deep Diag...");

            Rml::ElementPtr row = doc->CreateElement("div");
            row->SetProperty("display", "flex");
            row->SetProperty("flex-direction", "row");
            row->SetProperty("height", "26dp");
            row->SetProperty("margin-top", "4dp");

            auto make_btn = [&](const char* label, const char* bg, bool gap) {
                Rml::ElementPtr b = doc->CreateElement("div");
                b->SetProperty("flex", "1");
                b->SetProperty("height", "26dp");
                b->SetProperty("line-height", "26dp");
                b->SetProperty("text-align", "center");
                b->SetProperty("font-size", "10dp");
                b->SetProperty("background-color", bg);
                b->SetProperty("color", "#ffffff");
                if (gap) b->SetProperty("margin-right", "4dp");
                b->SetInnerRML(label);
                return b;
            };

            Rml::ElementPtr test_btn   = make_btn("TEST",   "#195443", true);
            Rml::ElementPtr freeze_btn = make_btn("FREEZE", "#203846", true);
            Rml::ElementPtr copy_btn   = make_btn("COPY",   "#164c60", true);
            Rml::ElementPtr reset_btn  = make_btn("RST",    "#3d3518", true);
            Rml::ElementPtr min_btn    = make_btn("MIN",    "#4a2028", false);

            m_log_el     = log_el.get();
            m_test_btn   = test_btn.get();
            m_freeze_btn = freeze_btn.get();
            m_copy_btn   = copy_btn.get();
            m_reset_btn  = reset_btn.get();
            m_min_btn    = min_btn.get();

            row->AppendChild(std::move(test_btn));
            row->AppendChild(std::move(freeze_btn));
            row->AppendChild(std::move(copy_btn));
            row->AppendChild(std::move(reset_btn));
            row->AppendChild(std::move(min_btn));

            box->AppendChild(std::move(log_el));
            box->AppendChild(std::move(row));

            // Minimized floating toggle pill (top-left)
            Rml::ElementPtr pill = doc->CreateElement("div");
            pill->SetId("ddiag-pill");
            pill->SetProperty("position", "absolute");
            pill->SetProperty("left", "3%");
            pill->SetProperty("top", "40dp");
            pill->SetProperty("width", "48dp");
            pill->SetProperty("height", "22dp");
            pill->SetProperty("line-height", "22dp");
            pill->SetProperty("text-align", "center");
            pill->SetProperty("font-size", "9.5dp");
            pill->SetProperty("background-color", "#143c4d");
            pill->SetProperty("border-width", "1dp");
            pill->SetProperty("border-color", "#5fd8f5");
            pill->SetProperty("color", "#ffffff");
            pill->SetProperty("visibility", "hidden");
            pill->SetProperty("z-index", "25000");
            pill->SetInnerRML("DIAG");

            m_root     = doc->AppendChild(std::move(box));
            m_pill_btn = doc->AppendChild(std::move(pill));
            m_doc      = doc;
            doc->UpdateDocument();
            return;
        }
    }

    Rml::ElementDocument* m_doc = nullptr;
    Rml::Element* m_root = nullptr;
    Rml::Element* m_log_el = nullptr;
    Rml::Element* m_test_btn = nullptr;
    Rml::Element* m_freeze_btn = nullptr;
    Rml::Element* m_copy_btn = nullptr;
    Rml::Element* m_reset_btn = nullptr;
    Rml::Element* m_min_btn = nullptr;
    Rml::Element* m_pill_btn = nullptr;

    Rml::Element* m_test_box = nullptr;
    Rml::Element* m_burst_row = nullptr;
    bool m_test_open = false;
    int m_burst_spawned = 0;
    Uint64 m_last_burst_ms = 0;
    int m_css_fail_count = 0;
    std::string m_css_fails;

    bool m_frozen = false;
    bool m_minimized = false;
    Uint64 m_last_poll_ms = 0;
    std::string m_last_screen_report;

    Uint64 m_last_fps_perf = 0;
    int m_fps_frames = 0;
    float m_fps = 0.0f;
};

} // namespace

REGISTER_MODULE_EX(DeepDiagModule, 210, 1020)
