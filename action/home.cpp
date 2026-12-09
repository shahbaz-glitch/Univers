#include "api.h"

#include <SDL3/SDL.h>

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/ElementUtilities.h>
#include <RmlUi/Core/Elements/ElementFormControlTextArea.h>
#include <RmlUi/Core/Log.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// -----------------------------------------------------------------------------
// Service Contracts (Zero Header / Linker Coupling Across Modules)
// -----------------------------------------------------------------------------

using ChatHistorySyncFn = void (*)(const char* const* messages, size_t count);
using ChatNewSessionFn  = void (*)();

struct ChatService {
    void (*setHistoryCallbacks)(ChatHistorySyncFn onChanged, ChatNewSessionFn onNewChat) = nullptr;
    void (*loadMessages)(const char* const* messages, size_t count) = nullptr;
    void (*cancelTouch)() = nullptr;
    bool (*isScrolling)() = nullptr;
    void (*syncInputLayout)() = nullptr;
    void (*appendAiMessage)(const char* text) = nullptr;
};

struct KeyboardService {
    float topInset = 0.0f;
    float imeBottom = 0.0f;
    float imeTarget = 0.0f;
    bool visible = false;
    bool pauseInsetsPoll = false;
    void (*show)() = nullptr;
    void (*dismiss)() = nullptr;
};

namespace
{

constexpr const char* kChatServiceName     = "chat";
constexpr const char* kKeyboardServiceName = "keyboard";

constexpr char kBarId[] = "input-bar";
constexpr char kWingHitId[] = "wing-hit";
constexpr char kScrollId[] = "input-scroll";
constexpr char kInputId[] = "message-input";
constexpr char kSendButtonId[] = "send-button";
constexpr char kChatId[] = "chat-area";

constexpr float kControlUnits = 14.22f;
constexpr float kBarBottomUnits = 7.35f;
constexpr float kChatGapUnits = 4.17f;
constexpr float kFirstLeft = 18.63f;
constexpr float kFirstRight = 12.99f;
constexpr float kMultilineLeft = 4.17f;
constexpr float kMultilineRight = 2.45f;
constexpr float kExtraGap = 1.5f;
constexpr float kGeometryEpsilon = 0.5f;

// Expand #input-bar up to 8 visible lines before internal scrolling begins.
constexpr int kMaxInputVisibleRows = 8;

// Breathing gap between soft keyboard and #input-bar.
constexpr float kKeyboardBreathingGapDp = 10.0f;

// Long-press to edit threshold (600-700ms range).
constexpr Uint64 kLongPressDurationMs = 650;

// Sent bubble auto-collapse (>8 lines) & double-tap toggle thresholds.
constexpr int kBubbleCollapseLineLimit = 8;
constexpr Uint64 kDoubleTapMaxIntervalMs = 340;
constexpr float kDoubleTapMaxDistanceDp = 36.0f;

// Bottom-edge overscroll navigation (deliberate pull up past bottom -> New Chat).
constexpr float kOverscrollBottomSlopDp = 6.0f;
constexpr float kOverscrollActivateDragDp = 18.0f;
constexpr float kOverscrollTriggerDp = 148.0f;
constexpr float kOverscrollMaxShiftDp = 64.0f;
constexpr float kOverscrollVerticalRatio = 1.35f;
constexpr float kOverscrollSpringSnappiness = 20.0f;

// Gemini-style silky fluid scroll physics constants.
constexpr size_t kVelocitySampleCapacity = 16;
constexpr double kVelocityWindowSec = 0.115;
constexpr double kFlingStationaryCutoffSec = 0.070;
constexpr float kLightScrollDragDp = 5.5f;
constexpr float kMinFlingVelocityDp = 42.0f;
constexpr float kChatMaxFlingVelocityDp = 18000.0f;
constexpr float kInputMaxFlingVelocityDp = 11000.0f;
constexpr float kFrictionHighSpeed = 1.15f;
constexpr float kFrictionLowSpeed = 1.85f;
constexpr float kFrictionBlendSpeedDp = 2000.0f;
constexpr float kStopVelocityDp = 5.0f;
constexpr float kChainBoostFactor = 0.85f;
constexpr Uint64 kChainWindowMs = 520;
constexpr float kAutoScrollSnappiness = 18.0f;

ChatHistorySyncFn g_history_sync_callback = nullptr;
ChatNewSessionFn  g_new_session_callback  = nullptr;

enum class TouchTarget
{
    None,
    InputScroll,
    InputGuard,
    ChatArea,
    SendButton,
    WingHit
};

enum class ScrollAnimMode
{
    None,
    Momentum,
    EaseToTarget
};

struct TouchSample
{
    Uint64 perf_ticks = 0;
    float y = 0.0f;
};

/* ---------------------------------------------------------
   INPUT & CHAT STATE
--------------------------------------------------------- */

struct InputState
{
    Rml::ElementDocument* document = nullptr;

    Rml::Element* bar = nullptr;
    Rml::Element* wing_hit = nullptr;
    Rml::Element* scroll = nullptr;
    Rml::Element* send_button = nullptr;
    Rml::Element* chat = nullptr;

    Rml::ElementFormControlTextArea* input = nullptr;

    std::vector<api::Handle> listener_handles;

    bool word_break_configured = false;
    bool chat_area_configured = false;
    bool first_line_shifted = false;
    bool updating = false;
    bool app_in_background = false;

    int last_line_count = 0;
    int last_max_rows = 1;

    float last_control_height = 0.0f;
    float last_panel_width = 0.0f;
    float last_chat_width = 0.0f;

    float last_scroll_height = -1.0f;
    float last_textarea_height = -1.0f;
    float last_bar_height = -1.0f;

    // Viewport-anchored layout cache (keeps #chat-area top fixed).
    float last_bar_bottom = -1.0f;
    float last_chat_top = -1.0f;
    float last_chat_bottom = -1.0f;
    float last_chat_height = -1.0f;

    // Cached values synced from KeyboardService.
    float status_bar_top = 0.0f;
    float display_ime_bottom = 0.0f;

    // Isolated mobile touch state for #input-scroll, #chat-area,
    // #send-button, #wing-hit, and non-dismissing guard areas.
    TouchTarget touch_target = TouchTarget::None;
    bool touch_active = false;
    bool is_scrolling = false;
    bool touch_moved = false;
    bool caught_momentum = false;
    SDL_TouchID touch_id = 0;
    SDL_FingerID finger_id = 0;
    float touch_start_x = 0.0f;
    float touch_start_y = 0.0f;
    float touch_start_scroll_top = 0.0f;
    float smoothed_drag_y = 0.0f;
    bool have_smoothed_drag_y = false;
    Uint64 last_motion_perf = 0;

    std::array<TouchSample, kVelocitySampleCapacity> velocity_samples{};
    size_t velocity_sample_count = 0;

    // Carried momentum for consecutive fast-flick chaining.
    TouchTarget carried_target = TouchTarget::None;
    float carried_velocity = 0.0f;
    Uint64 carried_time_ms = 0;

    // Bottom-edge overscroll navigation state (pull up past bottom -> New Chat).
    bool overscroll_armed = false;
    bool overscroll_active = false;
    float overscroll_start_y = 0.0f;
    float overscroll_pull_px = 0.0f;
    float overscroll_visual_px = 0.0f;
    bool overscroll_rebounding = false;

    // Double-tap tracker for expanding/collapsing >8-line bubbles.
    Rml::Element* last_tap_bubble = nullptr;
    Uint64 last_tap_ms = 0;
    float last_tap_x = 0.0f;
    float last_tap_y = 0.0f;

    // Long-press detection state for chat bubbles (active only when expanded).
    bool long_press_pending = false;
    bool long_press_triggered = false;
    Uint64 long_press_start_ms = 0;
    Rml::Element* long_press_bubble = nullptr;

    // Active edit session backup (restored if user clears input bar).
    bool edit_active = false;
    bool entering_edit = false;
    float edit_saved_scroll_top = 0.0f;
    std::vector<Rml::String> edit_backup_texts;

    // VSync-locked high-res smooth momentum & ease-to-bottom animation state.
    ScrollAnimMode anim_mode = ScrollAnimMode::None;
    TouchTarget anim_target = TouchTarget::None;
    bool anim_goal_is_bottom = false;
    double anim_scroll_pos = 0.0;
    float anim_velocity = 0.0f;
    float anim_goal_scroll = 0.0f;
    Uint64 last_frame_perf = 0;

    Rml::String last_value;
};

InputState& State()
{
    static InputState state;
    return state;
}

KeyboardService* GetKeyboardService()
{
    return api::get<KeyboardService>(kKeyboardServiceName);
}

bool HasOverlayVisible(const InputState& state)
{
    Rml::Context* ctx = api::rml();
    if (ctx == nullptr)
        return false;

    const int count = ctx->GetNumDocuments();
    for (int i = 0; i < count; ++i)
    {
        Rml::ElementDocument* doc = ctx->GetDocument(i);
        if (doc != nullptr && doc != state.document && doc->IsVisible())
            return true;
    }
    return false;
}

bool IsBarExpanded(const InputState& state)
{
    return state.bar != nullptr &&
           state.bar->IsClassSet("expanded");
}

void ClearCarriedMomentum(InputState& state)
{
    state.carried_target = TouchTarget::None;
    state.carried_velocity = 0.0f;
    state.carried_time_ms = 0;
}

void StopScrollAnimation(InputState& state)
{
    state.anim_mode = ScrollAnimMode::None;
    state.anim_target = TouchTarget::None;
    state.anim_goal_is_bottom = false;
    state.anim_velocity = 0.0f;
}

void CancelPendingLongPress(InputState& state)
{
    state.long_press_pending = false;
    state.long_press_start_ms = 0;
    state.long_press_bubble = nullptr;
}

void ResetLastBubbleTap(InputState& state)
{
    state.last_tap_bubble = nullptr;
    state.last_tap_ms = 0;
    state.last_tap_x = 0.0f;
    state.last_tap_y = 0.0f;
}

void ResetTouchScroll(InputState& state)
{
    CancelPendingLongPress(state);
    state.long_press_triggered = false;

    state.touch_target = TouchTarget::None;
    state.touch_active = false;
    state.is_scrolling = false;
    state.touch_moved = false;
    state.caught_momentum = false;
    state.touch_id = 0;
    state.finger_id = 0;
    state.touch_start_x = 0.0f;
    state.touch_start_y = 0.0f;
    state.touch_start_scroll_top = 0.0f;
    state.smoothed_drag_y = 0.0f;
    state.have_smoothed_drag_y = false;
    state.last_motion_perf = 0;
    state.velocity_sample_count = 0;

    state.overscroll_armed = false;
    state.overscroll_active = false;
    state.overscroll_start_y = 0.0f;
    state.overscroll_pull_px = 0.0f;
}

void PushVelocitySample(
    InputState& state,
    Uint64 perf_ticks,
    float y)
{
    if (state.velocity_sample_count > 0 &&
        perf_ticks <= state.velocity_samples[state.velocity_sample_count - 1].perf_ticks)
    {
        state.velocity_samples[state.velocity_sample_count - 1].y = y;
        return;
    }

    if (state.velocity_sample_count < kVelocitySampleCapacity)
    {
        state.velocity_samples[state.velocity_sample_count++] =
            TouchSample{perf_ticks, y};
        return;
    }

    for (size_t i = 1; i < kVelocitySampleCapacity; ++i)
    {
        state.velocity_samples[i - 1] = state.velocity_samples[i];
    }

    state.velocity_samples[kVelocitySampleCapacity - 1] =
        TouchSample{perf_ticks, y};
}

bool IsInsideElement(
    Rml::Element* element,
    const char* target_id)
{
    while (element != nullptr)
    {
        if (element->GetId() == target_id)
            return true;

        element = element->GetParentNode();
    }

    return false;
}

bool IsInsideInput(Rml::Element* element)
{
    return IsInsideElement(element, kInputId) ||
           IsInsideElement(element, kScrollId);
}

bool HasDataActionAtPoint(
    Rml::Element* root,
    float x,
    float y,
    bool ancestor_has_action = false)
{
    if (!root || !root->IsVisible())
        return false;

    const bool has_action =
        ancestor_has_action || root->HasAttribute("data-action");

    const Rml::Vector2f point{x, y};

    if (has_action && root->IsPointWithinElement(point))
        return true;

    const int child_count = root->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        if (HasDataActionAtPoint(root->GetChild(i), x, y, has_action))
            return true;
    }

