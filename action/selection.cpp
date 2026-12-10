#if !defined(__ANDROID__)
#error "action/selection.cpp targets Android only."
#endif

#include "api.h"

#include <SDL3/SDL.h>

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/ElementUtilities.h>
#include <RmlUi/Core/Elements/ElementFormControlTextArea.h>
#include <RmlUi/Core/Event.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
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

using ChatHistorySyncFn = void (*)(const char* const* messages, size_t count);
using ChatNewSessionFn  = void (*)();

struct ChatService {
    uint32_t version = 1;
    void (*set_history_callbacks)(ChatHistorySyncFn on_changed, ChatNewSessionFn on_new_chat) = nullptr;
    void (*load_messages)(const char* const* messages, size_t count) = nullptr;
    void (*cancel_touch)() = nullptr;
    bool (*is_scrolling)() = nullptr;
    void (*sync_input_layout)() = nullptr;
    void (*append_ai_message)(const char* text) = nullptr;
};

struct SelectionService {
    uint32_t version = 1;
    bool (*is_active)() = nullptr;
};

namespace {

constexpr const char* kBarId    = "input-bar";
constexpr const char* kScrollId = "input-scroll";
constexpr const char* kInputId  = "message-input";
constexpr const char* kChatId   = "chat-area";

constexpr const char* kHighlightLayerId = "sel-highlight-layer";
constexpr const char* kHandleStartId    = "sel-handle-start";
constexpr const char* kHandleEndId      = "sel-handle-end";
constexpr const char* kToolbarId        = "sel-toolbar";
constexpr const char* kBtnCutId         = "sel-btn-cut";
constexpr const char* kBtnCopyId        = "sel-btn-copy";
constexpr const char* kBtnPasteId       = "sel-btn-paste";
constexpr const char* kBtnSelectAllId   = "sel-btn-select-all";

constexpr Uint64 kLongPressMs            = 520;
constexpr float kLongPressCancelMoveDp   = 12.0f;
constexpr float kHandleHitPadDp          = 18.0f;
constexpr float kToolbarBtnPadDp         = 6.0f;
constexpr float kAutoScrollEdgeDp        = 24.0f;
constexpr float kAutoScrollSpeedDpPerSec = 210.0f;
constexpr float kGeometryEpsilon         = 0.5f;
constexpr Uint64 kClickSuppressMs        = 140;

enum class SelectionMode {
    None,
    InputSelection,
    InputPasteOnly,
    AiSelection
};

enum class DragTarget {
    None,
    StartHandle,
    EndHandle,
    BtnCut,
    BtnCopy,
    BtnPaste,
    BtnSelectAll,
    ToolbarBody
};

struct VisualLine {
    int begin_byte = 0;
    int end_byte = 0;  // exclusive, before trailing '\n'
    int next_byte = 0; // start of next line
    float width = 0.0f;
};

struct CaretGeometry {
    float x = 0.0f;
    float top_y = 0.0f;
    float bottom_y = 0.0f;
};

struct SelectionState {
    Rml::ElementDocument* doc = nullptr;
    Rml::Element* bar = nullptr;
    Rml::Element* input_scroll = nullptr;
    Rml::ElementFormControlTextArea* input = nullptr;
    Rml::Element* chat = nullptr;

    Rml::Element* highlight_layer = nullptr;
    Rml::Element* handle_start = nullptr;
    Rml::Element* handle_end = nullptr;
    Rml::Element* toolbar = nullptr;
    Rml::Element* btn_cut = nullptr;
    Rml::Element* btn_copy = nullptr;
    Rml::Element* btn_paste = nullptr;
    Rml::Element* btn_select_all = nullptr;

    SelectionMode mode = SelectionMode::None;
    Rml::Element* ai_target = nullptr;
    int sel_start = 0;
    int sel_end = 0;

    // Cached target box to refresh overlay if keyboard/scroll shifts layout
    float cached_origin_x = 0.0f;
    float cached_origin_y = 0.0f;
    float cached_scroll_top = 0.0f;
    size_t cached_text_len = 0;

    // Pending long-press observer (passive while mode == None)
    bool lp_pending = false;
    bool lp_on_input = false;
    Rml::Element* lp_ai_target = nullptr;
    SDL_TouchID lp_touch_id = 0;
    SDL_FingerID lp_finger_id = 0;
    float lp_x = 0.0f;
    float lp_y = 0.0f;
    Uint64 lp_start_ms = 0;

    // Active drag / button press while selection is visible
    DragTarget drag_target = DragTarget::None;
    SDL_TouchID drag_touch_id = 0;
    SDL_FingerID drag_finger_id = 0;
    float drag_x = 0.0f;
    float drag_y = 0.0f;
    float drag_offset_y = 0.0f;

    // Block stray release immediately after long-press triggers
    bool swallow_lp_release = false;
    SDL_TouchID swallow_touch_id = 0;
    SDL_FingerID swallow_finger_id = 0;

