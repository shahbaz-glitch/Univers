#if !defined(__ANDROID__)
#error "core/grad_diag.cpp targets Android only."
#endif

#include "api.h"

#include <SDL3/SDL.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <cstdint>
#include <string>

struct GradDiagService {
    uint32_t version = 1;
    const char* (*get_report)() = nullptr;
};

namespace {

constexpr const char* kOverlayRml = R"RML(
<rml>
<head>
<style>
body {
    position: fixed;
    left: 0; top: 0; width: 100%; height: 100%;
    z-index: 20000;
    font-family: Roboto Flex;
    color: #e6f7ff;
}
#gdiag-box {
    position: fixed;
    left: 4%; top: 44dp; width: 92%; height: 230dp;
    background-color: rgba(8, 14, 18, 235);
    border: 1dp #52d1ff;
    border-radius: 10dp;
    padding: 8dp;
    box-sizing: border-box;
    display: flex;
    flex-direction: column;
}
#gdiag-log {
    flex: 1;
    overflow: hidden;
    font-size: 9.5dp;
    line-height: 12.5dp;
    white-space: pre-wrap;
    word-break: break-all;
    color: #dff6ff;
}
#gdiag-actions {
    display: flex;
    flex-direction: row;
    margin-top: 6dp;
    height: 30dp;
}
.gdiag-btn {
    flex: 1;
    height: 30dp;
    line-height: 30dp;
    text-align: center;
    font-size: 12dp;
    border-radius: 6dp;
    background-color: #1c3a47;
    color: #ffffff;
    margin-right: 6dp;
}
#gdiag-hide {
    margin-right: 0;
    background-color: #3a1f24;
}
</style>
</head>
<body>
<div id="gdiag-box">
    <div id="gdiag-log">Waiting for gradient data...</div>
    <div id="gdiag-actions">
        <div id="gdiag-copy" class="gdiag-btn">COPY</div>
        <div id="gdiag-hide" class="gdiag-btn">HIDE</div>
    </div>
</div>
</body>
</rml>
)RML";

bool HitElement(Rml::Element* el, float x, float y) {
    if (el == nullptr || !el->IsVisible()) {
        return false;
    }
    const Rml::Vector2f pos = el->GetAbsoluteOffset(Rml::BoxArea::Border);
    const Rml::Vector2f sz  = el->GetBox().GetSize(Rml::BoxArea::Border);
    return x >= pos.x && x <= pos.x + sz.x && y >= pos.y && y <= pos.y + sz.y;
}

class GradDiagModule final : public api::Module {
public:
    const char* name() const override { return "grad_diag"; }

    void onInit() override {
        Rml::Context* ctx = api::rml();
        if (ctx == nullptr) {
            return;
        }
        m_doc = ctx->LoadDocumentFromMemory(kOverlayRml, "grad_diag.rml");
        if (m_doc == nullptr) {
            return;
        }
        m_log_el   = m_doc->GetElementById("gdiag-log");
        m_copy_btn = m_doc->GetElementById("gdiag-copy");
        m_hide_btn = m_doc->GetElementById("gdiag-hide");
        m_doc->Show();
        m_doc->PullToFront();
    }

    void onUpdate(float /*dt*/) override {
        if (m_doc == nullptr || !m_doc->IsVisible() || m_log_el == nullptr) {
            return;
        }
        const Uint64 now = SDL_GetTicks();
        if (now - m_last_poll_ms < 250) {
            return;
        }
        m_last_poll_ms = now;

        auto* svc = api::get<GradDiagService>("grad_diag");
        if (svc == nullptr || svc->version != 1 || svc->get_report == nullptr) {
            return;
        }

        const char* raw = svc->get_report();
        std::string next = (raw != nullptr) ? raw : "(null)";
        if (next == m_last_report) {
            return;
        }
        m_last_report = std::move(next);

        while (m_log_el->GetNumChildren(false) > 0) {
            m_log_el->RemoveChild(m_log_el->GetChild(0));
        }
        if (Rml::ElementPtr tn = m_doc->CreateTextNode(m_last_report.c_str())) {
            m_log_el->AppendChild(std::move(tn));
        }
        m_doc->PullToFront();
    }

    bool onEvent(const SDL_Event& event) override {
        if (m_doc == nullptr || !m_doc->IsVisible()) {
            return false;
        }

        if (event.type == SDL_EVENT_FINGER_DOWN || event.type == SDL_EVENT_FINGER_UP) {
            Rml::Context* ctx = api::rml();
            if (ctx == nullptr) {
                return false;
            }
            const Rml::Vector2i dims = ctx->GetDimensions();
            const float x = event.tfinger.x * static_cast<float>(dims.x);
            const float y = event.tfinger.y * static_cast<float>(dims.y);

            const bool on_copy = HitElement(m_copy_btn, x, y);
            const bool on_hide = HitElement(m_hide_btn, x, y);
            if (!on_copy && !on_hide) {
                return false; // Let panel swipe & chat touch pass through freely
            }

            if (event.type == SDL_EVENT_FINGER_UP) {
                if (on_copy) {
                    SDL_SetClipboardText(m_last_report.c_str());
                    if (m_copy_btn != nullptr) {
                        m_copy_btn->SetInnerRML("COPIED!");
                    }
                } else if (on_hide) {
                    m_doc->Hide();
                }
            }
            return true;
        }
        return false;
    }

    void onShutdown() override {
        if (m_doc != nullptr) {
            m_doc->Close();
            m_doc = nullptr;
        }
        m_log_el = nullptr;
        m_copy_btn = nullptr;
        m_hide_btn = nullptr;
    }

private:
    Rml::ElementDocument* m_doc = nullptr;
    Rml::Element* m_log_el = nullptr;
    Rml::Element* m_copy_btn = nullptr;
    Rml::Element* m_hide_btn = nullptr;
    std::string m_last_report;
    Uint64 m_last_poll_ms = 0;
};

} // namespace

REGISTER_MODULE_EX(GradDiagModule, 210, 1011)