    return false;
}

void ClearTextSelection(InputState& state)
{
    if (!state.input)
        return;

    int sel_start = 0;
    int sel_end = 0;
    state.input->GetSelection(&sel_start, &sel_end, nullptr);

    if (sel_start != sel_end)
    {
        state.input->SetSelectionRange(sel_end, sel_end);
    }
}

void DismissKeyboard(InputState& state)
{
    if (KeyboardService* kb = GetKeyboardService(); kb != nullptr && kb->dismiss != nullptr)
    {
        kb->dismiss();
        return;
    }

    if (state.input)
    {
        state.input->Blur();
    }
}

void EnsureKeyboardShown(InputState& state)
{
    if (!state.input)
        return;

    Rml::Context* ctx = state.document ? state.document->GetContext() : api::rml();
    const bool already_focused = (ctx != nullptr && ctx->GetFocusElement() == state.input);

    if (!already_focused)
    {
        // Focus() triggers core/keyboard.cpp's focus listener cleanly once.
        state.input->Focus();
        return;
    }

    // Already focused, but user manually closed the soft keyboard -> reopen.
    if (KeyboardService* kb = GetKeyboardService();
        kb != nullptr && kb->show != nullptr && !kb->visible)
    {
        kb->show();
    }
}

/* ---------------------------------------------------------
   FORWARD DECLARATIONS
--------------------------------------------------------- */

void ConfigureChatArea(InputState& state);
void SyncViewportAndChatLayout(InputState& state, bool from_ime_step = false);
void StartSmoothScrollToBottom(InputState& state);
void StartSmoothScrollToPosition(InputState& state, float goal_scroll);
int CountWrappedLines(Rml::ElementText* text_element, float available_width, float cursor_width);
void UpdateInput(InputState& state);
void SendCurrentMessage(InputState& state);
void ToggleBarExpanded(InputState& state);
void BeginEditMessage(InputState& state, Rml::Element* target_bubble);
void ResetOverscrollImmediate(InputState& state);
void RelayoutAllChatBubbles(InputState& state);
void HideNativeScrollbars(Rml::Element* container);
Rml::Element* AppendChatBubble(InputState& state, const Rml::String& message);
void HandleRmlEvent(Rml::Event& event);

void DetachDocumentListeners(InputState& state)
{
    for (api::Handle h : state.listener_handles)
    {
        api::off(h);
    }
    state.listener_handles.clear();
}

void AttachDocumentListeners(InputState& state)
{
    DetachDocumentListeners(state);

    if (!state.document)
        return;

    auto bind = [&state](Rml::Element* el, const char* evt) {
        if (el == nullptr)
            return;
        if (api::Handle h = api::on(el, evt, &HandleRmlEvent); h != 0)
        {
            state.listener_handles.push_back(h);
        }
    };

    bind(state.document, "click");
    bind(state.document, "dblclick");
    bind(state.input, "change");
    bind(state.bar, "transitionend");
    bind(state.scroll, "transitionend");
    bind(state.input, "transitionend");
    bind(state.chat, "transitionend");
}

void SyncKeyboardInsetsIntoState(InputState& state, bool allow_layout_sync)
{
    KeyboardService* kb = GetKeyboardService();
    if (kb == nullptr)
        return;

    bool top_changed = false;
    if (kb->topInset > kGeometryEpsilon &&
        std::fabs(kb->topInset - state.status_bar_top) > kGeometryEpsilon)
    {
        state.status_bar_top = kb->topInset;
        top_changed = true;
    }

    const float target_ime =
        HasOverlayVisible(state) ? 0.0f : std::max(0.0f, kb->imeBottom);
    const bool ime_moved =
        std::fabs(target_ime - state.display_ime_bottom) > kGeometryEpsilon;

    if (ime_moved)
    {
        state.display_ime_bottom = target_ime;
    }

    if (allow_layout_sync &&
        (ime_moved || top_changed || state.last_chat_top < 0.0f))
    {
        SyncViewportAndChatLayout(state, ime_moved);
    }
}

/* ---------------------------------------------------------
   ELEMENT BINDING (Auto-Discovers Chat Document by IDs)
--------------------------------------------------------- */

bool BindDocument(Rml::ElementDocument* document)
{
    if (!document)
        return false;

    Rml::Element* bar = document->GetElementById(kBarId);
    Rml::Element* wing_hit = document->GetElementById(kWingHitId);
    Rml::Element* scroll = document->GetElementById(kScrollId);
    Rml::Element* send_button = document->GetElementById(kSendButtonId);
    Rml::Element* chat = document->GetElementById(kChatId);
    Rml::Element* input = document->GetElementById(kInputId);

    if (!bar || !wing_hit || !scroll || !send_button || !chat ||
        !input || input->GetTagName() != "textarea")
    {
        return false;
    }

    InputState& state = State();
    const bool doc_changed = (state.document != document);

    if (doc_changed)
    {
        DetachDocumentListeners(state);
        state = InputState{};
        state.document = document;
    }

    state.bar = bar;
    state.wing_hit = wing_hit;
    state.scroll = scroll;
    state.send_button = send_button;
    state.chat = chat;
    state.input = static_cast<Rml::ElementFormControlTextArea*>(input);

    if (doc_changed || state.listener_handles.empty())
    {
        AttachDocumentListeners(state);
    }

    SyncKeyboardInsetsIntoState(state, false);
    ConfigureChatArea(state);
    SyncViewportAndChatLayout(state, false);
    return true;
}

bool BindFromContext()
{
    Rml::Context* ctx = api::rml();
    if (ctx == nullptr)
        return false;

    const int count = ctx->GetNumDocuments();
    for (int i = 0; i < count; ++i)
    {
        if (Rml::ElementDocument* doc = ctx->GetDocument(i))
        {
            if (BindDocument(doc))
                return true;
        }
    }
    return false;
}

/* ---------------------------------------------------------
   INTERNAL TEXT ELEMENT & BUBBLE CONTENT HELPERS
--------------------------------------------------------- */

Rml::ElementText* GetTextElement(Rml::Element* element)
{
    if (!element || element->GetNumChildren(true) < 1)
        return nullptr;

    Rml::Element* child = element->GetChild(0);

    if (!child || child->GetTagName() != "#text")
        return nullptr;

    return static_cast<Rml::ElementText*>(child);
}

Rml::Element* GetBubbleContentElement(Rml::Element* bubble)
{
    if (!bubble)
        return nullptr;

    const int child_count = bubble->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = bubble->GetChild(i);

        if (child && child->IsClassSet("chat-message-content"))
            return child;
    }

    return bubble;
}

Rml::String GetBubbleText(Rml::Element* bubble)
{
    Rml::Element* content = GetBubbleContentElement(bubble);

    if (!content)
        return {};

    Rml::String result;
    const int child_count = content->GetNumChildren(true);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = content->GetChild(i);

        if (child && child->GetTagName() == "#text")
        {
            result += static_cast<Rml::ElementText*>(child)->GetText();
        }
    }

    return result;
}

Rml::Element* FindChatBubbleAncestor(Rml::Element* element)
{
    while (element != nullptr)
    {
        if (element->IsClassSet("chat-message"))
            return element;

        element = element->GetParentNode();
    }

    return nullptr;
}

bool HasChatMessages(const InputState& state)
{
    if (!state.chat)
        return false;

    const int child_count = state.chat->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (child &&
            (child->IsClassSet("chat-message") ||
             child->IsClassSet("ai-message")))
        {
            return true;
        }
    }

    return false;
}

void ClearAllChatBubbles(InputState& state)
{
    if (!state.chat)
        return;

    std::vector<Rml::Element*> to_remove;
    const int child_count = state.chat->GetNumChildren(false);
    to_remove.reserve(static_cast<size_t>(std::max(child_count, 0)));

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (child &&
            (child->IsClassSet("chat-message") ||
             child->IsClassSet("ai-message")))
        {
            to_remove.push_back(child);
        }
    }

    for (Rml::Element* child : to_remove)
    {
        state.chat->RemoveChild(child);
    }
}

void NotifyHistoryChanged(const InputState& state)
{
    if (!g_history_sync_callback || !state.chat)
        return;

    std::vector<Rml::String> messages;
    const int child_count = state.chat->GetNumChildren(false);
    messages.reserve(static_cast<size_t>(std::max(child_count, 0)));

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (child && child->IsClassSet("chat-message"))
        {
            messages.push_back(GetBubbleText(child));
        }
    }

    std::vector<const char*> ptrs;
    ptrs.reserve(messages.size());

    for (const Rml::String& msg : messages)
    {
        ptrs.push_back(msg.c_str());
    }

    g_history_sync_callback(
        ptrs.empty() ? nullptr : ptrs.data(),
        ptrs.size());
}

/* ---------------------------------------------------------
   CHAT AREA CONFIGURATION
--------------------------------------------------------- */

void HideNativeScrollbars(Rml::Element* container)
{
    if (!container)
        return;

    const int total_children = container->GetNumChildren(true);

    for (int i = 0; i < total_children; ++i)
    {
        Rml::Element* child = container->GetChild(i);

        if (!child)
            continue;

        const Rml::String& tag = child->GetTagName();

        if (tag == "scrollbarvertical")
        {
            child->SetProperty("width", "0px");
            child->SetProperty("visibility", "hidden");
        }
        else if (tag == "scrollbarhorizontal")
        {
            child->SetProperty("height", "0px");
            child->SetProperty("visibility", "hidden");
        }
    }
}

void ConfigureChatArea(InputState& state)
{
    if (!state.chat)
        return;

    if (!state.chat_area_configured)
    {
        state.chat->SetProperty("width", "88%");
        state.chat->SetProperty("overflow-x", "hidden");
        state.chat_area_configured = true;
    }

    HideNativeScrollbars(state.chat);
}

/* ---------------------------------------------------------
   MULTILINE WORD BREAK
--------------------------------------------------------- */

void ConfigureMultilineWordBreak(InputState& state)
{
    if (state.word_break_configured || !state.input)
        return;

    if (!state.input->SetProperty("word-break", "break-word"))
    {
        Rml::Log::Message(
            Rml::Log::LT_WARNING,
            "ObsidianWingChat: Failed to configure word-break: break-word.");
        return;
    }

    state.word_break_configured = true;
}

/* ---------------------------------------------------------
   TEXT STATE
--------------------------------------------------------- */

bool HasVisibleText(const Rml::String& value)
{
    return std::any_of(
        value.begin(),
        value.end(),
        [](unsigned char ch)
        {
            return std::isspace(ch) == 0;
        });
}

Rml::String TrimMessage(const Rml::String& value)
{
    size_t start = 0;

    while (start < value.size() &&
           std::isspace(static_cast<unsigned char>(value[start])) != 0)
    {
        ++start;
    }

    size_t end = value.size();

    while (end > start &&
           std::isspace(static_cast<unsigned char>(value[end - 1])) != 0)
    {
        --end;
    }

    return value.substr(start, end - start);
}

bool IsAppendOnly(
    const Rml::String& previous,
    const Rml::String& current)
{
    return current.size() >= previous.size() &&
           std::equal(previous.begin(), previous.end(), current.begin());
}

void SetClass(
    Rml::Element* element,
    const char* class_name,
    bool enabled)
{
    if (element && element->IsClassSet(class_name) != enabled)
    {
        element->SetClass(class_name, enabled);
    }
}

Rml::String Pixels(float value)
{
    return std::to_string(std::max(value, 0.0f)) + "px";
}