    Uint64 suppress_click_until_ms = 0;
};

SelectionState g_sel;

// -----------------------------------------------------------------------------
// Dynamic Service Bridges (Optional — Safe When Other Modules Are Absent)
// -----------------------------------------------------------------------------

ChatService* GetChatService() {
    auto* svc = api::get<ChatService>("chat");
    return (svc != nullptr && svc->version == 1) ? svc : nullptr;
}

KeyboardService* GetKeyboardService() {
    auto* svc = api::get<KeyboardService>("keyboard");
    return (svc != nullptr && svc->version == 1) ? svc : nullptr;
}

void ChatCancelTouch() {
    if (ChatService* chat = GetChatService(); chat != nullptr && chat->cancel_touch != nullptr) {
        chat->cancel_touch();
    }
}

bool ChatIsScrolling() {
    if (ChatService* chat = GetChatService(); chat != nullptr && chat->is_scrolling != nullptr) {
        return chat->is_scrolling();
    }
    return false;
}

void ChatSyncInputLayout() {
    if (ChatService* chat = GetChatService(); chat != nullptr && chat->sync_input_layout != nullptr) {
        chat->sync_input_layout();
    }
}

void RefreshKeyboardInsets() {
    if (KeyboardService* kb = GetKeyboardService(); kb != nullptr && kb->refresh_insets != nullptr) {
        kb->refresh_insets();
    }
}

// -----------------------------------------------------------------------------
// Basic Helpers & Document Binding
// -----------------------------------------------------------------------------

bool IsOverlayActive() {
    Rml::Context* ctx = api::rml();
    if (ctx == nullptr) {
        return false;
    }
    const int count = ctx->GetNumDocuments();
    for (int i = 0; i < count; ++i) {
        Rml::ElementDocument* doc = ctx->GetDocument(i);
        if (doc != nullptr && doc != g_sel.doc && doc->IsVisible()) {
            return true;
        }
    }
    return false;
}

float GetDpRatio() {
    if (g_sel.doc != nullptr) {
        if (Rml::Context* ctx = g_sel.doc->GetContext()) {
            return std::max(ctx->GetDensityIndependentPixelRatio(), 1.0f);
        }
    }
    return std::max(api::dpi(), 1.0f);
}

Rml::String Pixels(float value) {
    return std::to_string(value) + "px";
}

bool IsPointInElement(Rml::Element* el, float x, float y, float pad) {
    if (el == nullptr || !el->IsVisible()) {
        return false;
    }
    const Rml::Vector2f pos = el->GetAbsoluteOffset(Rml::BoxArea::Border);
    const Rml::Vector2f sz  = el->GetBox().GetSize(Rml::BoxArea::Border);
    if (sz.x <= 0.0f || sz.y <= 0.0f) {
        return false;
    }
    return x >= pos.x - pad &&
           x <= pos.x + sz.x + pad &&
           y >= pos.y - pad &&
           y <= pos.y + sz.y + pad;
}

bool IsDescendantOf(Rml::Element* el, Rml::Element* ancestor) {
    while (el != nullptr) {
        if (el == ancestor) {
            return true;
        }
        el = el->GetParentNode();
    }
    return false;
}

bool BindFromContext() {
    Rml::Context* ctx = api::rml();
    if (ctx == nullptr) {
        return false;
    }

    const int doc_count = ctx->GetNumDocuments();
    for (int i = 0; i < doc_count; ++i) {
        Rml::ElementDocument* doc = ctx->GetDocument(i);
        if (doc == nullptr) {
            continue;
        }

        Rml::Element* bar     = doc->GetElementById(kBarId);
        Rml::Element* scroll  = doc->GetElementById(kScrollId);
        Rml::Element* input   = doc->GetElementById(kInputId);
        Rml::Element* chat    = doc->GetElementById(kChatId);
        Rml::Element* hl      = doc->GetElementById(kHighlightLayerId);
        Rml::Element* h_start = doc->GetElementById(kHandleStartId);
        Rml::Element* h_end   = doc->GetElementById(kHandleEndId);
        Rml::Element* toolbar = doc->GetElementById(kToolbarId);
        Rml::Element* b_cut   = doc->GetElementById(kBtnCutId);
        Rml::Element* b_copy  = doc->GetElementById(kBtnCopyId);
        Rml::Element* b_paste = doc->GetElementById(kBtnPasteId);
        Rml::Element* b_all   = doc->GetElementById(kBtnSelectAllId);

        if (bar == nullptr || scroll == nullptr || input == nullptr ||
            input->GetTagName() != "textarea" || chat == nullptr ||
            hl == nullptr || h_start == nullptr || h_end == nullptr ||
            toolbar == nullptr || b_cut == nullptr || b_copy == nullptr ||
            b_paste == nullptr || b_all == nullptr) {
            continue;
        }

        g_sel.doc             = doc;
        g_sel.bar             = bar;
        g_sel.input_scroll    = scroll;
        g_sel.input           = static_cast<Rml::ElementFormControlTextArea*>(input);
        g_sel.chat            = chat;
        g_sel.highlight_layer = hl;
        g_sel.handle_start    = h_start;
        g_sel.handle_end      = h_end;
        g_sel.toolbar         = toolbar;
        g_sel.btn_cut         = b_cut;
        g_sel.btn_copy        = b_copy;
        g_sel.btn_paste       = b_paste;
        g_sel.btn_select_all  = b_all;
        return true;
    }
    return false;
}

Rml::ElementText* GetTextChild(Rml::Element* container) {
    if (container == nullptr) {
        return nullptr;
    }
    const int count = container->GetNumChildren(true);
    for (int i = 0; i < count; ++i) {
        Rml::Element* child = container->GetChild(i);
        if (child != nullptr && child->GetTagName() == "#text") {
            return static_cast<Rml::ElementText*>(child);
        }
    }
    return nullptr;
}

Rml::Element* FindAiMessageAtPoint(float x, float y) {
    if (g_sel.chat == nullptr) {
        return nullptr;
    }
    const Rml::Vector2f pt{x, y};
    const int count = g_sel.chat->GetNumChildren(false);
    for (int i = 0; i < count; ++i) {
        Rml::Element* child = g_sel.chat->GetChild(i);
        if (child != nullptr &&
            child->IsClassSet("ai-message") &&
            child->IsPointWithinElement(pt)) {
            return child;
        }
    }
    return nullptr;
}

bool IsAiTargetAlive(Rml::Element* target) {
    if (target == nullptr || g_sel.chat == nullptr) {
        return false;
    }
    const int count = g_sel.chat->GetNumChildren(false);
    for (int i = 0; i < count; ++i) {
        if (g_sel.chat->GetChild(i) == target) {
            return true;
        }
    }
    return false;
}

// -----------------------------------------------------------------------------
// UTF-8 Helpers & Word Boundary Selection
// -----------------------------------------------------------------------------

int NextUtf8Index(const Rml::String& text, int idx) {
    const int len = static_cast<int>(text.size());
    if (idx >= len) {
        return len;
    }
    ++idx;
    while (idx < len &&
           (static_cast<unsigned char>(text[static_cast<size_t>(idx)]) & 0xC0u) == 0x80u) {
        ++idx;
    }
    return idx;
}

int PrevUtf8Index(const Rml::String& text, int idx) {
    if (idx <= 0) {
        return 0;
    }
    --idx;
    while (idx > 0 &&
           (static_cast<unsigned char>(text[static_cast<size_t>(idx)]) & 0xC0u) == 0x80u) {
        --idx;
    }
    return idx;
}

int ClampUtf8Boundary(const Rml::String& text, int idx) {
    const int len = static_cast<int>(text.size());
    idx = std::clamp(idx, 0, len);
    while (idx > 0 && idx < len &&
           (static_cast<unsigned char>(text[static_cast<size_t>(idx)]) & 0xC0u) == 0x80u) {
        --idx;
    }
    return idx;
}

bool IsWordCharAt(const Rml::String& text, int idx) {
    if (idx < 0 || idx >= static_cast<int>(text.size())) {
        return false;
    }
    const unsigned char c = static_cast<unsigned char>(text[static_cast<size_t>(idx)]);
    if (c >= 0x80u) {
        return true; // Non-ASCII UTF-8 letters (e.g. Hindi/Devanagari)
    }
    return std::isalnum(c) != 0 || c == '_';
}

bool IsSpaceAt(const Rml::String& text, int idx) {
    if (idx < 0 || idx >= static_cast<int>(text.size())) {
        return true;
    }
    const unsigned char c = static_cast<unsigned char>(text[static_cast<size_t>(idx)]);
    return c < 0x80u && std::isspace(c) != 0;
}

std::pair<int, int> FindWordRangeAt(const Rml::String& text, int caret) {
    const int len = static_cast<int>(text.size());
    if (len == 0) {
        return {0, 0};
    }

    int probe = ClampUtf8Boundary(text, caret);
    if (probe >= len) {
        probe = PrevUtf8Index(text, len);
    }

    if (!IsWordCharAt(text, probe) && probe > 0) {
        const int prev = PrevUtf8Index(text, probe);
        if (IsWordCharAt(text, prev)) {
            probe = prev;
        }
    }

    if (IsWordCharAt(text, probe)) {
        int start = probe;
        while (start > 0) {
            const int prev = PrevUtf8Index(text, start);
            if (!IsWordCharAt(text, prev)) {
                break;
            }
            start = prev;
        }

        int end = NextUtf8Index(text, probe);
        while (end < len && IsWordCharAt(text, end)) {
            end = NextUtf8Index(text, end);
        }
        return {start, end};
    }

    if (!IsSpaceAt(text, probe)) {
        return {probe, NextUtf8Index(text, probe)};
    }

    int scan = probe;
    while (scan < len && IsSpaceAt(text, scan)) {
        scan = NextUtf8Index(text, scan);
    }
    if (scan < len) {
        return FindWordRangeAt(text, scan);
    }

    scan = probe;
    while (scan > 0) {
        scan = PrevUtf8Index(text, scan);
        if (!IsSpaceAt(text, scan)) {
            return FindWordRangeAt(text, scan);
        }
    }

    return {0, len};
}

// -----------------------------------------------------------------------------
// Clipboard Helpers (SDL3 Native Android Clipboard)
// -----------------------------------------------------------------------------

bool HasNonEmptyClipboard() {
    if (!SDL_HasClipboardText()) {
        return false;
    }
    char* raw = SDL_GetClipboardText();
    if (raw == nullptr) {
        return false;
    }
    const bool non_empty = (raw[0] != '\0');
    SDL_free(raw);
    return non_empty;
}

std::string ReadNormalizedClipboard() {
    char* raw = SDL_GetClipboardText();
    if (raw == nullptr) {
        return {};
    }

    std::string out;
    out.reserve(std::strlen(raw));
    for (const char* p = raw; *p != '\0'; ++p) {
        if (*p == '\r') {
            out.push_back('\n');
            if (*(p + 1) == '\n') {
                ++p;
            }
        } else {
            out.push_back(*p);
        }
    }
    SDL_free(raw);
    return out;
}

// -----------------------------------------------------------------------------
// Exact Visual Line Layout & Pixel <-> Byte Index Mapping
// -----------------------------------------------------------------------------

struct TextLayoutInfo {
    Rml::Element* container = nullptr;
    Rml::Element* clip_container = nullptr;
    Rml::ElementText* text_el = nullptr;
    Rml::Vector2f origin{0.0f, 0.0f};
    float content_width = 0.0f;
    float line_height = 0.0f;
    std::vector<VisualLine> lines;
};

bool BuildTextLayout(
    Rml::Element* container,
    Rml::Element* clip_container,
    bool is_textarea,
    TextLayoutInfo& out) {
    if (container == nullptr || clip_container == nullptr) {
        return false;
    }

    Rml::ElementText* text_el = GetTextChild(container);
    if (text_el == nullptr) {
        return false;
    }

    const float content_width = container->GetBox().GetSize(Rml::BoxArea::Content).x;
    const float line_height   = std::max(container->GetLineHeight(), text_el->GetLineHeight());

    if (content_width <= kGeometryEpsilon || line_height <= kGeometryEpsilon) {
        return false;
    }

    const float cursor_width = is_textarea
        ? std::round(Rml::ElementUtilities::GetDensityIndependentPixelRatio(text_el))
        : 0.0f;

    const float max_line_width = std::max(1.0f, content_width - cursor_width);
    const Rml::String& text = text_el->GetText();

    out.container      = container;
    out.clip_container = clip_container;
    out.text_el        = text_el;
    out.origin         = container->GetAbsoluteOffset(Rml::BoxArea::Content);
    out.content_width  = content_width;
    out.line_height    = line_height;
    out.lines.clear();

    if (text.empty()) {
        out.lines.push_back(VisualLine{0, 0, 0, 0.0f});
        return true;
    }

    int line_begin = 0;
    bool last_line = false;
    bool trailing_empty = false;

    do {
        Rml::String line_content;
        int line_size = 0;
        float line_width = 0.0f;

        last_line = text_el->GenerateLine(
            line_content, line_size, line_width,
            line_begin, max_line_width, 0.0f,
            false, false, false);

        int editable_len = static_cast<int>(line_content.size());
        bool ended_newline = false;
        if (!line_content.empty() && line_content.back() == '\n') {
            --editable_len;
            ended_newline = true;
        }

        const size_t space_begin = std::min(
            text.size(),
            static_cast<size_t>(line_begin + std::max(editable_len, 0)));

        const size_t found = text.find_first_not_of(' ', space_begin);
        const size_t space_end = found == Rml::String::npos ? text.size() : found;
        const size_t trailing_spaces = space_end - space_begin;

        if (trailing_spaces > 0) {
            line_size += static_cast<int>(trailing_spaces);
            if (space_end < text.size() && text[space_end] == '\n') {
                ++line_size;
                ended_newline = true;
            }
            if (space_end == text.size()) {
                last_line = true;
            }
        }

        if (line_size <= 0) {
            out.lines.push_back(VisualLine{line_begin, line_begin, line_begin, 0.0f});
            trailing_empty = true;
            break;
        }

        const int next_begin = std::min(static_cast<int>(text.size()), line_begin + line_size);

        int visible_end = next_begin;
        if (ended_newline && visible_end > line_begin &&
            text[static_cast<size_t>(visible_end - 1)] == '\n') {
            --visible_end;
        }

        out.lines.push_back(VisualLine{line_begin, visible_end, next_begin, line_width});
        line_begin = next_begin;
    } while (!last_line && line_begin < static_cast<int>(text.size()));

    if (!trailing_empty &&
        !text.empty() &&
        text.back() == '\n' &&
        line_begin >= static_cast<int>(text.size())) {
        const int end_idx = static_cast<int>(text.size());
        out.lines.push_back(VisualLine{end_idx, end_idx, end_idx, 0.0f});
    }

    return !out.lines.empty();
}

int HitTestByteIndex(const TextLayoutInfo& layout, float px, float py) {
    if (layout.lines.empty() || layout.text_el == nullptr) {
        return 0;
    }

    const Rml::String& text = layout.text_el->GetText();
    const float local_x = px - layout.origin.x;
    const float local_y = py - layout.origin.y;

    const int max_line = static_cast<int>(layout.lines.size()) - 1;
    const int line_idx = std::clamp(
        static_cast<int>(std::floor(local_y / layout.line_height)),
        0, max_line);

    const VisualLine& line = layout.lines[static_cast<size_t>(line_idx)];
    if (line.begin_byte >= line.end_byte || local_x <= 0.0f) {
        return line.begin_byte;
    }

    int best_idx = line.begin_byte;
    float prev_w = 0.0f;
    int curr = line.begin_byte;

    while (curr < line.end_byte) {
        const int next = NextUtf8Index(text, curr);
        const Rml::StringView seg(
            text,
            static_cast<size_t>(line.begin_byte),
            static_cast<size_t>(next - line.begin_byte));

        const float w = static_cast<float>(
            Rml::ElementUtilities::GetStringWidth(layout.text_el, seg));

        const float mid = (prev_w + w) * 0.5f;
        if (local_x < mid) {
            return curr;
        }

        best_idx = next;
        prev_w = w;
        curr = next;
    }

    return best_idx;
}

CaretGeometry MeasureCaret(const TextLayoutInfo& layout, int byte_idx, bool prefer_line_end) {
    CaretGeometry geo{};
    if (layout.lines.empty() || layout.text_el == nullptr) {
        return geo;
    }

    const Rml::String& text = layout.text_el->GetText();
    byte_idx = ClampUtf8Boundary(text, byte_idx);

    size_t chosen = layout.lines.size() - 1;
    for (size_t i = 0; i < layout.lines.size(); ++i) {
        const VisualLine& line = layout.lines[i];
        if (byte_idx < line.begin_byte || byte_idx < line.end_byte) {
            chosen = i;
            break;
        }
        if (byte_idx == line.end_byte) {
            const bool is_last = (i + 1 == layout.lines.size());
            const bool has_next_same_start =
                !is_last && layout.lines[i + 1].begin_byte == byte_idx;
            if (prefer_line_end || is_last || !has_next_same_start) {
                chosen = i;
                break;
            }
        }
    }

    const VisualLine& line = layout.lines[chosen];
    const int clamped = std::clamp(byte_idx, line.begin_byte, line.end_byte);
    float x_off = 0.0f;
    if (clamped > line.begin_byte) {
        const Rml::StringView seg(
            text,
            static_cast<size_t>(line.begin_byte),
            static_cast<size_t>(clamped - line.begin_byte));
        x_off = static_cast<float>(
            Rml::ElementUtilities::GetStringWidth(layout.text_el, seg));
    }

    geo.x        = layout.origin.x + x_off;
    geo.top_y    = layout.origin.y + static_cast<float>(chosen) * layout.line_height;
    geo.bottom_y = geo.top_y + layout.line_height;
    return geo;
}

// -----------------------------------------------------------------------------
// Overlay Rendering (Highlight Rects, Handles, Floating Toolbar)
// -----------------------------------------------------------------------------

void ClearHighlightRects() {
    if (g_sel.highlight_layer == nullptr) {
        return;
    }
    while (g_sel.highlight_layer->GetNumChildren(false) > 0) {
        g_sel.highlight_layer->RemoveChild(g_sel.highlight_layer->GetChild(0));
    }
}

void HideOverlayElements() {
    ClearHighlightRects();

    if (g_sel.handle_start != nullptr) {
        g_sel.handle_start->SetClass("hidden", true);
    }
    if (g_sel.handle_end != nullptr) {
        g_sel.handle_end->SetClass("hidden", true);
    }
    if (g_sel.toolbar != nullptr) {
        g_sel.toolbar->SetClass("hidden", true);
    }
}

void ClearSelection(bool clear_native_textarea_selection) {
    g_sel.mode        = SelectionMode::None;
    g_sel.ai_target   = nullptr;
    g_sel.sel_start   = 0;
    g_sel.sel_end     = 0;
    g_sel.drag_target = DragTarget::None;
    g_sel.lp_pending  = false;

    if (clear_native_textarea_selection && g_sel.input != nullptr) {
        int s = 0;
        int e = 0;
        g_sel.input->GetSelection(&s, &e, nullptr);
        if (s != e) {
            g_sel.input->SetSelectionRange(e, e);
        }
    }

    HideOverlayElements();

    if (g_sel.doc != nullptr) {
        g_sel.doc->UpdateDocument();
    }
}

void ConfigureToolbarButtons(bool show_cut, bool show_copy, bool show_paste, bool show_select_all) {
    struct BtnItem {
        Rml::Element* el;
        bool visible;
    };

    const BtnItem items[] = {
        {g_sel.btn_cut, show_cut},
        {g_sel.btn_copy, show_copy},
        {g_sel.btn_paste, show_paste},
        {g_sel.btn_select_all, show_select_all}
    };

    bool any_shown = false;
    for (const BtnItem& item : items) {
        if (item.el == nullptr) {
            continue;
        }
        item.el->SetClass("hidden", !item.visible);
        item.el->SetClass("sep", item.visible && any_shown);
        if (item.visible) {
            any_shown = true;
        }
    }
}

void PlaceToolbarAt(float anchor_center_x, float anchor_top_y, float anchor_bottom_y, bool force_above_bar) {
    if (g_sel.toolbar == nullptr || g_sel.doc == nullptr) {
        return;
    }

    Rml::Context* ctx = g_sel.doc->GetContext();
    if (ctx == nullptr) {
        return;
    }

    const Rml::Vector2i dims = ctx->GetDimensions();
    const float dp = GetDpRatio();

    // Unhide first so UpdateDocument resolves exact auto toolbar width
    g_sel.toolbar->SetClass("hidden", false);
    g_sel.doc->UpdateDocument();

    const Rml::Vector2f tb_sz = g_sel.toolbar->GetBox().GetSize(Rml::BoxArea::Border);
    const float tb_w     = std::max(tb_sz.x, 42.0f * dp);
    const float tb_h     = std::max(tb_sz.y, 36.0f * dp);
    const float edge_pad = 10.0f * dp;
    const float gap      = 10.0f * dp;

    float left = anchor_center_x - tb_w * 0.5f;
    left = std::clamp(left, edge_pad, std::max(edge_pad, static_cast<float>(dims.x) - tb_w - edge_pad));

    float top = anchor_top_y - tb_h - gap;

    if (force_above_bar && g_sel.bar != nullptr) {
        const float bar_top = g_sel.bar->GetAbsoluteOffset(Rml::BoxArea::Border).y;
        top = std::min(top, bar_top - tb_h - gap);
    }

    float min_top = 42.0f * dp;
    if (KeyboardService* kb = GetKeyboardService();
        kb != nullptr && kb->top_inset > kGeometryEpsilon) {
        min_top = std::max(min_top, kb->top_inset + 8.0f * dp);
    }

    if (top < min_top) {
        if (force_above_bar) {
            top = min_top;
        } else {
            top = anchor_bottom_y + 28.0f * dp;
        }
    }

    const float max_top = std::max(min_top, static_cast<float>(dims.y) - tb_h - edge_pad);
    top = std::clamp(top, min_top, max_top);

    g_sel.toolbar->SetProperty("left", Pixels(left));
    g_sel.toolbar->SetProperty("top", Pixels(top));
}

void RefreshSelectionVisuals() {
    if (g_sel.doc == nullptr || g_sel.mode == SelectionMode::None) {
        return;
    }

    const float dp = GetDpRatio();

    // Mode 1: Empty input box -> Paste-only floating bar above #input-bar
    if (g_sel.mode == SelectionMode::InputPasteOnly) {
        if (g_sel.bar == nullptr || !g_sel.bar->IsClassSet("expanded") || !HasNonEmptyClipboard()) {
            ClearSelection(false);
            return;
        }

        ClearHighlightRects();
        g_sel.handle_start->SetClass("hidden", true);
        g_sel.handle_end->SetClass("hidden", true);

        ConfigureToolbarButtons(false, false, true, false);

        const Rml::Vector2f bar_pos = g_sel.bar->GetAbsoluteOffset(Rml::BoxArea::Border);
        const Rml::Vector2f bar_sz  = g_sel.bar->GetBox().GetSize(Rml::BoxArea::Border);
        PlaceToolbarAt(
            bar_pos.x + bar_sz.x * 0.5f,
            bar_pos.y,
            bar_pos.y + bar_sz.y,
            true);

        g_sel.cached_origin_x = bar_pos.x;
        g_sel.cached_origin_y = bar_pos.y;
        g_sel.doc->UpdateDocument();
        return;
    }

    const bool is_input = (g_sel.mode == SelectionMode::InputSelection);
    if (is_input && (g_sel.bar == nullptr || !g_sel.bar->IsClassSet("expanded"))) {
        ClearSelection(false);
        return;
    }
    if (!is_input && !IsAiTargetAlive(g_sel.ai_target)) {
        ClearSelection(false);
        return;
    }

    TextLayoutInfo layout{};
    const bool built = is_input
        ? BuildTextLayout(g_sel.input, g_sel.input_scroll, true, layout)
        : BuildTextLayout(g_sel.ai_target, g_sel.chat, false, layout);

    if (!built || layout.text_el == nullptr) {
        ClearSelection(false);
        return;
    }

    const Rml::String& text = layout.text_el->GetText();
    const int len = static_cast<int>(text.size());
    if (len == 0) {
        ClearSelection(false);
        return;
    }

    g_sel.sel_start = ClampUtf8Boundary(text, g_sel.sel_start);
    g_sel.sel_end   = ClampUtf8Boundary(text, g_sel.sel_end);
    if (g_sel.sel_start > g_sel.sel_end) {
        std::swap(g_sel.sel_start, g_sel.sel_end);
    }
    if (g_sel.sel_start == g_sel.sel_end) {
        if (g_sel.sel_end < len) {
            g_sel.sel_end = NextUtf8Index(text, g_sel.sel_start);
        } else {
            g_sel.sel_start = PrevUtf8Index(text, g_sel.sel_end);
        }
    }

    if (is_input && g_sel.input != nullptr) {
        g_sel.input->SetSelectionRange(g_sel.sel_start, g_sel.sel_end);
    }

    const Rml::Vector2f clip_pos = layout.clip_container->GetAbsoluteOffset(Rml::BoxArea::Content);
    const Rml::Vector2f clip_sz  = layout.clip_container->GetBox().GetSize(Rml::BoxArea::Content);
    const float clip_left   = clip_pos.x;
    const float clip_top    = clip_pos.y;
    const float clip_right  = clip_pos.x + clip_sz.x;
    const float clip_bottom = clip_pos.y + clip_sz.y;

    // 1. Render clipped highlight rectangles
    ClearHighlightRects();

    float vis_min_x = clip_right;
    float vis_max_x = clip_left;
    float vis_min_y = clip_bottom;
    float vis_max_y = clip_top;
    bool any_visible_rect = false;

    for (size_t i = 0; i < layout.lines.size(); ++i) {
        const VisualLine& line = layout.lines[i];
        const bool overlaps =
            (g_sel.sel_start <= line.end_byte && g_sel.sel_end >= line.begin_byte) &&
            !(g_sel.sel_end == line.begin_byte && line.begin_byte < line.end_byte) &&
            !(g_sel.sel_start == line.end_byte && g_sel.sel_end == line.end_byte);

        if (!overlaps) {
            continue;
        }

        const int s = std::clamp(g_sel.sel_start, line.begin_byte, line.end_byte);
        const int e = std::clamp(g_sel.sel_end, line.begin_byte, line.end_byte);

        const bool crosses_newline = (g_sel.sel_end > line.end_byte);
        if (s == e && !crosses_newline) {
            continue;
        }

        float x1 = layout.origin.x;
        if (s > line.begin_byte) {
            const Rml::StringView seg(
                text,
                static_cast<size_t>(line.begin_byte),
                static_cast<size_t>(s - line.begin_byte));
            x1 += static_cast<float>(Rml::ElementUtilities::GetStringWidth(layout.text_el, seg));
        }

        float x2 = layout.origin.x;
        if (e > line.begin_byte) {
            const Rml::StringView seg(
                text,
                static_cast<size_t>(line.begin_byte),
                static_cast<size_t>(e - line.begin_byte));
            x2 += static_cast<float>(Rml::ElementUtilities::GetStringWidth(layout.text_el, seg));
        }
        if (crosses_newline) {
            x2 += 6.0f * dp;
        }

        const float y1 = layout.origin.y + static_cast<float>(i) * layout.line_height;
        const float y2 = y1 + layout.line_height;

        const float rx1 = std::max(x1, clip_left);
        const float rx2 = std::min(x2, clip_right);
        const float ry1 = std::max(y1, clip_top);
        const float ry2 = std::min(y2, clip_bottom);

        if (rx2 > rx1 + 0.5f && ry2 > ry1 + 0.5f) {
            if (Rml::ElementPtr rect = g_sel.doc->CreateElement("div")) {
                rect->SetClass("sel-highlight-rect", true);
                rect->SetProperty("left", Pixels(rx1));
                rect->SetProperty("top", Pixels(ry1));
                rect->SetProperty("width", Pixels(rx2 - rx1));
                rect->SetProperty("height", Pixels(ry2 - ry1));
                g_sel.highlight_layer->AppendChild(std::move(rect));
            }

            vis_min_x = std::min(vis_min_x, rx1);
            vis_max_x = std::max(vis_max_x, rx2);
            vis_min_y = std::min(vis_min_y, ry1);
            vis_max_y = std::max(vis_max_y, ry2);
            any_visible_rect = true;
        }
    }

    // 2. Position start & end draggable handles
    const CaretGeometry start_geo = MeasureCaret(layout, g_sel.sel_start, false);
    const CaretGeometry end_geo   = MeasureCaret(layout, g_sel.sel_end, true);

    const float half_handle_w       = 11.0f * dp;
    const float handle_stem_overlap = 2.0f * dp;

    const auto position_handle =
        [clip_top, clip_bottom, half_handle_w, handle_stem_overlap](
            Rml::Element* handle, const CaretGeometry& geo) {
            if (handle == nullptr) {
                return;
            }
            const bool visible =
                geo.bottom_y >= clip_top - 4.0f &&
                geo.top_y <= clip_bottom + 4.0f;

            if (!visible) {
                handle->SetClass("hidden", true);
                return;
            }

            handle->SetClass("hidden", false);
            handle->SetProperty("left", Pixels(geo.x - half_handle_w));
            handle->SetProperty("top", Pixels(geo.bottom_y - handle_stem_overlap));
        };

    position_handle(g_sel.handle_start, start_geo);
    position_handle(g_sel.handle_end, end_geo);

    // 3. Position floating action toolbar
    const bool all_selected = (g_sel.sel_start == 0 && g_sel.sel_end == len);
    if (is_input) {
        ConfigureToolbarButtons(true, true, HasNonEmptyClipboard(), !all_selected);
    } else {
        ConfigureToolbarButtons(false, true, false, !all_selected);
    }

    const float anchor_cx  = any_visible_rect ? (vis_min_x + vis_max_x) * 0.5f : (clip_left + clip_right) * 0.5f;
    const float anchor_top = any_visible_rect ? vis_min_y : clip_top;
    const float anchor_bot = any_visible_rect ? vis_max_y : clip_bottom;

    PlaceToolbarAt(anchor_cx, anchor_top, anchor_bot, is_input);

    g_sel.cached_origin_x   = layout.origin.x;
    g_sel.cached_origin_y   = layout.origin.y;
    g_sel.cached_scroll_top = layout.clip_container->GetScrollTop();
    g_sel.cached_text_len   = text.size();

    g_sel.doc->UpdateDocument();
}

// -----------------------------------------------------------------------------
// Clipboard Actions (Cut / Copy / Paste / Select All)
// -----------------------------------------------------------------------------

void ClearImeComposition() {
    SDL_Window* win = api::window();
    if (win == nullptr) {
        win = SDL_GetKeyboardFocus();
    }
    if (win != nullptr) {
        SDL_ClearComposition(win);
    }
}

void ExecuteCut() {
    if (g_sel.mode != SelectionMode::InputSelection || g_sel.input == nullptr) {
        return;
    }

    const Rml::String val = g_sel.input->GetValue();
    const int s = std::clamp(g_sel.sel_start, 0, static_cast<int>(val.size()));
    const int e = std::clamp(g_sel.sel_end, s, static_cast<int>(val.size()));
    if (e <= s) {
        return;
    }

    const Rml::String selected =
        val.substr(static_cast<size_t>(s), static_cast<size_t>(e - s));
    SDL_SetClipboardText(selected.c_str());

    const Rml::String updated =
        val.substr(0, static_cast<size_t>(s)) +
        val.substr(static_cast<size_t>(e));

    ClearImeComposition();
    ClearSelection(false);

    g_sel.input->SetValue(updated);
    g_sel.input->Focus();
    g_sel.input->SetSelectionRange(s, s);

    ChatSyncInputLayout();
    RefreshKeyboardInsets();
    g_sel.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
}

void ExecuteCopy() {
    if (g_sel.mode == SelectionMode::InputSelection && g_sel.input != nullptr) {
        const Rml::String val = g_sel.input->GetValue();
        const int s = std::clamp(g_sel.sel_start, 0, static_cast<int>(val.size()));
        const int e = std::clamp(g_sel.sel_end, s, static_cast<int>(val.size()));
        if (e > s) {
            const Rml::String selected =
                val.substr(static_cast<size_t>(s), static_cast<size_t>(e - s));
            SDL_SetClipboardText(selected.c_str());
        }
        ClearSelection(true);
        g_sel.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
        return;
    }

    if (g_sel.mode == SelectionMode::AiSelection && IsAiTargetAlive(g_sel.ai_target)) {
        if (Rml::ElementText* text_el = GetTextChild(g_sel.ai_target)) {
            const Rml::String& val = text_el->GetText();
            const int s = std::clamp(g_sel.sel_start, 0, static_cast<int>(val.size()));
            const int e = std::clamp(g_sel.sel_end, s, static_cast<int>(val.size()));
            if (e > s) {
                const Rml::String selected =
                    val.substr(static_cast<size_t>(s), static_cast<size_t>(e - s));
                SDL_SetClipboardText(selected.c_str());
            }
        }
        ClearSelection(false);
        g_sel.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
    }
}

void ExecutePaste() {
    if ((g_sel.mode != SelectionMode::InputSelection &&
         g_sel.mode != SelectionMode::InputPasteOnly) ||
        g_sel.input == nullptr) {
        return;
    }

    const std::string clip = ReadNormalizedClipboard();
    if (clip.empty()) {
        ClearSelection(true);
        return;
    }

    const Rml::String val = g_sel.input->GetValue();
    int s = 0;
    int e = 0;
    if (g_sel.mode == SelectionMode::InputSelection) {
        s = std::clamp(g_sel.sel_start, 0, static_cast<int>(val.size()));
        e = std::clamp(g_sel.sel_end, s, static_cast<int>(val.size()));
    } else {
        g_sel.input->GetSelection(&s, &e, nullptr);
        s = std::clamp(s, 0, static_cast<int>(val.size()));
        e = std::clamp(e, s, static_cast<int>(val.size()));
    }

    const Rml::String updated =
        val.substr(0, static_cast<size_t>(s)) +
        Rml::String(clip.c_str(), clip.size()) +
        val.substr(static_cast<size_t>(e));

    const int new_caret = s + static_cast<int>(clip.size());

    ClearImeComposition();
    ClearSelection(false);

    g_sel.input->SetValue(updated);
    g_sel.input->Focus();
    g_sel.input->SetSelectionRange(new_caret, new_caret);

    ChatSyncInputLayout();
    RefreshKeyboardInsets();
    g_sel.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
}

void ExecuteSelectAll() {
    if (g_sel.mode == SelectionMode::InputSelection && g_sel.input != nullptr) {
        const int len = static_cast<int>(g_sel.input->GetValue().size());
        if (len > 0) {
            g_sel.sel_start = 0;
            g_sel.sel_end   = len;
            RefreshSelectionVisuals();
        }
        g_sel.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
        return;
    }

    if (g_sel.mode == SelectionMode::AiSelection && IsAiTargetAlive(g_sel.ai_target)) {
        if (Rml::ElementText* text_el = GetTextChild(g_sel.ai_target)) {
            const int len = static_cast<int>(text_el->GetText().size());
            if (len > 0) {
                g_sel.sel_start = 0;
                g_sel.sel_end   = len;
                RefreshSelectionVisuals();
            }
        }
        g_sel.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
    }
}

// -----------------------------------------------------------------------------
// Trigger Selection on Long-Press & Update Selection on Handle Drag
// -----------------------------------------------------------------------------

void TriggerLongPressSelection() {
    if (g_sel.doc == nullptr || IsOverlayActive()) {
        return;
    }

    if (g_sel.lp_on_input) {
        if (g_sel.bar == nullptr || !g_sel.bar->IsClassSet("expanded") || g_sel.input == nullptr) {
            return;
        }

        const Rml::String val = g_sel.input->GetValue();
        if (val.empty()) {
            if (!HasNonEmptyClipboard()) {
                return;
            }

            ChatCancelTouch();
            g_sel.input->Focus();
            RefreshKeyboardInsets();
            g_sel.mode               = SelectionMode::InputPasteOnly;
            g_sel.ai_target          = nullptr;
            g_sel.swallow_lp_release = true;
            g_sel.swallow_touch_id   = g_sel.lp_touch_id;
            g_sel.swallow_finger_id  = g_sel.lp_finger_id;
            RefreshSelectionVisuals();
            return;
        }

        TextLayoutInfo layout{};
        if (!BuildTextLayout(g_sel.input, g_sel.input_scroll, true, layout)) {
            return;
        }

        const int hit = HitTestByteIndex(layout, g_sel.lp_x, g_sel.lp_y);
        const auto [s, e] = FindWordRangeAt(layout.text_el->GetText(), hit);
        if (e <= s) {
            return;
        }

        ChatCancelTouch();
        g_sel.input->Focus();
        RefreshKeyboardInsets();
        g_sel.mode               = SelectionMode::InputSelection;
        g_sel.ai_target          = nullptr;
        g_sel.sel_start          = s;
        g_sel.sel_end            = e;
        g_sel.swallow_lp_release = true;
        g_sel.swallow_touch_id   = g_sel.lp_touch_id;
        g_sel.swallow_finger_id  = g_sel.lp_finger_id;
        RefreshSelectionVisuals();
        return;
    }

    // AI response (.ai-message) long-press
    if (g_sel.lp_ai_target != nullptr && IsAiTargetAlive(g_sel.lp_ai_target)) {
        TextLayoutInfo layout{};
        if (!BuildTextLayout(g_sel.lp_ai_target, g_sel.chat, false, layout)) {
            return;
        }

        if (layout.text_el->GetText().empty()) {
            return;
        }

        const int hit = HitTestByteIndex(layout, g_sel.lp_x, g_sel.lp_y);
        const auto [s, e] = FindWordRangeAt(layout.text_el->GetText(), hit);
        if (e <= s) {
            return;
        }

        ChatCancelTouch();
        g_sel.mode               = SelectionMode::AiSelection;
        g_sel.ai_target          = g_sel.lp_ai_target;
        g_sel.sel_start          = s;
        g_sel.sel_end            = e;
        g_sel.swallow_lp_release = true;
        g_sel.swallow_touch_id   = g_sel.lp_touch_id;
        g_sel.swallow_finger_id  = g_sel.lp_finger_id;
        RefreshSelectionVisuals();
    }
}

void UpdateDraggedHandle(float finger_x, float finger_y) {
    if (g_sel.drag_target != DragTarget::StartHandle &&
        g_sel.drag_target != DragTarget::EndHandle) {
        return;
    }

    const bool is_input = (g_sel.mode == SelectionMode::InputSelection);
    if (!is_input && g_sel.mode != SelectionMode::AiSelection) {
        return;
    }

    TextLayoutInfo layout{};
    const bool built = is_input
        ? BuildTextLayout(g_sel.input, g_sel.input_scroll, true, layout)
        : BuildTextLayout(g_sel.ai_target, g_sel.chat, false, layout);

    if (!built || layout.text_el == nullptr) {
        return;
    }

    const Rml::String& text = layout.text_el->GetText();
    const int len = static_cast<int>(text.size());
    if (len == 0) {
        return;
    }

    const float sample_y = finger_y - g_sel.drag_offset_y;
    const int new_idx    = HitTestByteIndex(layout, finger_x, sample_y);

    if (g_sel.drag_target == DragTarget::StartHandle) {
        if (new_idx > g_sel.sel_end) {
            g_sel.sel_start   = g_sel.sel_end;
            g_sel.sel_end     = new_idx;
            g_sel.drag_target = DragTarget::EndHandle;
        } else if (new_idx == g_sel.sel_end) {
            g_sel.sel_start = g_sel.sel_end > 0 ? PrevUtf8Index(text, g_sel.sel_end) : 0;
        } else {
            g_sel.sel_start = new_idx;
        }
    } else {
        if (new_idx < g_sel.sel_start) {
            g_sel.sel_end     = g_sel.sel_start;
            g_sel.sel_start   = new_idx;
            g_sel.drag_target = DragTarget::StartHandle;
        } else if (new_idx == g_sel.sel_start) {
            g_sel.sel_end = g_sel.sel_start < len ? NextUtf8Index(text, g_sel.sel_start) : len;
        } else {
            g_sel.sel_end = new_idx;
        }
    }

    RefreshSelectionVisuals();
}

// -----------------------------------------------------------------------------
// SelectionService Implementation (Exposed via api::provide("selection", ...))
// -----------------------------------------------------------------------------

bool SvcIsActive() {
    return g_sel.mode != SelectionMode::None ||
           g_sel.drag_target != DragTarget::None ||
           g_sel.swallow_lp_release;
}

SelectionService g_selection_service{1, &SvcIsActive};

// -----------------------------------------------------------------------------
// Independent Selection Module (InitPriority = 110, RenderLayer = 1006)
// -----------------------------------------------------------------------------

class ObsidianSelectionModule final : public api::Module {
public:
    const char* name() const override { return "obsidian_selection"; }

