#if !defined(__ANDROID__)
#error "core/render_diag.cpp targets Android only."
#endif

#include "api.h"

#include <SDL3/SDL.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <cstdint>
#include <string>
#include <utility>

struct RenderDiagService {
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

class RenderDiagModule final : public api::Module {
public:
    const char* name() const override { return "render_diag"; }

    void onInit() override {
        TryAttachToHome();
    }

    void onUpdate(float /*dt*/) override {
        if (m_box == nullptr) {
            TryAttachToHome();
            if (m_box == nullptr) {
                return;
            }
        }
        if (m_hidden || m_frozen || m_doc == nullptr || !m_doc->IsVisible() || m_log_el == nullptr) {
            return;
        }

        const Uint64 now = SDL_GetTicks();
        if (now - m_last_poll_ms < 250) {
            return;
        }
        m_last_poll_ms = now;

        auto* svc = api::get<RenderDiagService>("render_diag");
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
        if (m_hidden || m_doc == nullptr || !m_doc->IsVisible() || m_box == nullptr) {
            return false;
        }

        if (event.type == SDL_EVENT_FINGER_DOWN || event.type == SDL_EVENT_FINGER_UP) {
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

            const bool on_freeze = HitElement(m_freeze_btn, x, y);
            const bool on_copy   = HitElement(m_copy_btn, x, y);
            const bool on_hide   = HitElement(m_hide_btn, x, y);
            if (!on_freeze && !on_copy && !on_hide) {
                return false;
            }

            if (event.type == SDL_EVENT_FINGER_UP) {
                if (on_freeze) {
                    m_frozen = !m_frozen;
                    if (m_freeze_btn != nullptr) {
                        m_freeze_btn->SetInnerRML(m_frozen ? "LIVE" : "FREEZE");
                    }
                    m_doc->UpdateDocument();
                } else if (on_copy) {
                    auto* svc = api::get<RenderDiagService>("render_diag");
                    if (!m_frozen && svc != nullptr && svc->version == 1 && svc->get_report != nullptr) {
                        const char* raw = svc->get_report();
                        if (raw != nullptr) {
                            m_last_report = raw;
                        }
                    }
                    SDL_SetClipboardText(m_last_report.c_str());
                    if (m_copy_btn != nullptr) {
                        m_copy_btn->SetInnerRML("COPIED");
                    }
                    m_doc->UpdateDocument();
                } else if (on_hide) {
                    m_hidden = true;
                    m_box->SetProperty("visibility", "hidden");
                    m_doc->UpdateDocument();
                }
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
        m_freeze_btn = nullptr;
        m_copy_btn = nullptr;
        m_hide_btn = nullptr;
    }

private:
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

            // Flat square div (no border-radius, no box-shadow, no overflow clip)
            // so this overlay never adds extra offscreen layers or clip-masks.
            Rml::ElementPtr box = doc->CreateElement("div");
            if (box == nullptr) {
                return;
            }
            box->SetId("rdiag-box");
            box->SetProperty("position", "absolute");
            box->SetProperty("left", "3%");
            box->SetProperty("top", "42dp");
            box->SetProperty("width", "94%");
            box->SetProperty("height", "260dp");
            box->SetProperty("background-color", "rgba(6, 12, 16, 235)");
            box->SetProperty("border-width", "1dp");
            box->SetProperty("border-color", "#45c8f0");
            box->SetProperty("padding", "6dp");
            box->SetProperty("box-sizing", "border-box");
            box->SetProperty("display", "flex");
            box->SetProperty("flex-direction", "column");
            box->SetProperty("z-index", "25000");

            Rml::ElementPtr log_el = doc->CreateElement("div");
            log_el->SetProperty("flex", "1");
            log_el->SetProperty("font-size", "8.5dp");
            log_el->SetProperty("line-height", "11dp");
            log_el->SetProperty("white-space", "pre-wrap");
            log_el->SetProperty("word-break", "break-all");
            log_el->SetProperty("color", "#dcf6ff");

            Rml::ElementPtr row = doc->CreateElement("div");
            row->SetProperty("display", "flex");
            row->SetProperty("flex-direction", "row");
            row->SetProperty("height", "28dp");
            row->SetProperty("margin-top", "4dp");

            auto make_btn = [&](const char* label, const char* bg, bool right_gap) {
                Rml::ElementPtr btn = doc->CreateElement("div");
                btn->SetProperty("flex", "1");
                btn->SetProperty("height", "28dp");
                btn->SetProperty("line-height", "28dp");
                btn->SetProperty("text-align", "center");
                btn->SetProperty("font-size", "11dp");
                btn->SetProperty("background-color", bg);
                btn->SetProperty("color", "#ffffff");
                if (right_gap) {
                    btn->SetProperty("margin-right", "4dp");
                }
                btn->SetInnerRML(label);
                return btn;
            };

            Rml::ElementPtr freeze_btn = make_btn("FREEZE", "#203846", true);
            Rml::ElementPtr copy_btn   = make_btn("COPY",   "#164c60", true);
            Rml::ElementPtr hide_btn   = make_btn("HIDE",   "#4a2028", false);

            m_log_el     = log_el.get();
            m_freeze_btn = freeze_btn.get();
            m_copy_btn   = copy_btn.get();
            m_hide_btn   = hide_btn.get();

            row->AppendChild(std::move(freeze_btn));
            row->AppendChild(std::move(copy_btn));
            row->AppendChild(std::move(hide_btn));

            box->AppendChild(std::move(log_el));
            box->AppendChild(std::move(row));

            m_box = doc->AppendChild(std::move(box));
            m_doc = doc;
            doc->UpdateDocument();
            return;
        }
    }

    Rml::ElementDocument* m_doc = nullptr;
    Rml::Element* m_box = nullptr;
    Rml::Element* m_log_el = nullptr;
    Rml::Element* m_freeze_btn = nullptr;
    Rml::Element* m_copy_btn = nullptr;
    Rml::Element* m_hide_btn = nullptr;
    std::string m_last_report;
    Uint64 m_last_poll_ms = 0;
    bool m_frozen = false;
    bool m_hidden = false;
};

} // namespace

REGISTER_MODULE_EX(RenderDiagModule, 210, 1020)