float GetDpRatio(const InputState& state)
{
    if (state.document)
    {
        if (Rml::Context* context = state.document->GetContext())
        {
            return std::max(context->GetDensityIndependentPixelRatio(), 1.0f);
        }
    }

    return std::max(api::dpi(), 1.0f);
}

/* ---------------------------------------------------------
   BOTTOM-EDGE OVERSCROLL NAVIGATION (NEW CHAT)
--------------------------------------------------------- */

void ApplyOverscrollVisual(
    InputState& state,
    float visual_px,
    bool ready_to_trigger)
{
    if (!state.chat)
        return;

    if (visual_px <= kGeometryEpsilon)
    {
        state.chat->RemoveProperty("transform");
        state.chat->RemoveProperty("opacity");
        state.overscroll_visual_px = 0.0f;
        return;
    }

    const float max_shift = std::max(1.0f, kOverscrollMaxShiftDp * GetDpRatio(state));
    const float progress = std::clamp(visual_px / max_shift, 0.0f, 1.0f);
    const float opacity =
        ready_to_trigger
        ? 0.60f
        : std::clamp(1.0f - progress * 0.22f, 0.78f, 1.0f);

    state.chat->SetProperty("transform", "translateY(-" + Pixels(visual_px) + ")");
    state.chat->SetProperty("opacity", std::to_string(opacity));

    state.overscroll_visual_px = visual_px;
}

void ResetOverscrollImmediate(InputState& state)
{
    state.overscroll_armed = false;
    state.overscroll_active = false;
    state.overscroll_start_y = 0.0f;
    state.overscroll_pull_px = 0.0f;
    state.overscroll_rebounding = false;

    if (state.chat && state.overscroll_visual_px > 0.0f)
    {
        state.chat->RemoveProperty("transform");
        state.chat->RemoveProperty("opacity");
    }

    state.overscroll_visual_px = 0.0f;
}

void StartOverscrollRebound(InputState& state)
{
    if (state.overscroll_visual_px <= kGeometryEpsilon)
    {
        ResetOverscrollImmediate(state);
        return;
    }

    state.overscroll_rebounding = true;
}

void StartNewChatSession(InputState& state)
{
    if (!state.document || !state.chat)
        return;

    ResetOverscrollImmediate(state);
    StopScrollAnimation(state);
    ClearCarriedMomentum(state);
    ResetLastBubbleTap(state);
    CancelPendingLongPress(state);

    if (state.edit_active)
    {
        state.edit_active = false;
        state.edit_backup_texts.clear();
    }

    ClearAllChatBubbles(state);
    state.chat->SetScrollTop(0.0f);

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    if (g_new_session_callback != nullptr)
    {
        g_new_session_callback();
    }
}

/* ---------------------------------------------------------
   VIEWPORT-ANCHORED LAYOUT (#chat-area + #input-bar)
--------------------------------------------------------- */

float GetMaxChatScroll(const InputState& state);

void SyncViewportAndChatLayout(
    InputState& state,
    bool from_ime_step)
{
    if (!state.document || !state.bar || !state.wing_hit || !state.chat)
        return;

    Rml::Context* context = state.document->GetContext();
    if (!context)
        return;

    const float viewport_height = static_cast<float>(context->GetDimensions().y);
    if (viewport_height <= kGeometryEpsilon)
        return;

    const float control_height = state.wing_hit->GetOffsetHeight();
    if (control_height <= kGeometryEpsilon)
        return;

    const float dp_ratio = GetDpRatio(state);
    const float resting_bar_bottom = control_height * (kBarBottomUnits / kControlUnits);
    const float bar_to_chat_gap = control_height * (kChatGapUnits / kControlUnits);

    const bool ime_active = state.display_ime_bottom > kGeometryEpsilon;
    const float bar_bottom =
        ime_active
        ? std::max(
              resting_bar_bottom,
              state.display_ime_bottom + kKeyboardBreathingGapDp * dp_ratio)
        : resting_bar_bottom;

    const float bar_height =
        (state.first_line_shifted && state.last_bar_height > kGeometryEpsilon)
        ? state.last_bar_height
        : control_height;

    const float top_margin = control_height * (2.0f / kControlUnits);
    const float chat_top =
        state.status_bar_top > kGeometryEpsilon
        ? state.status_bar_top + top_margin
        : control_height * (11.0f / kControlUnits);

    const float chat_bottom = bar_bottom + bar_height + bar_to_chat_gap;
    const float chat_height = std::max(1.0f, viewport_height - chat_top - chat_bottom);

    if (std::fabs(bar_bottom - state.last_bar_bottom) > kGeometryEpsilon)
    {
        if (ime_active)
        {
            state.bar->SetProperty("bottom", Pixels(bar_bottom));
        }
        else
        {
            state.bar->RemoveProperty("bottom");
        }
        state.last_bar_bottom = bar_bottom;
    }

    const bool top_changed = std::fabs(chat_top - state.last_chat_top) > kGeometryEpsilon;
    const bool bottom_changed = std::fabs(chat_bottom - state.last_chat_bottom) > kGeometryEpsilon;
    const bool height_changed = std::fabs(chat_height - state.last_chat_height) > kGeometryEpsilon;

    if (!top_changed && !bottom_changed && !height_changed)
        return;

    const float prev_max_scroll = GetMaxChatScroll(state);
    const float prev_scroll_top = state.chat->GetScrollTop();
    const float bottom_pin_slop = 28.0f * dp_ratio;

    const bool user_touching_chat =
        state.touch_active &&
        state.touch_target == TouchTarget::ChatArea;

    const bool ease_to_bottom =
        state.anim_mode == ScrollAnimMode::EaseToTarget &&
        state.anim_target == TouchTarget::ChatArea &&
        state.anim_goal_is_bottom;

    const bool was_at_bottom =
        !user_touching_chat &&
        (ease_to_bottom ||
         prev_max_scroll <= kGeometryEpsilon ||
         (prev_max_scroll - prev_scroll_top) <= bottom_pin_slop);

    if (top_changed)
    {
        state.chat->SetProperty("top", Pixels(chat_top));
        state.last_chat_top = chat_top;
    }

    if (bottom_changed)
    {
        state.chat->SetProperty("bottom", Pixels(chat_bottom));
        state.last_chat_bottom = chat_bottom;
    }

    if (height_changed)
    {
        state.chat->SetProperty("height", Pixels(chat_height));
        state.last_chat_height = chat_height;
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    const float new_max_scroll = GetMaxChatScroll(state);

    if (was_at_bottom)
    {
        if (ease_to_bottom)
        {
            state.anim_goal_scroll = new_max_scroll;

            if (state.chat->GetScrollTop() > new_max_scroll + kGeometryEpsilon)
            {
                state.chat->SetScrollTop(new_max_scroll);
                state.anim_scroll_pos = new_max_scroll;
            }
        }
        else if (new_max_scroll > prev_max_scroll + kGeometryEpsilon)
        {
            if (from_ime_step)
            {
                state.chat->SetScrollTop(new_max_scroll);

                if (state.anim_target == TouchTarget::ChatArea)
                {
                    state.anim_scroll_pos = new_max_scroll;
                }
            }
            else
            {
                StartSmoothScrollToBottom(state);
            }
        }
        else
        {
            state.chat->SetScrollTop(new_max_scroll);

            if (state.anim_target == TouchTarget::ChatArea)
            {
                state.anim_scroll_pos = new_max_scroll;
            }
        }
    }
    else if (state.chat->GetScrollTop() > new_max_scroll + kGeometryEpsilon)
    {
        state.chat->SetScrollTop(new_max_scroll);

        if (state.anim_target == TouchTarget::ChatArea)
        {
            state.anim_scroll_pos = new_max_scroll;
        }
    }
}

/* ---------------------------------------------------------
   HORIZONTAL CHAT BUBBLE SIZING & 8-LINE COLLAPSE
--------------------------------------------------------- */

float GetChatContentWidth(const InputState& state)
{
    if (!state.chat)
        return 0.0f;

    const float content_width = state.chat->GetBox().GetSize(Rml::BoxArea::Content).x;
    const float client_width = state.chat->GetClientWidth();

    float width = 0.0f;

    if (content_width > kGeometryEpsilon && client_width > kGeometryEpsilon)
    {
        width = std::min(content_width, client_width);
    }
    else if (content_width > kGeometryEpsilon)
    {
        width = content_width;
    }
    else if (client_width > kGeometryEpsilon)
    {
        width = client_width;
    }
    else if (state.document)
    {
        if (Rml::Context* context = state.document->GetContext())
        {
            width = static_cast<float>(context->GetDimensions().x) * 0.88f;
        }
    }

    return std::max(width, 0.0f);
}

void LayoutChatBubble(Rml::Element* bubble, float chat_content_width)
{
    if (!bubble || chat_content_width <= kGeometryEpsilon)
        return;

    Rml::Element* content_el = GetBubbleContentElement(bubble);
    Rml::ElementText* text_el = GetTextElement(content_el);

    if (!content_el || !text_el)
        return;

    const Rml::String& text = text_el->GetText();
    float widest_line = 0.0f;
    size_t line_start = 0;

    while (line_start <= text.size())
    {
        const size_t newline_pos = text.find('\n', line_start);
        const size_t line_end =
            newline_pos == Rml::String::npos ? text.size() : newline_pos;

        if (line_end > line_start)
        {
            const Rml::StringView segment(text, line_start, line_end - line_start);
            const float seg_width = static_cast<float>(
                Rml::ElementUtilities::GetStringWidth(text_el, segment));

            if (seg_width > widest_line)
                widest_line = seg_width;
        }

        if (newline_pos == Rml::String::npos)
            break;

        line_start = newline_pos + 1;
    }

    const float dp_ratio = std::max(
        Rml::ElementUtilities::GetDensityIndependentPixelRatio(text_el),
        1.0f);

    const Rml::Box& box = bubble->GetBox();
    const float horizontal_frame =
        box.GetFrameSize(Rml::BoxArea::Padding).x +
        box.GetFrameSize(Rml::BoxArea::Border).x;

    const float max_outer_width = chat_content_width * 0.88f;
    const float max_content_width = std::max(1.0f, max_outer_width - horizontal_frame);

    const float line_height = std::max(
        content_el->GetLineHeight(),
        std::max(bubble->GetLineHeight(), 1.0f));
    const float min_content_width = std::min(max_content_width, line_height * 0.7f);

    const float safety_px = std::ceil(dp_ratio * 3.0f);
    const float target_content_width = std::ceil(std::clamp(
        widest_line + safety_px,
        min_content_width,
        max_content_width));

    const float bubble_outer_width = target_content_width + horizontal_frame;
    const float left_margin = std::floor(std::max(0.0f, chat_content_width - bubble_outer_width));

    bubble->SetProperty("box-sizing", "content-box");
    bubble->SetProperty("width", Pixels(target_content_width));
    bubble->SetProperty("max-width", Pixels(max_content_width));
    bubble->SetProperty("margin-left", Pixels(left_margin));
    bubble->SetProperty("margin-right", "0px");

    content_el->RemoveProperty("height");
    content_el->SetProperty("overflow", "visible");
}

bool ApplyBubbleCollapseVisual(Rml::Element* bubble)
{
    if (!bubble)
        return false;

    Rml::Element* content_el = GetBubbleContentElement(bubble);
    if (!content_el)
        return false;

    const bool collapsible = bubble->IsClassSet("collapsible");
    const bool expanded = bubble->IsClassSet("expanded-bubble");

    if (collapsible && !expanded)
    {
        const float line_height = std::max(
            content_el->GetLineHeight(),
            bubble->GetLineHeight());

        if (line_height > kGeometryEpsilon)
        {
            const float collapsed_height = std::ceil(
                static_cast<float>(kBubbleCollapseLineLimit) * line_height);

            content_el->SetProperty("overflow", "hidden");
            content_el->SetProperty("height", Pixels(collapsed_height));
            return true;
        }
    }

    content_el->RemoveProperty("height");
    content_el->SetProperty("overflow", "visible");
    return false;
}

bool SyncBubbleCollapse(Rml::Element* bubble)
{
    if (!bubble)
        return false;

    Rml::Element* content_el = GetBubbleContentElement(bubble);
    Rml::ElementText* text_el = GetTextElement(content_el);

    if (!content_el || !text_el)
        return false;

    const float line_height = std::max(
        content_el->GetLineHeight(),
        bubble->GetLineHeight());

    if (line_height <= kGeometryEpsilon)
        return false;

    const float natural_height = std::max(
        content_el->GetBox().GetSize(Rml::BoxArea::Content).y,
        content_el->GetScrollHeight());

    const float content_width =
        content_el->GetBox().GetSize(Rml::BoxArea::Content).x;

    const int counted_lines =
        content_width > kGeometryEpsilon
        ? CountWrappedLines(text_el, content_width, 0.0f)
        : 1;

    const bool exceeds_limit =
        (natural_height >
         (static_cast<float>(kBubbleCollapseLineLimit) + 0.35f) * line_height) ||
        (counted_lines > kBubbleCollapseLineLimit);

    bubble->SetClass("collapsible", exceeds_limit);

    if (!exceeds_limit)
    {
        bubble->SetClass("expanded-bubble", false);
    }

    return ApplyBubbleCollapseVisual(bubble);
}

void ToggleBubbleExpanded(InputState& state, Rml::Element* bubble)
{
    if (!state.document || !state.chat || !bubble || !bubble->IsClassSet("collapsible"))
        return;

    const bool expand = !bubble->IsClassSet("expanded-bubble");
    bubble->SetClass("expanded-bubble", expand);
    ApplyBubbleCollapseVisual(bubble);

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    const float max_scroll = GetMaxChatScroll(state);
    const float current_scroll = state.chat->GetScrollTop();

    if (current_scroll > max_scroll + kGeometryEpsilon)
    {
        StopScrollAnimation(state);
        state.chat->SetScrollTop(max_scroll);
        return;
    }

    if (expand && max_scroll > kGeometryEpsilon)
    {
        const float chat_top = state.chat->GetAbsoluteOffset(Rml::BoxArea::Content).y;
        const float chat_vis_height = state.chat->GetClientHeight();
        const float chat_bottom = chat_top + chat_vis_height;

        const float bubble_top = bubble->GetAbsoluteOffset(Rml::BoxArea::Border).y;
        const float bubble_height = bubble->GetBox().GetSize(Rml::BoxArea::Border).y;
        const float bubble_bottom = bubble_top + bubble_height;

        if (bubble_bottom > chat_bottom + kGeometryEpsilon)
        {
            const float overflow_below = bubble_bottom - chat_bottom;
            const float room_above = std::max(0.0f, bubble_top - chat_top);
            const float scroll_delta = std::min(overflow_below, room_above);

            if (scroll_delta > kGeometryEpsilon)
            {
                StartSmoothScrollToPosition(state, current_scroll + scroll_delta);
            }
        }
    }
}

void RelayoutAllChatBubbles(InputState& state)
{
    if (!state.chat || !state.document)
        return;

    ConfigureChatArea(state);

    const float chat_width = GetChatContentWidth(state);
    if (chat_width <= kGeometryEpsilon)
        return;

    const int child_count = state.chat->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);
        if (child && child->IsClassSet("chat-message"))
        {
            LayoutChatBubble(child, chat_width);
        }
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    bool any_collapsed = false;

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);
        if (child && child->IsClassSet("chat-message"))
        {
            if (SyncBubbleCollapse(child))
            {
                any_collapsed = true;
            }
        }
    }

    if (any_collapsed)
    {
        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);
    }

    state.last_chat_width = chat_width;
}