    void onInit() override {
        g_sel = SelectionState{};
        m_handles.clear();
        m_service_provided = false;

        if (BindFromContext()) {
            AttachToolbarClickListener();
        }

        api::provide("selection", &g_selection_service);
        m_service_provided = true;
    }

    bool onEvent(const SDL_Event& event) override {
        if (g_sel.doc == nullptr && BindFromContext()) {
            AttachToolbarClickListener();
        }

        switch (event.type) {
            case SDL_EVENT_WILL_ENTER_BACKGROUND:
            case SDL_EVENT_DID_ENTER_BACKGROUND:
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                g_sel.lp_pending = false;
                g_sel.swallow_lp_release = false;
                if (g_sel.mode != SelectionMode::None) {
                    ClearSelection(false);
                }
                return false;

            case SDL_EVENT_TEXT_INPUT:
                if (g_sel.mode == SelectionMode::InputSelection ||
                    g_sel.mode == SelectionMode::InputPasteOnly) {
                    ClearSelection(false);
                }
                return false;

            case SDL_EVENT_KEY_DOWN:
                if (g_sel.mode != SelectionMode::None) {
                    if (event.key.key == SDLK_AC_BACK && !event.key.repeat) {
                        ClearSelection(true);
                        return true;
                    }
                    if (g_sel.mode == SelectionMode::InputSelection ||
                        g_sel.mode == SelectionMode::InputPasteOnly) {
                        ClearSelection(false);
                    }
                }
                return false;

            default:
                break;
        }

        if (IsOverlayActive()) {
            g_sel.lp_pending = false;
            g_sel.swallow_lp_release = false;
            if (g_sel.mode != SelectionMode::None) {
                ClearSelection(false);
            }
            return false;
        }

        if (g_sel.doc == nullptr || !g_sel.doc->IsVisible()) {
            return false;
        }

        Rml::Context* ctx = g_sel.doc->GetContext();
        if (ctx == nullptr) {
            return false;
        }

        const Rml::Vector2i dims = ctx->GetDimensions();
        if (dims.x <= 0 || dims.y <= 0) {
            return false;
        }

        if (event.type != SDL_EVENT_FINGER_DOWN &&
            event.type != SDL_EVENT_FINGER_MOTION &&
            event.type != SDL_EVENT_FINGER_UP &&
            event.type != SDL_EVENT_FINGER_CANCELED) {
            return false;
        }

        const float px = event.tfinger.x * static_cast<float>(dims.x);
        const float py = event.tfinger.y * static_cast<float>(dims.y);
        const float dp = GetDpRatio();

        // Swallow remaining motion/up of the finger that just triggered long-press
        if (g_sel.swallow_lp_release &&
            event.tfinger.touchID == g_sel.swallow_touch_id &&
            event.tfinger.fingerID == g_sel.swallow_finger_id) {
            if (event.type == SDL_EVENT_FINGER_UP ||
                event.type == SDL_EVENT_FINGER_CANCELED) {
                g_sel.swallow_lp_release = false;
            }
            return true;
        }

        if (event.type == SDL_EVENT_FINGER_DOWN) {
            if (g_sel.mode != SelectionMode::None) {
                const float btn_pad    = kToolbarBtnPadDp * dp;
                const float handle_pad = kHandleHitPadDp * dp;

                // 1. Floating toolbar buttons
                if (IsPointInElement(g_sel.toolbar, px, py, btn_pad)) {
                    g_sel.drag_touch_id  = event.tfinger.touchID;
                    g_sel.drag_finger_id = event.tfinger.fingerID;
                    g_sel.drag_x = px;
                    g_sel.drag_y = py;

                    if (IsPointInElement(g_sel.btn_cut, px, py, btn_pad)) {
                        g_sel.drag_target = DragTarget::BtnCut;
                    } else if (IsPointInElement(g_sel.btn_copy, px, py, btn_pad)) {
                        g_sel.drag_target = DragTarget::BtnCopy;
                    } else if (IsPointInElement(g_sel.btn_paste, px, py, btn_pad)) {
                        g_sel.drag_target = DragTarget::BtnPaste;
                    } else if (IsPointInElement(g_sel.btn_select_all, px, py, btn_pad)) {
                        g_sel.drag_target = DragTarget::BtnSelectAll;
                    } else {
                        g_sel.drag_target = DragTarget::ToolbarBody;
                    }
                    return true;
                }

                // 2. Draggable selection handles
                if (g_sel.mode == SelectionMode::InputSelection ||
                    g_sel.mode == SelectionMode::AiSelection) {
                    const bool hit_start = IsPointInElement(g_sel.handle_start, px, py, handle_pad);
                    const bool hit_end   = IsPointInElement(g_sel.handle_end, px, py, handle_pad);

                    if (hit_start || hit_end) {
                        bool pick_start = hit_start;
                        if (hit_start && hit_end) {
                            const Rml::Vector2f sp = g_sel.handle_start->GetAbsoluteOffset(Rml::BoxArea::Border);
                            const Rml::Vector2f ep = g_sel.handle_end->GetAbsoluteOffset(Rml::BoxArea::Border);
                            const float ds = (px - sp.x) * (px - sp.x) + (py - sp.y) * (py - sp.y);
                            const float de = (px - ep.x) * (px - ep.x) + (py - ep.y) * (py - ep.y);
                            pick_start = (ds <= de);
                        }

                        g_sel.drag_target    = pick_start ? DragTarget::StartHandle : DragTarget::EndHandle;
                        g_sel.drag_touch_id  = event.tfinger.touchID;
                        g_sel.drag_finger_id = event.tfinger.fingerID;
                        g_sel.drag_x         = px;
                        g_sel.drag_y         = py;
                        g_sel.drag_offset_y  = 20.0f * dp;
                        return true;
                    }
                }

                // 3. Touch outside toolbar & handles -> dismiss selection cleanly
                const bool was_ai = (g_sel.mode == SelectionMode::AiSelection);
                ClearSelection(true);

                if (was_ai && IsPointInElement(g_sel.chat, px, py, 0.0f)) {
                    return true;
                }
                return false;
            }

            // Selection is inactive: passively arm long-press on #input-scroll or .ai-message
            g_sel.lp_pending = false;

            if (g_sel.bar != nullptr &&
                g_sel.bar->IsClassSet("expanded") &&
                IsPointInElement(g_sel.input_scroll, px, py, 0.0f)) {
                g_sel.lp_pending   = true;
                g_sel.lp_on_input  = true;
                g_sel.lp_ai_target = nullptr;
                g_sel.lp_touch_id  = event.tfinger.touchID;
                g_sel.lp_finger_id = event.tfinger.fingerID;
                g_sel.lp_x         = px;
                g_sel.lp_y         = py;
                g_sel.lp_start_ms  = SDL_GetTicks();
            } else if (Rml::Element* ai_el = FindAiMessageAtPoint(px, py)) {
                g_sel.lp_pending   = true;
                g_sel.lp_on_input  = false;
                g_sel.lp_ai_target = ai_el;
                g_sel.lp_touch_id  = event.tfinger.touchID;
                g_sel.lp_finger_id = event.tfinger.fingerID;
                g_sel.lp_x         = px;
                g_sel.lp_y         = py;
                g_sel.lp_start_ms  = SDL_GetTicks();
            }

            return false;
        }

        if (event.type == SDL_EVENT_FINGER_MOTION) {
            if (g_sel.drag_target != DragTarget::None &&
                event.tfinger.touchID == g_sel.drag_touch_id &&
                event.tfinger.fingerID == g_sel.drag_finger_id) {
                g_sel.drag_x = px;
                g_sel.drag_y = py;
                if (g_sel.drag_target == DragTarget::StartHandle ||
                    g_sel.drag_target == DragTarget::EndHandle) {
                    UpdateDraggedHandle(px, py);
                }
                return true;
            }

            if (g_sel.lp_pending &&
                event.tfinger.touchID == g_sel.lp_touch_id &&
                event.tfinger.fingerID == g_sel.lp_finger_id) {
                const float max_move = kLongPressCancelMoveDp * dp;
                const float dx = px - g_sel.lp_x;
                const float dy = py - g_sel.lp_y;
                if (dx * dx + dy * dy > max_move * max_move || ChatIsScrolling()) {
                    g_sel.lp_pending = false;
                }
            }

            return false;
        }

        if (event.type == SDL_EVENT_FINGER_UP) {
            if (g_sel.drag_target != DragTarget::None &&
                event.tfinger.touchID == g_sel.drag_touch_id &&
                event.tfinger.fingerID == g_sel.drag_finger_id) {
                const DragTarget target = g_sel.drag_target;
                g_sel.drag_target = DragTarget::None;

                const float rel_pad = 12.0f * dp;
                if (target == DragTarget::BtnCut &&
                    IsPointInElement(g_sel.btn_cut, px, py, rel_pad)) {
                    ExecuteCut();
                } else if (target == DragTarget::BtnCopy &&
                           IsPointInElement(g_sel.btn_copy, px, py, rel_pad)) {
                    ExecuteCopy();
                } else if (target == DragTarget::BtnPaste &&
                           IsPointInElement(g_sel.btn_paste, px, py, rel_pad)) {
                    ExecutePaste();
                } else if (target == DragTarget::BtnSelectAll &&
                           IsPointInElement(g_sel.btn_select_all, px, py, rel_pad)) {
                    ExecuteSelectAll();
                }
                return true;
            }

            if (g_sel.lp_pending &&
                event.tfinger.touchID == g_sel.lp_touch_id &&
                event.tfinger.fingerID == g_sel.lp_finger_id) {
                g_sel.lp_pending = false;
            }
            return false;
        }

        if (event.type == SDL_EVENT_FINGER_CANCELED) {
            if (g_sel.drag_target != DragTarget::None &&
                event.tfinger.touchID == g_sel.drag_touch_id &&
                event.tfinger.fingerID == g_sel.drag_finger_id) {
                g_sel.drag_target = DragTarget::None;
                return true;
            }
            if (g_sel.lp_pending &&
                event.tfinger.touchID == g_sel.lp_touch_id &&
                event.tfinger.fingerID == g_sel.lp_finger_id) {
                g_sel.lp_pending = false;
            }
            return false;
        }

        return false;
    }

