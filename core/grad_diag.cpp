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
#include <utility>

struct GradDiagService {
    uint32_t version = 1;
    const char* (*get_report)() = nullptr;
};

namespace {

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
        TryAttachToPanel();
    }

    void onUpdate(float /*dt*/) override {
        if (m_box == nullptr) {
            TryAttachToPanel();
            if (m_box == nullptr) {
                return;
            }
        }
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
        m_doc->UpdateDocument();
    }

    bool onEvent(const SDL_Event& event) override {
        if (m_doc == nullptr || !m_doc->IsVisible() || m_copy_btn == nullptr) {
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

            if (!HitElement(m_copy_btn, x, y)) {
                return false;
            }

            if (event.type == SDL_EVENT_FINGER_UP) {
                SDL_SetClipboardText(m_last_report.c_str());
                m_copy_btn->SetInnerRML("COPIED!");
            }
            return true;
        }
        return false;
    }

    void onShutdown() override {
        if (m_box != nullptr) {
            if (Rml::Element* parent = m_box->GetParentNode()) {
                parent->RemoveChild(m_box);
            }
        }
        m_doc = nullptr;
        m_box = nullptr;
        m_log_el = nullptr;
        m_copy_btn = nullptr;
    }

private:
    void TryAttachToPanel() {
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
            Rml::Element* stage = doc->GetElementById("slide-stage");
            if (stage == nullptr) {
                continue;
            }

            Rml::ElementPtr box = doc->CreateElement("div");
            if (box == nullptr) {
                return;
            }
            box->SetId("gdiag-box");
            box->SetProperty("position", "absolute");
            box->SetProperty("left", "4%");
            box->SetProperty("top", "44dp");
            box->SetProperty("width", "92%");
            box->SetProperty("height", "240dp");
            box->SetProperty("background-color", "rgba(8, 14, 18, 240)");
            box->SetProperty("border-width", "1dp");
            box->SetProperty("border-color", "#52d1ff");
            box->SetProperty("border-radius", "10dp");
            box->SetProperty("padding", "8dp");
            box->SetProperty("box-sizing", "border-box");
            box->SetProperty("display", "flex");
            box->SetProperty("flex-direction", "column");
            box->SetProperty("z-index", "20000");

            Rml::ElementPtr log_el = doc->CreateElement("div");
            log_el->SetProperty("flex", "1");
            log_el->SetProperty("overflow", "hidden");
            log_el->SetProperty("font-size", "9.5dp");
            log_el->SetProperty("line-height", "12.5dp");
            log_el->SetProperty("white-space", "pre-wrap");
            log_el->SetProperty("word-break", "break-all");
            log_el->SetProperty("color", "#dff6ff");

            Rml::ElementPtr copy_btn = doc->CreateElement("div");
            copy_btn->SetProperty("height", "32dp");
            copy_btn->SetProperty("line-height", "32dp");
            copy_btn->SetProperty("text-align", "center");
            copy_btn->SetProperty("font-size", "12dp");
            copy_btn->SetProperty("border-radius", "6dp");
            copy_btn->SetProperty("background-color", "#1c3a47");
            copy_btn->SetProperty("color", "#ffffff");
            copy_btn->SetProperty("margin-top", "6dp");
            copy_btn->SetInnerRML("COPY");

            m_log_el = log_el.get();
            m_copy_btn = copy_btn.get();
            box->AppendChild(std::move(log_el));
            box->AppendChild(std::move(copy_btn));

            m_box = stage->AppendChild(std::move(box));
            m_doc = doc;
            doc->UpdateDocument();
            return;
        }
    }

    Rml::ElementDocument* m_doc = nullptr;
    Rml::Element* m_box = nullptr;
    Rml::Element* m_log_el = nullptr;
    Rml::Element* m_copy_btn = nullptr;
    std::string m_last_report;
    Uint64 m_last_poll_ms = 0;
};

} // namespace

REGISTER_MODULE_EX(GradDiagModule, 210, 1011)