Rml::Element* AppendChatBubble(InputState& state, const Rml::String& message)
{
    if (!state.document || !state.chat)
        return nullptr;

    Rml::ElementPtr bubble = state.document->CreateElement("div");
    if (!bubble)
        return nullptr;

    bubble->SetClass("chat-message", true);
    bubble->SetProperty("word-break", "break-word");

    Rml::ElementPtr content = state.document->CreateElement("div");
    if (content)
    {
        content->SetClass("chat-message-content", true);
        content->SetProperty("display", "block");
        content->SetProperty("width", "100%");
        content->SetProperty("margin", "0px");
        content->SetProperty("padding", "0px");
        content->SetProperty("word-break", "break-word");

        if (Rml::ElementPtr text_node = state.document->CreateTextNode(message))
        {
            content->AppendChild(std::move(text_node));
        }

        bubble->AppendChild(std::move(content));
    }
    else if (Rml::ElementPtr text_node = state.document->CreateTextNode(message))
    {
        bubble->AppendChild(std::move(text_node));
    }

    return state.chat->AppendChild(std::move(bubble));
}

Rml::Element* AppendAiResponseBlock(InputState& state, const Rml::String& message)
{
    if (!state.document || !state.chat)
        return nullptr;

    Rml::ElementPtr block = state.document->CreateElement("div");
    if (!block)
        return nullptr;

    block->SetClass("ai-message", true);
    block->SetProperty("word-break", "break-word");

    if (Rml::ElementPtr text_node = state.document->CreateTextNode(message))
    {
        block->AppendChild(std::move(text_node));
    }

    return state.chat->AppendChild(std::move(block));
}

Rml::Element* FindChatBubbleAtPoint(const InputState& state, float x, float y)
{
    if (!state.chat)
        return nullptr;

    const Rml::Vector2f point{x, y};
    const int child_count = state.chat->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (child &&
            child->IsClassSet("chat-message") &&
            child->IsPointWithinElement(point))
        {
            return child;
        }
    }

    return nullptr;
}

/* ---------------------------------------------------------
   FIRST-LINE SHIFT & WRAP DETECTION
--------------------------------------------------------- */

bool IsFirstLineReadyToShift(
    Rml::ElementText* text_element,
    float available_width,
    float cursor_width)
{
    if (!text_element || available_width <= 0.0f)
        return false;

    const Rml::String& text = text_element->GetText();
    if (text.empty())
        return false;

    if (text.find('\n') != Rml::String::npos)
        return true;

    const Rml::StringView first_line(text, 0, text.size());
    const float occupied_width = static_cast<float>(
        Rml::ElementUtilities::GetStringWidth(text_element, first_line));

    return occupied_width + cursor_width >= available_width;
}

bool HasNativeWrapped(InputState& state)
{
    const float line_height = state.input->GetLineHeight();
    if (line_height <= 0.0f)
        return false;

    const float client_height = state.input->GetClientHeight();
    if (client_height < line_height * 0.9f)
        return false;

    return state.input->GetScrollHeight() - client_height >= line_height * 0.75f;
}

/* ---------------------------------------------------------
   RMLUI-NATIVE LINE COUNT
--------------------------------------------------------- */

int CountWrappedLines(
    Rml::ElementText* text_element,
    float available_width,
    float cursor_width)
{
    if (!text_element)
        return 1;

    const Rml::String& text = text_element->GetText();
    if (text.empty())
        return 1;

    const float maximum_line_width = available_width - cursor_width;
    if (maximum_line_width <= 0.0f)
        return 1;

    int line_begin = 0;
    int line_count = 0;
    bool last_line = false;
    bool counted_trailing_empty = false;

    do
    {
        Rml::String line_content;
        int line_size = 0;
        float line_width = 0.0f;

        last_line = text_element->GenerateLine(
            line_content,
            line_size,
            line_width,
            line_begin,
            maximum_line_width,
            0.0f,
            false,
            false,
            false);

        int editable_length = static_cast<int>(line_content.size());
        if (!line_content.empty() && line_content.back() == '\n')
        {
            --editable_length;
        }

        const size_t space_begin = std::min(
            text.size(),
            static_cast<size_t>(line_begin + std::max(editable_length, 0)));

        const size_t found = text.find_first_not_of(' ', space_begin);
        const size_t space_end = found == Rml::String::npos ? text.size() : found;
        const size_t trailing_spaces = space_end - space_begin;

        if (trailing_spaces > 0)
        {
            line_size += static_cast<int>(trailing_spaces);

            if (space_end < text.size() && text[space_end] == '\n')
            {
                ++line_size;
            }

            if (space_end == text.size())
                last_line = true;
        }

        if (line_size <= 0)
        {
            ++line_count;
            counted_trailing_empty = true;
            break;
        }

        line_begin += line_size;
        ++line_count;
    }
    while (!last_line);

    if (!counted_trailing_empty &&
        !text.empty() &&
        text.back() == '\n' &&
        line_begin >= static_cast<int>(text.size()))
    {
        ++line_count;
    }

    return std::max(line_count, 1);
}

/* ---------------------------------------------------------
   RESPONSIVE TEXT WIDTH & SCROLL RANGES
--------------------------------------------------------- */

float GetBarTargetClientWidth(const InputState& state)
{
    float width = state.bar ? state.bar->GetClientWidth() : 0.0f;

    if (IsBarExpanded(state) && state.document)
    {
        if (Rml::Context* context = state.document->GetContext())
        {
            const float viewport_width = static_cast<float>(context->GetDimensions().x);
            if (viewport_width > 0.0f)
            {
                width = std::max(width, viewport_width * 0.88f);
            }
        }
    }

    return width;
}

float GetTextWidth(
    InputState& state,
    float control_height,
    float left_units,
    float right_units)
{
    const float scale = control_height / kControlUnits;
    const float horizontal_frame =
        state.input->GetBox().GetFrameSize(Rml::BoxArea::Padding).x;

    return std::max(
        1.0f,
        GetBarTargetClientWidth(state) -
        (left_units + right_units) * scale -
        horizontal_frame);
}

float GetMaxInputScroll(const InputState& state)
{
    if (!state.input || !state.scroll || !state.first_line_shifted)
        return 0.0f;

    const float line_height = state.input->GetLineHeight();
    if (line_height <= 0.0f)
        return 0.0f;

    const int hidden_rows = std::max(0, state.last_line_count - state.last_max_rows);
    if (hidden_rows <= 0)
        return 0.0f;

    const float logical_max = static_cast<float>(hidden_rows) * line_height;
    const float native_max = std::max(
        0.0f,
        state.scroll->GetScrollHeight() - state.scroll->GetClientHeight());

    return std::min(logical_max, native_max);
}

float GetMaxChatScroll(const InputState& state)
{
    if (!state.chat)
        return 0.0f;

    return std::max(0.0f, state.chat->GetScrollHeight() - state.chat->GetClientHeight());
}

/* ---------------------------------------------------------
   VSYNC-LOCKED GEMINI-GRADE FLUID SCROLL ENGINE
--------------------------------------------------------- */

void StartMomentumScroll(
    InputState& state,
    TouchTarget target,
    float raw_velocity_px_per_sec,
    TouchTarget carried_target,
    float carried_velocity,
    Uint64 carried_time_ms,
    Uint64 release_ms)
{
    if (target != TouchTarget::InputScroll && target != TouchTarget::ChatArea)
        return;

    const float dp_ratio = GetDpRatio(state);
    const float min_fling_velocity = kMinFlingVelocityDp * dp_ratio;

    if (std::fabs(raw_velocity_px_per_sec) < min_fling_velocity)
    {
        StopScrollAnimation(state);
        return;
    }

    const float abs_dp_vel = std::fabs(raw_velocity_px_per_sec) / dp_ratio;
    float speed_scale = 1.0f;
    if (abs_dp_vel > 500.0f)
    {
        const float t = std::min((abs_dp_vel - 500.0f) / 2700.0f, 1.0f);
        speed_scale = 1.0f + 1.25f * (t * (0.45f + 0.55f * t));
    }

    float velocity = raw_velocity_px_per_sec * speed_scale;

    if (carried_target == target &&
        release_ms >= carried_time_ms &&
        (release_ms - carried_time_ms) <= kChainWindowMs &&
        (carried_velocity * velocity) > 0.0f)
    {
        velocity += carried_velocity * kChainBoostFactor;
    }

    const float max_fling_dp =
        target == TouchTarget::ChatArea ? kChatMaxFlingVelocityDp : kInputMaxFlingVelocityDp;
    const float max_fling_velocity = max_fling_dp * dp_ratio;
    const float clamped_velocity = std::clamp(velocity, -max_fling_velocity, max_fling_velocity);

    const float current_scroll =
        target == TouchTarget::InputScroll
        ? (state.scroll ? state.scroll->GetScrollTop() : 0.0f)
        : (state.chat ? state.chat->GetScrollTop() : 0.0f);

    state.anim_mode = ScrollAnimMode::Momentum;
    state.anim_target = target;
    state.anim_goal_is_bottom = false;
    state.anim_scroll_pos = static_cast<double>(current_scroll);
    state.anim_velocity = clamped_velocity;
}