    void onUpdate(float dt) override {
        if (g_sel.doc == nullptr && BindFromContext()) {
            AttachToolbarClickListener();
        }

        if (IsOverlayActive()) {
            g_sel.lp_pending = false;
            if (g_sel.mode != SelectionMode::None) {
                ClearSelection(false);
            }
            return;
        }

        const Uint64 now_ms = SDL_GetTicks();

        // 1. Check long-press timer
        if (g_sel.lp_pending) {
            if (ChatIsScrolling()) {
                g_sel.lp_pending = false;
            } else if (now_ms >= g_sel.lp_start_ms &&
                       (now_ms - g_sel.lp_start_ms) >= kLongPressMs) {
                g_sel.lp_pending = false;
                TriggerLongPressSelection();
            }
        }

        if (g_sel.mode == SelectionMode::None || g_sel.doc == nullptr) {
            return;
        }

        // 2. Smooth auto-scroll while dragging a handle near top/bottom edge
        if (g_sel.drag_target == DragTarget::StartHandle ||
            g_sel.drag_target == DragTarget::EndHandle) {
            Rml::Element* scroller =
                g_sel.mode == SelectionMode::InputSelection ? g_sel.input_scroll : g_sel.chat;

            if (scroller != nullptr) {
                const float max_scroll = std::max(
                    0.0f, scroller->GetScrollHeight() - scroller->GetClientHeight());

                if (max_scroll > kGeometryEpsilon) {
                    const Rml::Vector2f pos = scroller->GetAbsoluteOffset(Rml::BoxArea::Content);
                    const Rml::Vector2f sz  = scroller->GetBox().GetSize(Rml::BoxArea::Content);
                    const float dp          = GetDpRatio();
                    const float edge        = kAutoScrollEdgeDp * dp;
                    const float sample_y    = g_sel.drag_y - g_sel.drag_offset_y;

                    float scroll_dir = 0.0f;
                    if (sample_y < pos.y + edge) {
                        scroll_dir = -1.0f;
                    } else if (sample_y > pos.y + sz.y - edge) {
                        scroll_dir = 1.0f;
                    }

                    if (scroll_dir != 0.0f) {
                        const float clamped_dt = std::clamp(dt, 0.0f, 0.05f);
                        const float next_top = std::clamp(
                            scroller->GetScrollTop() + scroll_dir * kAutoScrollSpeedDpPerSec * dp * clamped_dt,
                            0.0f, max_scroll);

                        if (std::fabs(next_top - scroller->GetScrollTop()) > 0.1f) {
                            scroller->SetScrollTop(next_top);
                            if (g_sel.mode == SelectionMode::InputSelection && g_sel.input != nullptr) {
                                g_sel.input->SetScrollTop(0.0f);
                            }
                            UpdateDraggedHandle(g_sel.drag_x, g_sel.drag_y);
                            return;
                        }
                    }
                }
            }
        }

        // 3. Keep highlights/handles/toolbar synced if keyboard or scroll shifts layout
        if (g_sel.mode == SelectionMode::InputPasteOnly) {
            if (g_sel.bar == nullptr || !g_sel.bar->IsClassSet("expanded")) {
                ClearSelection(false);
                return;
            }
            const Rml::Vector2f bp = g_sel.bar->GetAbsoluteOffset(Rml::BoxArea::Border);
            if (std::fabs(bp.x - g_sel.cached_origin_x) > kGeometryEpsilon ||
                std::fabs(bp.y - g_sel.cached_origin_y) > kGeometryEpsilon) {
                RefreshSelectionVisuals();
            }
            return;
        }

        const bool is_input = (g_sel.mode == SelectionMode::InputSelection);
        Rml::Element* target   = is_input ? static_cast<Rml::Element*>(g_sel.input) : g_sel.ai_target;
        Rml::Element* scroller = is_input ? g_sel.input_scroll : g_sel.chat;

        if (target == nullptr || scroller == nullptr ||
            (is_input && (g_sel.bar == nullptr || !g_sel.bar->IsClassSet("expanded"))) ||
            (!is_input && !IsAiTargetAlive(g_sel.ai_target))) {
            ClearSelection(false);
            return;
        }

        Rml::ElementText* text_el = GetTextChild(target);
        const size_t curr_len     = text_el != nullptr ? text_el->GetText().size() : 0;
        const Rml::Vector2f origin = target->GetAbsoluteOffset(Rml::BoxArea::Content);
        const float scroll_top    = scroller->GetScrollTop();

        if (curr_len != g_sel.cached_text_len) {
            ClearSelection(false);
            return;
        }

        if (std::fabs(origin.x - g_sel.cached_origin_x) > kGeometryEpsilon ||
            std::fabs(origin.y - g_sel.cached_origin_y) > kGeometryEpsilon ||
            std::fabs(scroll_top - g_sel.cached_scroll_top) > kGeometryEpsilon) {
            RefreshSelectionVisuals();
        }
    }