void StartSmoothScrollToBottom(InputState& state)
{
    if (!state.chat)
        return;

    const float goal_scroll = GetMaxChatScroll(state);
    const float current_scroll = state.chat->GetScrollTop();

    if (std::fabs(goal_scroll - current_scroll) <= kGeometryEpsilon)
    {
        StopScrollAnimation(state);
        state.chat->SetScrollTop(goal_scroll);
        return;
    }

    state.anim_mode = ScrollAnimMode::EaseToTarget;
    state.anim_target = TouchTarget::ChatArea;
    state.anim_goal_is_bottom = true;
    state.anim_scroll_pos = static_cast<double>(current_scroll);
    state.anim_goal_scroll = goal_scroll;
    state.anim_velocity = 0.0f;
}

void StartSmoothScrollToPosition(InputState& state, float goal_scroll)
{
    if (!state.chat)
        return;

    const float max_scroll = GetMaxChatScroll(state);
    const float clamped_goal = std::clamp(goal_scroll, 0.0f, max_scroll);
    const float current_scroll = state.chat->GetScrollTop();

    if (std::fabs(clamped_goal - current_scroll) <= kGeometryEpsilon)
    {
        StopScrollAnimation(state);
        state.chat->SetScrollTop(clamped_goal);
        return;
    }

    state.anim_mode = ScrollAnimMode::EaseToTarget;
    state.anim_target = TouchTarget::ChatArea;
    state.anim_goal_is_bottom = false;
    state.anim_scroll_pos = static_cast<double>(current_scroll);
    state.anim_goal_scroll = clamped_goal;
    state.anim_velocity = 0.0f;
}

void StepChatFrame(float fallback_dt)
{
    InputState& state = State();

    if (state.document == nullptr)
    {
        BindFromContext();
    }

    const Uint64 now_ms = SDL_GetTicks();
    const Uint64 now_perf = SDL_GetPerformanceCounter();
    const Uint64 freq = SDL_GetPerformanceFrequency();

    double dt = static_cast<double>(std::clamp(fallback_dt, 0.0f, 0.05f));
    if (state.last_frame_perf != 0 && now_perf > state.last_frame_perf && freq > 0)
    {
        const double measured =
            static_cast<double>(now_perf - state.last_frame_perf) /
            static_cast<double>(freq);
        if (measured > 0.0 && measured <= 0.12)
        {
            dt = std::clamp(measured, 0.0005, 0.05);
        }
    }
    state.last_frame_perf = now_perf;

    if (state.app_in_background || !state.document || !state.document->IsVisible())
    {
        if (KeyboardService* kb = GetKeyboardService())
        {
            kb->pauseInsetsPoll = false;
        }
        if (state.overscroll_rebounding)
            ResetOverscrollImmediate(state);
        return;
    }

    // 1. Pause keyboard JNI inset polling during active scroll/fling to avoid frame spikes
    const bool scroll_busy =
        (state.touch_active && (state.is_scrolling || state.overscroll_active)) ||
        state.anim_mode == ScrollAnimMode::Momentum;

    if (KeyboardService* kb = GetKeyboardService())
    {
        kb->pauseInsetsPoll = scroll_busy;
    }

    // 2. Sync live top status-bar & smoothed IME insets from KeyboardService
    SyncKeyboardInsetsIntoState(state, true);

    // 3. Long-press edit check on user bubbles
    if (state.long_press_pending)
    {
        if (HasOverlayVisible(state) ||
            !state.touch_active ||
            state.touch_target != TouchTarget::ChatArea ||
            state.is_scrolling ||
            state.overscroll_active ||
            state.touch_moved ||
            !state.long_press_bubble ||
            !IsBarExpanded(state))
        {
            CancelPendingLongPress(state);
        }
        else if (now_ms >= state.long_press_start_ms &&
                 (now_ms - state.long_press_start_ms) >= kLongPressDurationMs)
        {
            Rml::Element* target_bubble = state.long_press_bubble;
            CancelPendingLongPress(state);
            state.long_press_triggered = true;
            BeginEditMessage(state, target_bubble);
        }
    }

    bool visual_changed = false;

    // 4. Overscroll rubber-band spring return
    if (state.overscroll_rebounding && state.chat)
    {
        const float decay = std::exp(-kOverscrollSpringSnappiness * static_cast<float>(dt));
        const float next_visual = state.overscroll_visual_px * decay;

        if (next_visual <= kGeometryEpsilon)
        {
            ResetOverscrollImmediate(state);
        }
        else
        {
            ApplyOverscrollVisual(state, next_visual, false);
        }
        visual_changed = true;
    }

    // 5. Silky momentum & ease-to-target scrolling
    if (state.anim_mode != ScrollAnimMode::None)
    {
        Rml::Element* container =
            state.anim_target == TouchTarget::InputScroll ? state.scroll : state.chat;

        if (!container)
        {
            StopScrollAnimation(state);
        }
        else
        {
            const float max_scroll =
                state.anim_target == TouchTarget::InputScroll
                ? GetMaxInputScroll(state)
                : GetMaxChatScroll(state);

            if (max_scroll <= kGeometryEpsilon)
            {
                container->SetScrollTop(0.0f);
                StopScrollAnimation(state);
                visual_changed = true;
            }
            else if (state.anim_mode == ScrollAnimMode::Momentum)
            {
                const float dp_ratio = GetDpRatio(state);
                const float speed_dp = std::fabs(state.anim_velocity) / dp_ratio;
                const float high_t = std::clamp(speed_dp / kFrictionBlendSpeedDp, 0.0f, 1.0f);
                const float smooth_t = high_t * high_t * (3.0f - 2.0f * high_t);
                const double friction = static_cast<double>(
                    kFrictionLowSpeed + (kFrictionHighSpeed - kFrictionLowSpeed) * smooth_t);

                const double decay = std::exp(-friction * dt);
                const double delta =
                    static_cast<double>(state.anim_velocity) * (1.0 - decay) / friction;

                state.anim_scroll_pos += delta;
                state.anim_velocity = static_cast<float>(
                    static_cast<double>(state.anim_velocity) * decay);

                bool hit_edge = false;

                if (state.anim_scroll_pos <= 0.0)
                {
                    state.anim_scroll_pos = 0.0;
                    hit_edge = true;
                }
                else if (state.anim_scroll_pos >= static_cast<double>(max_scroll))
                {
                    state.anim_scroll_pos = static_cast<double>(max_scroll);
                    hit_edge = true;
                }

                container->SetScrollTop(static_cast<float>(state.anim_scroll_pos));
                visual_changed = true;

                if (state.anim_target == TouchTarget::InputScroll && state.input)
                {
                    state.input->SetScrollTop(0.0f);
                }

                const float stop_threshold = kStopVelocityDp * dp_ratio;
                if (hit_edge || std::fabs(state.anim_velocity) < stop_threshold)
                {
                    StopScrollAnimation(state);
                }
            }
            else if (state.anim_mode == ScrollAnimMode::EaseToTarget)
            {
                const double goal = static_cast<double>(
                    state.anim_goal_is_bottom
                    ? max_scroll
                    : std::clamp(state.anim_goal_scroll, 0.0f, max_scroll));

                const double alpha = 1.0 - std::exp(-static_cast<double>(kAutoScrollSnappiness) * dt);
                state.anim_scroll_pos += (goal - state.anim_scroll_pos) * alpha;

                if (std::fabs(goal - state.anim_scroll_pos) <= static_cast<double>(kGeometryEpsilon))
                {
                    container->SetScrollTop(static_cast<float>(goal));
                    StopScrollAnimation(state);
                }
                else
                {
                    container->SetScrollTop(static_cast<float>(state.anim_scroll_pos));
                }
                visual_changed = true;
            }
        }
    }

    if (visual_changed && state.document)
    {
        state.document->UpdateDocument();
    }
}

/* ---------------------------------------------------------
   SCROLL SYNC (#input-scroll)
--------------------------------------------------------- */

void SyncScroll(InputState& state, bool force_top, bool follow_end)
{
    if (!state.scroll || !state.input)
        return;

    if (state.anim_target == TouchTarget::InputScroll)
    {
        StopScrollAnimation(state);
    }

    state.input->SetScrollTop(0.0f);
    state.input->SetScrollLeft(0.0f);

    if (force_top)
    {
        state.scroll->SetScrollTop(0.0f);
        return;
    }

    const float line_height = state.input->GetLineHeight();
    if (line_height <= 0.0f)
        return;

    const int hidden_rows = std::max(0, state.last_line_count - state.last_max_rows);
    const float current_top = state.scroll->GetScrollTop();

    if (hidden_rows == 0)
    {
        if (current_top > kGeometryEpsilon)
            state.scroll->SetScrollTop(0.0f);
        return;
    }

    const float target = static_cast<float>(hidden_rows) * line_height;

    if (follow_end)
    {
        const float max_scroll = std::max(
            0.0f,
            state.scroll->GetScrollHeight() - state.scroll->GetClientHeight());

        if (max_scroll + kGeometryEpsilon < target && state.document)
        {
            state.document->UpdateDocument();
        }

        if (std::fabs(current_top - target) > kGeometryEpsilon)
        {
            state.scroll->SetScrollTop(target);
        }
    }
    else if (current_top > target + kGeometryEpsilon)
    {
        state.scroll->SetScrollTop(target);
    }
}

/* ---------------------------------------------------------
   RESET MULTILINE
--------------------------------------------------------- */

void ResetMultiline(InputState& state)
{
    if (state.touch_target == TouchTarget::InputScroll)
    {
        ResetTouchScroll(state);
    }

    if (state.anim_target == TouchTarget::InputScroll)
    {
        StopScrollAnimation(state);
    }

    state.first_line_shifted = false;
    state.last_line_count = 0;
    state.last_max_rows = 1;
    state.last_control_height = 0.0f;
    state.last_panel_width = 0.0f;
    state.last_scroll_height = -1.0f;
    state.last_textarea_height = -1.0f;
    state.last_bar_height = -1.0f;
    state.last_value.clear();

    if (state.word_break_configured)
    {
        state.input->SetProperty("word-break", "break-word");
    }

    state.word_break_configured = false;

    SetClass(state.bar, "multiline", false);

    state.scroll->RemoveProperty("width");
    state.scroll->RemoveProperty("height");

    state.input->RemoveProperty("width");
    state.input->RemoveProperty("height");

    state.bar->RemoveProperty("height");

    state.scroll->SetScrollTop(0.0f);
    state.scroll->SetScrollLeft(0.0f);

    state.input->SetScrollTop(0.0f);
    state.input->SetScrollLeft(0.0f);

    SyncViewportAndChatLayout(state, false);
}

/* ---------------------------------------------------------
   WING EXPAND / COLLAPSE TOGGLE
--------------------------------------------------------- */

void ToggleBarExpanded(InputState& state)
{
    if (!state.bar || !state.input)
        return;

    const bool expand = !IsBarExpanded(state);
    SetClass(state.bar, "expanded", expand);

    if (expand)
    {
        EnsureKeyboardShown(state);
    }
    else
    {
        CancelPendingLongPress(state);
        DismissKeyboard(state);

        if (state.touch_target == TouchTarget::InputScroll)
            ResetTouchScroll(state);

        if (state.anim_target == TouchTarget::InputScroll)
            StopScrollAnimation(state);
    }
}

/* ---------------------------------------------------------
   LONG-PRESS EDIT LIFECYCLE (EXPANDED PANEL ONLY)
--------------------------------------------------------- */

void CancelEdit(InputState& state, bool restore_scroll)
{
    if (!state.edit_active)
        return;

    ResetLastBubbleTap(state);
    state.edit_active = false;

    std::vector<Rml::String> backup = std::move(state.edit_backup_texts);
    state.edit_backup_texts.clear();

    if (backup.empty() || !state.document || !state.chat)
        return;

    ConfigureChatArea(state);

    for (const Rml::String& text : backup)
    {
        AppendChatBubble(state, text);
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);
    RelayoutAllChatBubbles(state);

    if (restore_scroll)
    {
        StopScrollAnimation(state);
        const float clamped_scroll = std::clamp(
            state.edit_saved_scroll_top,
            0.0f,
            GetMaxChatScroll(state));
        state.chat->SetScrollTop(clamped_scroll);
    }
}

void BeginEditMessage(InputState& state, Rml::Element* target_bubble)
{
    if (!state.document || !IsBarExpanded(state) || !state.chat || !state.input || !target_bubble)
        return;

    ResetLastBubbleTap(state);
    ResetOverscrollImmediate(state);

    if (state.edit_active)
    {
        CancelEdit(state, false);
    }

    std::vector<Rml::Element*> to_remove;
    std::vector<Rml::String> backup_texts;

    bool found_target = false;
    const int child_count = state.chat->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (!child || !child->IsClassSet("chat-message"))
            continue;

        if (child == target_bubble)
        {
            found_target = true;
        }

        if (found_target)
        {
            to_remove.push_back(child);
            backup_texts.push_back(GetBubbleText(child));
        }
    }

    if (!found_target || backup_texts.empty())
        return;

    StopScrollAnimation(state);
    ClearCarriedMomentum(state);
    state.edit_saved_scroll_top = state.chat->GetScrollTop();

    const Rml::String selected_text = backup_texts.front();

    for (Rml::Element* element : to_remove)
    {
        state.chat->RemoveChild(element);
    }

    state.edit_backup_texts = std::move(backup_texts);
    state.edit_active = true;

    struct EditEntryGuard
    {
        bool& flag;
        explicit EditEntryGuard(bool& value) : flag(value) { flag = true; }
        ~EditEntryGuard() { flag = false; }
    };

    EditEntryGuard entry_guard(state.entering_edit);

    ResetMultiline(state);

    if (SDL_Window* win = api::window())
    {
        SDL_ClearComposition(win);
    }

    state.input->SetValue(selected_text);
    state.document->UpdateDocument();

    UpdateInput(state);
    state.document->UpdateDocument();

    EnsureKeyboardShown(state);

    const int end_pos = static_cast<int>(selected_text.size());
    state.input->SetSelectionRange(end_pos, end_pos);

    SyncScroll(state, false, true);

    const float max_chat_scroll = GetMaxChatScroll(state);
    if (state.chat->GetScrollTop() > max_chat_scroll)
    {
        state.chat->SetScrollTop(max_chat_scroll);
    }
}

/* ---------------------------------------------------------
   SEND CURRENT MESSAGE (#send-button arrow)
--------------------------------------------------------- */

void SendCurrentMessage(InputState& state)
{
    if (!state.document || !IsBarExpanded(state) || !state.chat || !state.input)
        return;

    const Rml::String message = TrimMessage(state.input->GetValue());
    if (message.empty())
        return;

    ResetLastBubbleTap(state);
    ResetOverscrollImmediate(state);
    ClearCarriedMomentum(state);

    if (state.edit_active)
    {
        state.edit_active = false;
        state.edit_backup_texts.clear();
    }

    ConfigureChatArea(state);

    Rml::Element* appended_bubble = AppendChatBubble(state, message);

    state.input->SetValue("");
    ResetMultiline(state);
    SetClass(state.bar, "has-text", false);

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    const float chat_width = GetChatContentWidth(state);

    if (std::fabs(chat_width - state.last_chat_width) > kGeometryEpsilon)
    {
        RelayoutAllChatBubbles(state);
    }
    else if (appended_bubble != nullptr)
    {
        LayoutChatBubble(appended_bubble, chat_width);

        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);

        if (SyncBubbleCollapse(appended_bubble))
        {
            state.document->UpdateDocument();
            HideNativeScrollbars(state.chat);
        }
    }

    NotifyHistoryChanged(state);

    StartSmoothScrollToBottom(state);
    DismissKeyboard(state);
}

/* ---------------------------------------------------------
   APPLY MULTILINE GEOMETRY (UP TO 8 VISIBLE LINES)
--------------------------------------------------------- */

void ApplyMultilineLayout(
    InputState& state,
    int line_count,
    float control_height,
    float full_text_width)
{
    const float padding_height = control_height * (1.23f / kControlUnits);
    const float extra_gap = control_height * (kExtraGap / kControlUnits);
    const float line_height = state.input->GetLineHeight();

    if (line_height <= 0.0f)
        return;

    int maximum_rows = kMaxInputVisibleRows;
    if (state.document)
    {
        if (Rml::Context* context = state.document->GetContext())
        {
            const float viewport_height = static_cast<float>(context->GetDimensions().y);
            if (viewport_height > kGeometryEpsilon)
            {
                const float max_bar_height = viewport_height * 0.46f;
                const float max_scroll_px = std::max(
                    line_height,
                    max_bar_height - control_height - padding_height - extra_gap);
                const int viewport_rows = std::max(
                    2,
                    static_cast<int>(std::floor(max_scroll_px / line_height + 0.05f)));
                maximum_rows = std::min(kMaxInputVisibleRows, viewport_rows);
            }
        }
    }

    const int clamped_lines = std::max(line_count, 1);
    const int visible_rows = std::min(clamped_lines, maximum_rows);
    const int textarea_rows =
        clamped_lines >= maximum_rows ? clamped_lines + 1 : visible_rows;

    const float scroll_box_height = static_cast<float>(visible_rows) * line_height;
    const float textarea_height = static_cast<float>(textarea_rows) * line_height;
    const float text_height = scroll_box_height + padding_height;
    const float bar_height = text_height + control_height + extra_gap;

    if (std::fabs(full_text_width - state.last_panel_width) > kGeometryEpsilon)
    {
        state.scroll->SetProperty("width", Pixels(full_text_width));
        state.input->SetProperty("width", Pixels(full_text_width));
        state.last_panel_width = full_text_width;
    }

    if (std::fabs(scroll_box_height - state.last_scroll_height) > kGeometryEpsilon)
    {
        state.scroll->SetProperty("height", Pixels(scroll_box_height));
        state.last_scroll_height = scroll_box_height;
    }

    if (std::fabs(textarea_height - state.last_textarea_height) > kGeometryEpsilon)
    {
        state.input->SetProperty("height", Pixels(textarea_height));
        state.last_textarea_height = textarea_height;
    }

    if (std::fabs(bar_height - state.last_bar_height) > kGeometryEpsilon)
    {
        state.bar->SetProperty("height", Pixels(bar_height));
        state.last_bar_height = bar_height;
    }

    state.last_line_count = clamped_lines;
    state.last_max_rows = maximum_rows;
    state.last_control_height = control_height;

    SyncViewportAndChatLayout(state, false);
}

/* ---------------------------------------------------------
   INPUT UPDATE
--------------------------------------------------------- */

void UpdateInput(InputState& state)
{
    if (state.updating || !state.input || !state.scroll ||
        !state.bar || !state.wing_hit || !state.chat)
    {
        return;
    }

    struct UpdateGuard
    {
        bool& flag;
        explicit UpdateGuard(bool& value) : flag(value) { flag = true; }
        ~UpdateGuard() { flag = false; }
    };

    UpdateGuard guard(state.updating);

    const Rml::String value = state.input->GetValue();

    SetClass(state.bar, "has-text", HasVisibleText(value));

    if (value.empty())
    {
        ResetMultiline(state);

        if (state.edit_active && !state.entering_edit)
        {
            CancelEdit(state, true);
        }
        return;
    }

    Rml::ElementText* text_element = GetTextElement(state.input);
    if (!text_element)
        return;

    const float control_height = state.wing_hit->GetOffsetHeight();
    if (control_height <= 0.0f)
        return;

    const float cursor_width = std::round(
        Rml::ElementUtilities::GetDensityIndependentPixelRatio(text_element));

    bool just_shifted = false;

    if (!state.first_line_shifted)
    {
        const float first_line_width =
            GetTextWidth(state, control_height, kFirstLeft, kFirstRight);

        const bool reached_width =
            IsFirstLineReadyToShift(text_element, first_line_width, cursor_width);

        const bool already_wrapped = !reached_width && HasNativeWrapped(state);

        if (!reached_width && !already_wrapped)
        {
            state.last_value = value;
            return;
        }

        state.first_line_shifted = true;
        just_shifted = true;

        SetClass(state.bar, "multiline", true);
        ConfigureMultilineWordBreak(state);
    }

    const float full_width =
        GetTextWidth(state, control_height, kMultilineLeft, kMultilineRight);

    const bool responsive_size_changed =
        std::fabs(control_height - state.last_control_height) > kGeometryEpsilon ||
        std::fabs(full_width - state.last_panel_width) > kGeometryEpsilon;

    const int corrected_line_count =
        CountWrappedLines(text_element, full_width, cursor_width);

    const bool append_only = IsAppendOnly(state.last_value, value);

    int final_line_count = corrected_line_count;
    if (append_only && !responsive_size_changed)
    {
        final_line_count = std::max(final_line_count, state.last_line_count);
    }

    const bool line_count_changed = final_line_count != state.last_line_count;

    if (just_shifted || line_count_changed || responsive_size_changed)
    {
        ApplyMultilineLayout(state, final_line_count, control_height, full_width);
    }

    SyncScroll(state, just_shifted && final_line_count == 1, append_only);
    state.last_value = value;
}

/* ---------------------------------------------------------
   WEIGHTED HIGH-RES FLING VELOCITY ESTIMATION
--------------------------------------------------------- */

float ComputeFlingVelocity(const InputState& state, Uint64 release_perf)
{
    if (state.velocity_sample_count < 2)
        return 0.0f;

    const Uint64 freq = SDL_GetPerformanceFrequency();
    if (freq == 0)
        return 0.0f;

    const double inv_freq = 1.0 / static_cast<double>(freq);

    if (release_perf > state.last_motion_perf)
    {
        const double pause_sec =
            static_cast<double>(release_perf - state.last_motion_perf) * inv_freq;
        if (pause_sec > kFlingStationaryCutoffSec)
            return 0.0f;
    }

    const size_t n = state.velocity_sample_count;
    const Uint64 newest_perf = state.velocity_samples[n - 1].perf_ticks;

    size_t first_idx = n - 1;
    for (size_t i = n; i-- > 0;)
    {
        const double age_sec =
            newest_perf >= state.velocity_samples[i].perf_ticks
            ? static_cast<double>(newest_perf - state.velocity_samples[i].perf_ticks) * inv_freq
            : 0.0;

        if (age_sec <= kVelocityWindowSec)
        {
            first_idx = i;
        }
        else
        {
            break;
        }
    }

    if (first_idx >= n - 1)
        return 0.0f;

    double weighted_vel_sum = 0.0;
    double weight_sum = 0.0;
    double prev_seg_vel = 0.0;
    bool have_prev_seg = false;

    const double total_span = std::max(
        0.001,
        static_cast<double>(newest_perf - state.velocity_samples[first_idx].perf_ticks) * inv_freq);

    for (size_t i = first_idx + 1; i < n; ++i)
    {
        const TouchSample& a = state.velocity_samples[i - 1];
        const TouchSample& b = state.velocity_samples[i];

        if (b.perf_ticks <= a.perf_ticks)
            continue;

        const double seg_dt =
            static_cast<double>(b.perf_ticks - a.perf_ticks) * inv_freq;
        if (seg_dt < 0.0006)
            continue;

        const double seg_vel = -static_cast<double>(b.y - a.y) / seg_dt;

        if (i == n - 1 &&
            have_prev_seg &&
            seg_dt < 0.014 &&
            std::fabs(seg_vel) < std::fabs(prev_seg_vel) * 0.45)
        {
            continue;
        }

        const double progress = std::clamp(
            static_cast<double>(b.perf_ticks - state.velocity_samples[first_idx].perf_ticks) *
                inv_freq / total_span,
            0.0,
            1.0);

        const double recency_weight = (0.30 + 1.70 * progress * progress) * seg_dt;

        weighted_vel_sum += seg_vel * recency_weight;
        weight_sum += recency_weight;
        prev_seg_vel = seg_vel;
        have_prev_seg = true;
    }

    if (weight_sum <= 0.0)
        return 0.0f;

    return static_cast<float>(weighted_vel_sum / weight_sum);
}