    void onResize(int /*w*/, int /*h*/, float /*dpi*/) override {
        if (g_sel.mode != SelectionMode::None && g_sel.doc != nullptr && g_sel.doc->IsVisible()) {
            RefreshSelectionVisuals();
        }
    }

    void onPause(bool paused) override {
        if (paused) {
            g_sel.lp_pending = false;
            g_sel.swallow_lp_release = false;
            if (g_sel.mode != SelectionMode::None) {
                ClearSelection(false);
            }
        }
    }

    void onShutdown() override {
        if (m_service_provided) {
            api::removeService("selection");
            m_service_provided = false;
        }
        for (api::Handle h : m_handles) {
            api::off(h);
        }
        m_handles.clear();

        HideOverlayElements();
        g_sel = SelectionState{};
    }

private:
    void AttachToolbarClickListener() {
        if (g_sel.toolbar == nullptr || !m_handles.empty()) {
            return;
        }

        api::Handle h = api::on(g_sel.toolbar, "click", [](Rml::Event& ev) {
            if (g_sel.suppress_click_until_ms != 0) {
                const Uint64 now_ms = SDL_GetTicks();
                if (now_ms <= g_sel.suppress_click_until_ms) {
                    g_sel.suppress_click_until_ms = 0;
                    ev.StopPropagation();
                    return;
                }
                g_sel.suppress_click_until_ms = 0;
            }

            if (g_sel.mode == SelectionMode::None) {
                return;
            }

            Rml::Element* target = ev.GetTargetElement();
            if (target == nullptr) {
                return;
            }

            if (IsDescendantOf(target, g_sel.btn_cut)) {
                ExecuteCut();
                ev.StopPropagation();
            } else if (IsDescendantOf(target, g_sel.btn_copy)) {
                ExecuteCopy();
                ev.StopPropagation();
            } else if (IsDescendantOf(target, g_sel.btn_paste)) {
                ExecutePaste();
                ev.StopPropagation();
            } else if (IsDescendantOf(target, g_sel.btn_select_all)) {
                ExecuteSelectAll();
                ev.StopPropagation();
            }
        });

        if (h != 0) {
            m_handles.push_back(h);
        }
    }

    std::vector<api::Handle> m_handles;
    bool m_service_provided = false;
};

} // namespace

REGISTER_MODULE_EX(ObsidianSelectionModule, 110, 1006)