/* ---------------------------------------------------------
   MOBILE TOUCH HANDLER
--------------------------------------------------------- */

bool HandleTouchScrollEvent(const SDL_Event& event)
{
    if (event.type != SDL_EVENT_FINGER_DOWN &&
        event.type != SDL_EVENT_FINGER_MOTION &&
        event.type != SDL_EVENT_FINGER_UP &&
        event.type != SDL_EVENT_FINGER_CANCELED)
    {
        return false;
    }

    InputState& state = State();

    if (event.type == SDL_EVENT_FINGER_CANCELED)
    {
        if (state.touch_active &&
            event.tfinger.touchID == state.touch_id &&
            event.tfinger.fingerID == state.finger_id)
        {
            ClearCarriedMomentum(state);
            ResetOverscrollImmediate(state);
            ResetLastBubbleTap(state);
            ResetTouchScroll(state);
            return true;
        }
        return false;
    }

    if (HasOverlayVisible(state))
    {
        if (state.touch_active || state.overscroll_visual_px > 0.0f)
        {
            ClearCarriedMomentum(state);
            ResetOverscrollImmediate(state);
            ResetLastBubbleTap(state);
            ResetTouchScroll(state);
        }
        return false;
    }

    if (!state.document || !state.document->IsVisible() ||
        !state.bar || !state.wing_hit || !state.scroll ||
        !state.send_button || !state.chat || !state.input)
    {
        return false;
    }

    Rml::Context* context = state.document->GetContext();
    if (!context)
        return false;

    const Rml::Vector2i dims = context->GetDimensions();
    if (dims.x <= 0 || dims.y <= 0)
        return false;

    const float x = event.tfinger.x * static_cast<float>(dims.x);
    const float y = event.tfinger.y * static_cast<float>(dims.y);

    const auto is_point_inside = [x, y](Rml::Element* element, float pad) {
        if (!element)
            return false;

        const Rml::Vector2f box_pos = element->GetAbsoluteOffset(Rml::BoxArea::Border);
        const Rml::Vector2f box_size = element->GetBox().GetSize(Rml::BoxArea::Border);

        if (box_size.x <= 0.0f || box_size.y <= 0.0f)
            return false;

        return x >= box_pos.x - pad &&
               x <= box_pos.x + box_size.x + pad &&
               y >= box_pos.y - pad &&
               y <= box_pos.y + box_size.y + pad;
    };

    const float control_height = state.wing_hit->GetOffsetHeight();

    if (event.type == SDL_EVENT_FINGER_DOWN)
    {
        if (state.touch_active)
            return false;

        TouchTarget target = TouchTarget::None;
        float start_scroll_top = 0.0f;

        const bool expanded = IsBarExpanded(state);
        const float send_pad = std::max(8.0f, control_height * 0.18f);

        if (expanded &&
            HasVisibleText(state.input->GetValue()) &&
            is_point_inside(state.send_button, send_pad))
        {
            target = TouchTarget::SendButton;
        }
        else if (is_point_inside(state.wing_hit, 0.0f))
        {
            target = TouchTarget::WingHit;
        }
        else if (expanded && is_point_inside(state.scroll, 0.0f))
        {
            target = TouchTarget::InputScroll;
            start_scroll_top = state.scroll->GetScrollTop();
        }
        else if (expanded && is_point_inside(state.bar, 0.0f))
        {
            target = TouchTarget::InputGuard;
        }
        else if (is_point_inside(state.chat, 0.0f))
        {
            target = TouchTarget::ChatArea;
            start_scroll_top = state.chat->GetScrollTop();
        }
        else if (expanded && !HasDataActionAtPoint(state.document, x, y))
        {
            target = TouchTarget::InputGuard;
        }

        if (target == TouchTarget::None)
            return false;

        if (target != TouchTarget::ChatArea)
        {
            ResetLastBubbleTap(state);
        }

        const Uint64 now_ms = SDL_GetTicks();
        const Uint64 now_perf = SDL_GetPerformanceCounter();
        const float dp_ratio = GetDpRatio(state);

        const bool was_gliding =
            (target == TouchTarget::InputScroll || target == TouchTarget::ChatArea) &&
            state.anim_mode == ScrollAnimMode::Momentum &&
            state.anim_target == target &&
            std::fabs(state.anim_velocity) > 70.0f * dp_ratio;

        if (was_gliding)
        {
            state.carried_target = target;
            state.carried_velocity = state.anim_velocity;
            state.carried_time_ms = now_ms;
        }
        else
        {
            ClearCarriedMomentum(state);
        }

        if (state.anim_target == target)
        {
            StopScrollAnimation(state);
        }

        if (target == TouchTarget::ChatArea && state.overscroll_rebounding)
        {
            ResetOverscrollImmediate(state);
        }

        state.touch_target = target;
        state.touch_active = true;
        state.is_scrolling = false;
        state.touch_moved = false;
        state.caught_momentum = was_gliding;
        state.long_press_triggered = false;
        state.touch_id = event.tfinger.touchID;
        state.finger_id = event.tfinger.fingerID;
        state.touch_start_x = x;
        state.touch_start_y = y;
        state.touch_start_scroll_top = start_scroll_top;
        state.smoothed_drag_y = y;
        state.have_smoothed_drag_y = false;
        state.last_motion_perf = now_perf;
        state.velocity_sample_count = 0;

        state.overscroll_armed = false;
        state.overscroll_active = false;
        state.overscroll_start_y = y;
        state.overscroll_pull_px = 0.0f;

        if (target == TouchTarget::ChatArea &&
            !was_gliding &&
            !state.edit_active &&
            HasChatMessages(state))
        {
            const float max_chat_scroll = GetMaxChatScroll(state);
            const bool started_at_bottom =
                max_chat_scroll <= kGeometryEpsilon ||
                (max_chat_scroll - start_scroll_top) <= kOverscrollBottomSlopDp * dp_ratio;

            state.overscroll_armed = started_at_bottom;
        }

        if (target == TouchTarget::InputScroll || target == TouchTarget::ChatArea)
        {
            PushVelocitySample(state, now_perf, y);
        }

        if (target == TouchTarget::ChatArea && expanded && !was_gliding)
        {
            if (Rml::Element* bubble = FindChatBubbleAtPoint(state, x, y))
            {
                state.long_press_pending = true;
                state.long_press_start_ms = now_ms;
                state.long_press_bubble = bubble;
            }
            else
            {
                CancelPendingLongPress(state);
            }
        }
        else
        {
            CancelPendingLongPress(state);
        }

        return true;
    }

    if (!state.touch_active ||
        event.tfinger.touchID != state.touch_id ||
        event.tfinger.fingerID != state.finger_id)
    {
        return false;
    }

    if (event.type == SDL_EVENT_FINGER_MOTION)
    {
        if (state.touch_target == TouchTarget::SendButton ||
            state.touch_target == TouchTarget::WingHit ||
            state.touch_target == TouchTarget::InputGuard)
        {
            return true;
        }

        if (state.long_press_triggered)
            return true;

        const Uint64 now_perf = SDL_GetPerformanceCounter();
        state.last_motion_perf = now_perf;
        PushVelocitySample(state, now_perf, y);

        const float dp_ratio = GetDpRatio(state);
        const float drag_threshold = std::max(5.5f, kLightScrollDragDp * dp_ratio);
        const float overscroll_activate = kOverscrollActivateDragDp * dp_ratio;

        const float dx = x - state.touch_start_x;
        const float dy = y - state.touch_start_y;

        if (state.overscroll_active)
        {
            const float raw_pull = std::max(0.0f, state.overscroll_start_y - y);
            state.overscroll_pull_px = raw_pull;

            if (raw_pull <= kGeometryEpsilon)
            {
                ApplyOverscrollVisual(state, 0.0f, false);
            }
            else
            {
                const float max_shift = kOverscrollMaxShiftDp * dp_ratio;
                const float visual_px =
                    max_shift * (1.0f - std::exp(-raw_pull / (max_shift * 2.1f)));
                const bool ready = raw_pull >= kOverscrollTriggerDp * dp_ratio;
                ApplyOverscrollVisual(state, visual_px, ready);
            }

            return true;
        }

        const float max_scroll =
            state.touch_target == TouchTarget::InputScroll
            ? GetMaxInputScroll(state)
            : GetMaxChatScroll(state);

        if (!state.is_scrolling)
        {
            if (std::fabs(dx) >= drag_threshold || std::fabs(dy) >= drag_threshold)
            {
                state.touch_moved = true;
                CancelPendingLongPress(state);
                ResetLastBubbleTap(state);
            }

            if (state.touch_target == TouchTarget::ChatArea &&
                state.overscroll_armed &&
                dy < 0.0f)
            {
                if (dy <= -overscroll_activate &&
                    std::fabs(dy) >= std::fabs(dx) * kOverscrollVerticalRatio)
                {
                    state.overscroll_active = true;
                    state.overscroll_start_y = y;
                    state.overscroll_pull_px = 0.0f;
                    CancelPendingLongPress(state);
                    ResetLastBubbleTap(state);
                }
                return true;
            }

            if (max_scroll > kGeometryEpsilon && std::fabs(dy) >= drag_threshold)
            {
                state.overscroll_armed = false;
                state.is_scrolling = true;
                CancelPendingLongPress(state);
                ResetLastBubbleTap(state);
                state.touch_start_y = y;
                state.smoothed_drag_y = y;
                state.have_smoothed_drag_y = true;
                state.touch_start_scroll_top =
                    state.touch_target == TouchTarget::InputScroll
                    ? state.scroll->GetScrollTop()
                    : state.chat->GetScrollTop();
            }

            return true;
        }

        if (max_scroll <= kGeometryEpsilon)
            return true;

        state.smoothed_drag_y =
            state.have_smoothed_drag_y
            ? (state.smoothed_drag_y * 0.16f + y * 0.84f)
            : y;
        state.have_smoothed_drag_y = true;

        const float delta_y = state.smoothed_drag_y - state.touch_start_y;
        const float target_scroll = std::clamp(
            state.touch_start_scroll_top - delta_y,
            0.0f,
            max_scroll);

        if (state.touch_target == TouchTarget::InputScroll)
        {
            state.scroll->SetScrollTop(target_scroll);
            state.input->SetScrollTop(0.0f);
        }
        else if (state.touch_target == TouchTarget::ChatArea)
        {
            state.chat->SetScrollTop(target_scroll);
        }

        return true;
    }

    if (event.type == SDL_EVENT_FINGER_UP)
    {
        const TouchTarget target = state.touch_target;

        if (target == TouchTarget::InputGuard)
        {
            ResetTouchScroll(state);
            return true;
        }

        if (target == TouchTarget::SendButton)
        {
            const float release_slop = std::max(18.0f, control_height * 0.45f);
            const bool still_on_button = is_point_inside(state.send_button, release_slop);

            ResetTouchScroll(state);

            if (still_on_button)
            {
                SendCurrentMessage(state);
            }
            return true;
        }

        if (target == TouchTarget::WingHit)
        {
            const float release_slop = std::max(14.0f, control_height * 0.30f);
            const bool still_on_wing = is_point_inside(state.wing_hit, release_slop);

            ResetTouchScroll(state);

            if (still_on_wing)
            {
                ToggleBarExpanded(state);
            }
            return true;
        }

        if (state.overscroll_active)
        {
            const float pull_px = state.overscroll_pull_px;
            const float trigger_px = kOverscrollTriggerDp * GetDpRatio(state);

            ResetLastBubbleTap(state);
            ResetTouchScroll(state);

            if (pull_px >= trigger_px)
            {
                StartNewChatSession(state);
            }
            else
            {
                StartOverscrollRebound(state);
            }
            return true;
        }

        if (state.long_press_triggered)
        {
            ResetLastBubbleTap(state);
            ResetTouchScroll(state);
            return true;
        }

        const Uint64 now_ms = SDL_GetTicks();
        const Uint64 now_perf = SDL_GetPerformanceCounter();
        const bool was_scrolling = state.is_scrolling;
        const bool was_moved = state.touch_moved;
        const bool was_catching = state.caught_momentum;
        const float tap_x = state.touch_start_x;
        const float tap_y = state.touch_start_y;

        const TouchTarget carried_target = state.carried_target;
        const float carried_velocity = state.carried_velocity;
        const Uint64 carried_time_ms = state.carried_time_ms;
        ClearCarriedMomentum(state);

        const float fling_velocity =
            was_scrolling ? ComputeFlingVelocity(state, now_perf) : 0.0f;

        ResetTouchScroll(state);

        if (was_scrolling)
        {
            ResetLastBubbleTap(state);
            StartMomentumScroll(
                state,
                target,
                fling_velocity,
                carried_target,
                carried_velocity,
                carried_time_ms,
                now_ms);
        }
        else if (!was_moved && !was_catching)
        {
            if (target == TouchTarget::ChatArea)
            {
                Rml::Element* tapped_bubble = FindChatBubbleAtPoint(state, tap_x, tap_y);

                if (tapped_bubble != nullptr && tapped_bubble->IsClassSet("collapsible"))
                {
                    const float max_dist = kDoubleTapMaxDistanceDp * GetDpRatio(state);
                    const float dx = tap_x - state.last_tap_x;
                    const float dy = tap_y - state.last_tap_y;
                    const bool is_double_tap =
                        state.last_tap_bubble == tapped_bubble &&
                        now_ms >= state.last_tap_ms &&
                        (now_ms - state.last_tap_ms) <= kDoubleTapMaxIntervalMs &&
                        (dx * dx + dy * dy) <= (max_dist * max_dist);

                    if (is_double_tap)
                    {
                        ResetLastBubbleTap(state);
                        ToggleBubbleExpanded(state, tapped_bubble);
                    }
                    else
                    {
                        state.last_tap_bubble = tapped_bubble;
                        state.last_tap_ms = now_ms;
                        state.last_tap_x = tap_x;
                        state.last_tap_y = tap_y;
                    }
                    return true;
                }

                ResetLastBubbleTap(state);

                if (HasDataActionAtPoint(state.chat, tap_x, tap_y))
                {
                    const int px = static_cast<int>(std::round(tap_x));
                    const int py = static_cast<int>(std::round(tap_y));

                    context->ProcessMouseMove(px, py, 0);
                    context->ProcessMouseButtonDown(0, 0);
                    context->ProcessMouseButtonUp(0, 0);
                }
                return true;
            }

            if (target == TouchTarget::InputScroll)
            {
                const Rml::Vector2f in_pos = state.input->GetAbsoluteOffset(Rml::BoxArea::Content);
                const Rml::Vector2f in_size = state.input->GetBox().GetSize(Rml::BoxArea::Content);
                const Rml::Vector2f sc_pos = state.scroll->GetAbsoluteOffset(Rml::BoxArea::Content);
                const Rml::Vector2f sc_size = state.scroll->GetBox().GetSize(Rml::BoxArea::Content);

                const float min_x = std::max(in_pos.x, sc_pos.x) + 1.0f;
                const float max_x = std::min(in_pos.x + in_size.x, sc_pos.x + sc_size.x) - 1.0f;
                const float min_y = std::max(in_pos.y, sc_pos.y) + 1.0f;
                const float max_y = std::min(in_pos.y + in_size.y, sc_pos.y + sc_size.y) - 1.0f;

                float clamped_x = tap_x;
                float clamped_y = tap_y;

                if (max_x > min_x)
                    clamped_x = std::clamp(tap_x, min_x, max_x);
                if (max_y > min_y)
                    clamped_y = std::clamp(tap_y, min_y, max_y);

                const int px = static_cast<int>(std::round(clamped_x));
                const int py = static_cast<int>(std::round(clamped_y));

                context->ProcessMouseMove(px, py, 0);
                context->ProcessMouseButtonDown(0, 0);
                context->ProcessMouseButtonUp(0, 0);

                EnsureKeyboardShown(state);
                ClearTextSelection(state);
            }
        }
        else
        {
            ResetLastBubbleTap(state);
        }

        return true;
    }

    return false;
}

/* ---------------------------------------------------------
   RML EVENT HANDLER
--------------------------------------------------------- */

void HandleRmlEvent(Rml::Event& event)
{
    Rml::Element* target = event.GetTargetElement();
    if (!target)
        return;

    InputState& state = State();
    const Rml::String& type = event.GetType();

    if ((type == "click" || type == "dblclick") && HasOverlayVisible(state))
        return;

    if (type == "dblclick")
    {
        if (IsInsideElement(target, kChatId))
        {
            if (Rml::Element* bubble = FindChatBubbleAncestor(target);
                bubble != nullptr && bubble->IsClassSet("collapsible"))
            {
                ToggleBubbleExpanded(state, bubble);
            }

            ClearTextSelection(state);
            event.StopPropagation();
            return;
        }

        if (IsInsideInput(target))
        {
            ClearTextSelection(state);
            event.StopPropagation();
            return;
        }
    }

    if (type == "click" && IsInsideElement(target, kWingHitId))
    {
        ToggleBarExpanded(state);
        return;
    }

    if (type == "click" && IsInsideElement(target, kSendButtonId))
    {
        SendCurrentMessage(state);
        event.StopPropagation();
        return;
    }

    if (type == "change" && target->GetId() == kInputId)
    {
        UpdateInput(state);
        return;
    }

    if (type == "transitionend")
    {
        const Rml::String& id = target->GetId();

        if ((id == kInputId || id == kScrollId || id == kBarId || id == kChatId) &&
            state.first_line_shifted && !state.updating)
        {
            if (id == kBarId)
            {
                UpdateInput(state);
            }
            else
            {
                SyncScroll(state, false, false);
            }
        }
    }
}

/* ---------------------------------------------------------
   CHAT SERVICE IMPLEMENTATION (Exposed via api::provide("chat", ...))
--------------------------------------------------------- */

void ServiceSetHistoryCallbacks(ChatHistorySyncFn onChanged, ChatNewSessionFn onNewChat)
{
    g_history_sync_callback = onChanged;
    g_new_session_callback  = onNewChat;
}

void ServiceLoadMessages(const char* const* messages, size_t count)
{
    InputState& state = State();

    if (!state.document || !state.chat)
        return;

    ResetOverscrollImmediate(state);
    StopScrollAnimation(state);
    ClearCarriedMomentum(state);
    ResetLastBubbleTap(state);
    CancelPendingLongPress(state);

    if (state.edit_active)
    {
        state.edit_active = false;
        state.edit_backup_texts.clear();
    }

    SyncKeyboardInsetsIntoState(state, false);
    ConfigureChatArea(state);
    SyncViewportAndChatLayout(state, false);
    ClearAllChatBubbles(state);

    if (messages != nullptr && count > 0)
    {
        for (size_t i = 0; i < count; ++i)
        {
            if (messages[i] != nullptr && messages[i][0] != '\0')
            {
                AppendChatBubble(state, Rml::String(messages[i]));
            }
        }

        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);
        RelayoutAllChatBubbles(state);
        state.chat->SetScrollTop(GetMaxChatScroll(state));
    }
    else
    {
        state.chat->SetScrollTop(0.0f);
        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);
    }
}

void ServiceCancelTouch()
{
    InputState& state = State();
    StopScrollAnimation(state);
    ClearCarriedMomentum(state);
    ResetOverscrollImmediate(state);
    ResetLastBubbleTap(state);
    ResetTouchScroll(state);
}

bool ServiceIsScrolling()
{
    const InputState& state = State();
    return state.is_scrolling || state.overscroll_active;
}

void ServiceSyncInputLayout()
{
    InputState& state = State();

    if (!state.document || !state.input || !state.bar || !state.scroll)
        return;

    state.last_value = "\x01";
    state.last_line_count = 0;

    state.document->UpdateDocument();
    UpdateInput(state);
    state.document->UpdateDocument();

    if (state.first_line_shifted)
    {
        SyncScroll(state, false, false);
    }
}

void ServiceAppendAiMessage(const char* text)
{
    InputState& state = State();

    if (!state.document || !state.chat || text == nullptr || text[0] == '\0')
        return;

    ConfigureChatArea(state);
    AppendAiResponseBlock(state, Rml::String(text));

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);
    StartSmoothScrollToBottom(state);
}

/* ---------------------------------------------------------
   INDEPENDENT MODULE REGISTRATION (Init = 100, RenderLayer = 1002)
--------------------------------------------------------- */

class ObsidianWingChatModule final : public api::Module
{
public:
    const char* name() const override { return "ObsidianWingChat"; }

    void onInit() override
    {
        State() = InputState{};
        g_history_sync_callback = nullptr;
        g_new_session_callback  = nullptr;

        m_service.setHistoryCallbacks = &ServiceSetHistoryCallbacks;
        m_service.loadMessages        = &ServiceLoadMessages;
        m_service.cancelTouch         = &ServiceCancelTouch;
        m_service.isScrolling         = &ServiceIsScrolling;
        m_service.syncInputLayout     = &ServiceSyncInputLayout;
        m_service.appendAiMessage     = &ServiceAppendAiMessage;

        api::provide(kChatServiceName, &m_service);
        BindFromContext();
    }

    bool onEvent(const SDL_Event& event) override
    {
        return HandleTouchScrollEvent(event);
    }

    void onUpdate(float dt) override
    {
        StepChatFrame(dt);
    }

    void onResize(int /*w*/, int /*h*/, float /*dpi*/) override
    {
        InputState& state = State();
        if (state.document && state.document->IsVisible() && state.chat)
        {
            state.document->UpdateDocument();
            SyncViewportAndChatLayout(state, false);
            RelayoutAllChatBubbles(state);
        }
    }

    void onPause(bool paused) override
    {
        InputState& state = State();
        state.app_in_background = paused;

        if (paused)
        {
            if (KeyboardService* kb = GetKeyboardService())
            {
                kb->pauseInsetsPoll = false;
            }
            StopScrollAnimation(state);
            ClearCarriedMomentum(state);
            ResetOverscrollImmediate(state);
            ResetLastBubbleTap(state);
            ResetTouchScroll(state);
        }
        else
        {
            state.last_frame_perf = 0;
        }
    }

    void onShutdown() override
    {
        // Remove service BEFORE tearing down state (api.h lifetime contract)
        api::removeService(kChatServiceName);

        if (KeyboardService* kb = GetKeyboardService())
        {
            kb->pauseInsetsPoll = false;
        }

        g_history_sync_callback = nullptr;
        g_new_session_callback  = nullptr;

        InputState& state = State();
        DetachDocumentListeners(state);
        state = InputState{};
        m_service = ChatService{};
    }

private:
    ChatService m_service{};
};

} // namespace

REGISTER_MODULE_EX(ObsidianWingChatModule, 100, 1002)
