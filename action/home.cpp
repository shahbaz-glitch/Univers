#if !defined(__ANDROID__)
#error "home.cpp targets Android only."
#endif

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

// Legacy v1 contract preserved untouched for backward compatibility.
struct ChatService {
    uint32_t version = 1;
    void (*set_history_callbacks)(ChatHistorySyncFn on_changed, ChatNewSessionFn on_new_chat) = nullptr;
    void (*load_messages)(const char* const* messages, size_t count) = nullptr;
    void (*cancel_touch)() = nullptr;
    bool (*is_scrolling)() = nullptr;
    void (*sync_input_layout)() = nullptr;
    void (*append_ai_message)(const char* text) = nullptr;
};

struct ChatMessageItem {
    bool is_ai = false;
    const char* text = nullptr;
};

// Called when the mounted tail changes (new user message, finished AI reply, or edited branch).
// loaded_start_index is the index in the full session where items[0] begins,
// so panel.cpp safely preserves unloaded older messages [0 .. loaded_start_index - 1].
using ChatHistoryV2SyncFn = void (*)(
    const ChatMessageItem* items,
    size_t count,
    size_t loaded_start_index);

// Called when the user scrolls within 1 screen of the top and older messages remain.
using ChatLoadOlderFn = void (*)(size_t before_index, size_t max_turns);

// Role-aware, lazy-loaded history contract (provider name: "chat_history").
struct ChatHistoryService {
    uint32_t version = 1;
    void (*set_callbacks)(
        ChatHistoryV2SyncFn on_changed,
        ChatNewSessionFn on_new_chat,
        ChatLoadOlderFn on_load_older) = nullptr;
    // Loads the tail of a session from a candidate slice ending at total_count.
    // Returns the exact number of messages mounted from the end of items.
    size_t (*load_messages)(
        const ChatMessageItem* items,
        size_t count,
        size_t total_count) = nullptr;
    // Prepends older messages from a candidate slice ending at end_index (== loaded_start_index).
    // Returns the exact number of messages mounted from the end of items.
    size_t (*prepend_messages)(
        const ChatMessageItem* items,
        size_t count,
        size_t end_index) = nullptr;
};

using ChatAiSendFn          = void (*)(const char* message);
using ChatAiResetFn         = void (*)();
using ChatAiInterceptFn     = bool (*)(const char* message);
using ChatAiHistoryLoadedFn = void (*)(
    const ChatMessageItem* items,
    size_t count,
    size_t start_index,
    size_t total_count);

// Streaming AI, notice & command contract (provider name: "chat_ai").
struct ChatAiService {
    uint32_t version = 1;
    void (*set_callbacks)(ChatAiSendFn on_send, ChatAiResetFn on_reset) = nullptr;
    void (*set_command_interceptor)(ChatAiInterceptFn on_command) = nullptr;
    void (*set_history_loaded_callback)(ChatAiHistoryLoadedFn on_loaded) = nullptr;
    uint64_t (*begin_ai_message)(const char* initial_text) = nullptr;
    void (*update_ai_message)(uint64_t id, const char* text) = nullptr;
    void (*finish_ai_message)(uint64_t id, bool save_to_history) = nullptr;
    void (*remove_ai_message)(uint64_t id) = nullptr;
    // Appends a temporary (non-saved) note without disturbing any active AI stream.
    void (*append_notice)(const char* text) = nullptr;
    void (*new_chat)() = nullptr;
};

// Optional popup menu contract (provider name: "wing_menu").
struct WingMenuService {
    uint32_t version = 1;
    void (*toggle)() = nullptr;
    void (*close)() = nullptr;
};

namespace {

constexpr char kBarId[]            = "input-bar";
constexpr char kWingHitId[]        = "wing-hit";
constexpr char kScrollId[]         = "input-scroll";
constexpr char kInputId[]          = "message-input";
constexpr char kSendButtonId[]     = "send-button";
constexpr char kChatId[]           = "chat-area";
constexpr char kSpacerClass[]      = "ai-turn-spacer";
constexpr char kAiEphemeralClass[] = "ai-ephemeral";

constexpr float kControlUnits    = 14.22f;
constexpr float kBarBottomUnits  = 7.35f;
constexpr float kChatGapUnits    = 4.17f;
constexpr float kFirstLeft       = 18.63f;
constexpr float kFirstRight      = 12.99f;
constexpr float kMultilineLeft   = 4.17f;
constexpr float kMultilineRight  = 2.45f;
constexpr float kExtraGap        = 1.5f;
constexpr float kGeometryEpsilon = 0.5f;

// Gemini-style incremental loading (complete turns + height brake)
constexpr size_t kMaxTurnsPerBatch            = 10;
constexpr float kInitialBufferScreens         = 3.0f; // 1 visible + ~2 screens above
constexpr float kPrependBufferScreens         = 2.0f; // ~2 screens per upward preload
constexpr float kOlderPreloadThresholdScreens = 1.0f; // trigger 1 screen before top

constexpr int kMaxInputVisibleRows = 8;
constexpr float kKeyboardBreathingGapDp = 10.0f;
constexpr float kAutoExpandDelaySec = 0.30f;
constexpr Uint64 kLongPressDurationMs = 650;

constexpr int kBubbleCollapseLineLimit   = 8;
constexpr Uint64 kDoubleTapMaxIntervalMs = 340;
constexpr float kDoubleTapMaxDistanceDp  = 36.0f;

constexpr float kOverscrollBottomSlopDp     = 6.0f;
constexpr float kOverscrollActivateDragDp   = 18.0f;
constexpr float kOverscrollTriggerDp        = 148.0f;
constexpr float kOverscrollMaxShiftDp       = 64.0f;
constexpr float kOverscrollVerticalRatio    = 1.35f;
constexpr float kOverscrollSpringSnappiness = 20.0f;

constexpr size_t kVelocitySampleCapacity   = 16;
constexpr double kVelocityWindowSec        = 0.115;
constexpr double kFlingStationaryCutoffSec = 0.070;
constexpr float kLightScrollDragDp         = 5.5f;
constexpr float kMinFlingVelocityDp        = 42.0f;
constexpr float kChatMaxFlingVelocityDp    = 18000.0f;
constexpr float kInputMaxFlingVelocityDp   = 11000.0f;
constexpr float kFrictionHighSpeed         = 1.15f;
constexpr float kFrictionLowSpeed          = 1.85f;
constexpr float kFrictionBlendSpeedDp      = 2000.0f;
constexpr float kStopVelocityDp            = 5.0f;
constexpr float kChainBoostFactor          = 0.85f;
constexpr Uint64 kChainWindowMs            = 520;
constexpr float kAutoScrollSnappiness      = 18.0f;

ChatHistorySyncFn     g_history_sync_callback        = nullptr;
ChatNewSessionFn      g_new_session_callback         = nullptr;
ChatHistoryV2SyncFn   g_history_v2_sync_callback     = nullptr;
ChatNewSessionFn      g_history_v2_new_chat_callback = nullptr;
ChatLoadOlderFn       g_history_load_older_callback  = nullptr;
ChatAiSendFn          g_ai_send_callback             = nullptr;
ChatAiResetFn         g_ai_reset_callback            = nullptr;
ChatAiInterceptFn     g_ai_intercept_callback        = nullptr;
ChatAiHistoryLoadedFn g_ai_history_loaded_callback   = nullptr;
uint64_t              g_next_ai_message_id           = 1;

enum class TouchTarget {
    None,
    InputScroll,
    InputGuard,
    ChatArea,
    SendButton,
    StopButton,
    WingHit
};

enum class ScrollAnimMode {
    None,
    Momentum,
    EaseToTarget
};

struct TouchSample {
    Uint64 perf_ticks = 0;
    float y = 0.0f;
};

struct EditBackupItem {
    bool is_ai = false;
    bool is_ephemeral = false;
    Rml::String text;
};

struct OwnedHistoryItem {
    bool is_ai = false;
    Rml::String text;
};

struct InputState {
    Rml::ElementDocument* document = nullptr;

    Rml::Element* bar = nullptr;
    Rml::Element* wing_hit = nullptr;
    Rml::Element* scroll = nullptr;
    Rml::Element* send_button = nullptr;
    Rml::Element* chat = nullptr;

    Rml::ElementFormControlTextArea* input = nullptr;

    Rml::Element* active_ai_element = nullptr;
    uint64_t active_ai_id = 0;

    Rml::Element* anchor_bubble = nullptr;
    bool anchor_stick_active = false;
    Rml::Element* turn_spacer = nullptr;
    float turn_spacer_height = -1.0f;

    // Incremental history pagination window
    size_t loaded_start_index = 0;
    bool older_request_in_flight = false;
    bool older_request_exhausted = false;

    bool word_break_configured = false;
    bool chat_area_configured = false;
    bool first_line_shifted = false;
    bool updating = false;
    bool input_sync_pending = false;
    bool app_in_background = false;
    bool auto_expand_done = false;
    float auto_expand_elapsed = 0.0f;

    int last_line_count = 0;
    int last_max_rows = 1;

    float last_control_height = 0.0f;
    float last_panel_width = 0.0f;
    float last_chat_width = 0.0f;

    float last_scroll_height = -1.0f;
    float last_textarea_height = -1.0f;
    float last_bar_height = -1.0f;

    float last_bar_bottom = -1.0f;
    float last_chat_top = -1.0f;
    float last_chat_bottom = -1.0f;
    float last_chat_height = -1.0f;

    float status_bar_top = 0.0f;
    float display_ime_bottom = 0.0f;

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

    TouchTarget carried_target = TouchTarget::None;
    float carried_velocity = 0.0f;
    Uint64 carried_time_ms = 0;

    bool overscroll_armed = false;
    bool overscroll_active = false;
    float overscroll_start_y = 0.0f;
    float overscroll_pull_px = 0.0f;
    float overscroll_visual_px = 0.0f;
    bool overscroll_rebounding = false;

    Rml::Element* last_tap_bubble = nullptr;
    Uint64 last_tap_ms = 0;
    float last_tap_x = 0.0f;
    float last_tap_y = 0.0f;

    bool long_press_pending = false;
    bool long_press_triggered = false;
    Uint64 long_press_start_ms = 0;
    Rml::Element* long_press_bubble = nullptr;

    bool edit_active = false;
    bool entering_edit = false;
    float edit_saved_scroll_top = 0.0f;
    std::vector<EditBackupItem> edit_backup_items;

    ScrollAnimMode anim_mode = ScrollAnimMode::None;
    TouchTarget anim_target = TouchTarget::None;
    bool anim_goal_is_bottom = false;
    bool anim_goal_is_anchor = false;
    double anim_scroll_pos = 0.0;
    float anim_velocity = 0.0f;
    float anim_goal_scroll = 0.0f;
    Uint64 last_frame_perf = 0;

    Rml::String last_value;
};

InputState& State() {
    static InputState state;
    return state;
}

KeyboardService* GetKeyboardService() {
    auto* kb = api::get<KeyboardService>("keyboard");
    return (kb != nullptr && kb->version == 1) ? kb : nullptr;
}

WingMenuService* GetWingMenuService() {
    auto* menu = api::get<WingMenuService>("wing_menu");
    return (menu != nullptr && menu->version == 1) ? menu : nullptr;
}

void CloseWingMenu() {
    if (WingMenuService* menu = GetWingMenuService(); menu != nullptr && menu->close != nullptr) {
        menu->close();
    }
}

void NotifyAiReset() {
    if (g_ai_reset_callback != nullptr) {
        g_ai_reset_callback();
    }
}

bool IsOverlayActive(const InputState& state) {
    Rml::Context* ctx = api::rml();
    if (ctx == nullptr) {
        return false;
    }
    const int count = ctx->GetNumDocuments();
    for (int i = 0; i < count; ++i) {
        Rml::ElementDocument* doc = ctx->GetDocument(i);
        if (doc != nullptr && doc != state.document && doc->IsVisible()) {
            return true;
        }
    }
    return false;
}

bool IsBarExpanded(const InputState& state) {
    return state.bar != nullptr && state.bar->IsClassSet("expanded");
}

bool IsAiGenerating(const InputState& state) {
    return state.active_ai_id != 0 && state.active_ai_element != nullptr;
}

void SyncGeneratingClass(const InputState& state) {
    if (state.bar != nullptr) {
        const bool generating = IsAiGenerating(state);
        if (state.bar->IsClassSet("generating") != generating) {
            state.bar->SetClass("generating", generating);
        }
    }
}

void ClearCarriedMomentum(InputState& state) {
    state.carried_target = TouchTarget::None;
    state.carried_velocity = 0.0f;
    state.carried_time_ms = 0;
}

void StopScrollAnimation(InputState& state) {
    state.anim_mode = ScrollAnimMode::None;
    state.anim_target = TouchTarget::None;
    state.anim_goal_is_bottom = false;
    state.anim_goal_is_anchor = false;
    state.anim_velocity = 0.0f;
}

void CancelPendingLongPress(InputState& state) {
    state.long_press_pending = false;
    state.long_press_start_ms = 0;
    state.long_press_bubble = nullptr;
}

void ResetLastBubbleTap(InputState& state) {
    state.last_tap_bubble = nullptr;
    state.last_tap_ms = 0;
    state.last_tap_x = 0.0f;
    state.last_tap_y = 0.0f;
}

void ResetTouchScroll(InputState& state) {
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

void PushVelocitySample(InputState& state, Uint64 perf_ticks, float y) {
    if (state.velocity_sample_count > 0 &&
        perf_ticks <= state.velocity_samples[state.velocity_sample_count - 1].perf_ticks) {
        state.velocity_samples[state.velocity_sample_count - 1].y = y;
        return;
    }

    if (state.velocity_sample_count < kVelocitySampleCapacity) {
        state.velocity_samples[state.velocity_sample_count++] = TouchSample{perf_ticks, y};
        return;
    }

    for (size_t i = 1; i < kVelocitySampleCapacity; ++i) {
        state.velocity_samples[i - 1] = state.velocity_samples[i];
    }
    state.velocity_samples[kVelocitySampleCapacity - 1] = TouchSample{perf_ticks, y};
}

bool IsInsideElement(Rml::Element* element, const char* target_id) {
    while (element != nullptr) {
        if (element->GetId() == target_id) {
            return true;
        }
        element = element->GetParentNode();
    }
    return false;
}

bool IsInsideInput(Rml::Element* element) {
    return IsInsideElement(element, kInputId) || IsInsideElement(element, kScrollId);
}

bool HasDataActionAtPoint(Rml::Element* root, float x, float y, bool ancestor_has_action = false) {
    if (!root || !root->IsVisible()) {
        return false;
    }

    const bool has_action = ancestor_has_action || root->HasAttribute("data-action");
    const Rml::Vector2f point{x, y};

    if (has_action && root->IsPointWithinElement(point)) {
        return true;
    }

    const int child_count = root->GetNumChildren(false);
    for (int i = 0; i < child_count; ++i) {
        if (HasDataActionAtPoint(root->GetChild(i), x, y, has_action)) {
            return true;
        }
    }
    return false;
}

void ClearTextSelection(InputState& state) {
    if (!state.input) {
        return;
    }
    int sel_start = 0;
    int sel_end = 0;
    state.input->GetSelection(&sel_start, &sel_end, nullptr);
    if (sel_start != sel_end) {
        state.input->SetSelectionRange(sel_end, sel_end);
    }
}

void DismissKeyboard(InputState& state) {
    if (KeyboardService* kb = GetKeyboardService(); kb != nullptr && kb->dismiss != nullptr) {
        kb->dismiss();
        return;
    }
    if (state.input != nullptr) {
        state.input->Blur();
    }
}

void InvalidateViewportLayoutCache(InputState& state) {
    state.last_bar_bottom  = -1.0f;
    state.last_chat_top    = -1.0f;
    state.last_chat_bottom = -1.0f;
    state.last_chat_height = -1.0f;
}

// -----------------------------------------------------------------------------
// Forward Declarations
// -----------------------------------------------------------------------------

void ConfigureChatArea(InputState& state);
void SyncViewportAndChatLayout(InputState& state, bool from_ime_step = false);
void SyncInsetsFromKeyboard(InputState& state);
void StartSmoothScrollToBottom(InputState& state);
void StartSmoothScrollToPosition(InputState& state, float goal_scroll);
void StartSmoothScrollToAnchor(InputState& state);
void RemoveTurnSpacer(InputState& state);
void SyncTurnSpacer(InputState& state);
float ComputeAnchorScrollTop(const InputState& state);
void MaybeRequestOlderMessages(InputState& state);
int CountWrappedLines(Rml::ElementText* text_element, float available_width, float cursor_width);
void UpdateInput(InputState& state);
void SendCurrentMessage(InputState& state);
void HandleWingTap(InputState& state);
void BeginEditMessage(InputState& state, Rml::Element* target_bubble);
void ResetOverscrollImmediate(InputState& state);
void RelayoutAllChatBubbles(InputState& state);
void HideNativeScrollbars(Rml::Element* container);
Rml::Element* InsertChatBubble(InputState& state, const Rml::String& message, Rml::Element* before);
Rml::Element* InsertAiResponseBlock(InputState& state, const Rml::String& message, Rml::Element* before);
Rml::Element* AppendChatBubble(InputState& state, const Rml::String& message);
Rml::Element* AppendAiResponseBlock(InputState& state, const Rml::String& message);
float GetMaxChatScroll(const InputState& state);

// -----------------------------------------------------------------------------
// Document Discovery & Element Binding (Zero Hardcoded Filenames)
// -----------------------------------------------------------------------------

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

        Rml::Element* bar         = doc->GetElementById(kBarId);
        Rml::Element* wing_hit    = doc->GetElementById(kWingHitId);
        Rml::Element* scroll      = doc->GetElementById(kScrollId);
        Rml::Element* send_button = doc->GetElementById(kSendButtonId);
        Rml::Element* chat        = doc->GetElementById(kChatId);
        Rml::Element* input       = doc->GetElementById(kInputId);

        if (!bar || !wing_hit || !scroll || !send_button || !chat ||
            !input || input->GetTagName() != "textarea") {
            continue;
        }

        InputState& state = State();
        state = InputState{};
        state.document    = doc;
        state.bar         = bar;
        state.wing_hit    = wing_hit;
        state.scroll      = scroll;
        state.send_button = send_button;
        state.chat        = chat;
        state.input       = static_cast<Rml::ElementFormControlTextArea*>(input);

        ConfigureChatArea(state);
        SyncGeneratingClass(state);
        SyncInsetsFromKeyboard(state);
        SyncViewportAndChatLayout(state, false);
        return true;
    }
    return false;
}

// -----------------------------------------------------------------------------
// Internal Text Element & Bubble Content Helpers
// -----------------------------------------------------------------------------

Rml::ElementText* GetTextElement(Rml::Element* element) {
    if (!element || element->GetNumChildren(true) < 1) {
        return nullptr;
    }
    Rml::Element* child = element->GetChild(0);
    if (!child || child->GetTagName() != "#text") {
        return nullptr;
    }
    return static_cast<Rml::ElementText*>(child);
}

Rml::Element* GetBubbleContentElement(Rml::Element* bubble) {
    if (!bubble) {
        return nullptr;
    }
    const int child_count = bubble->GetNumChildren(false);
    for (int i = 0; i < child_count; ++i) {
        Rml::Element* child = bubble->GetChild(i);
        if (child && child->IsClassSet("chat-message-content")) {
            return child;
        }
    }
    return bubble;
}

Rml::String GetDirectText(Rml::Element* element) {
    if (!element) {
        return {};
    }
    Rml::String result;
    const int child_count = element->GetNumChildren(true);
    for (int i = 0; i < child_count; ++i) {
        Rml::Element* child = element->GetChild(i);
        if (child && child->GetTagName() == "#text") {
            result += static_cast<Rml::ElementText*>(child)->GetText();
        }
    }
    return result;
}

Rml::String GetBubbleText(Rml::Element* bubble) {
    return GetDirectText(GetBubbleContentElement(bubble));
}

Rml::Element* FindChatBubbleAncestor(Rml::Element* element) {
    while (element != nullptr) {
        if (element->IsClassSet("chat-message")) {
            return element;
        }
        element = element->GetParentNode();
    }
    return nullptr;
}

Rml::Element* FindFirstChatElement(const InputState& state) {
    if (!state.chat) {
        return nullptr;
    }
    const int child_count = state.chat->GetNumChildren(false);
    for (int i = 0; i < child_count; ++i) {
        Rml::Element* child = state.chat->GetChild(i);
        if (child &&
            (child->IsClassSet("chat-message") ||
             child->IsClassSet("ai-message") ||
             child == state.turn_spacer)) {
            return child;
        }
    }
    return nullptr;
}

bool HasChatMessages(const InputState& state) {
    if (!state.chat) {
        return false;
    }
    const int child_count = state.chat->GetNumChildren(false);
    for (int i = 0; i < child_count; ++i) {
        Rml::Element* child = state.chat->GetChild(i);
        if (child && (child->IsClassSet("chat-message") || child->IsClassSet("ai-message"))) {
            return true;
        }
    }
    return false;
}

void RemoveTurnSpacer(InputState& state) {
    if (state.turn_spacer != nullptr) {
        Rml::Element* spacer = state.turn_spacer;
        state.turn_spacer = nullptr;
        state.turn_spacer_height = -1.0f;
        if (state.chat != nullptr && spacer->GetParentNode() == state.chat) {
            state.chat->RemoveChild(spacer);
        }
    } else {
        state.turn_spacer_height = -1.0f;
    }
}

void ClearAllChatBubbles(InputState& state) {
    state.active_ai_element = nullptr;
    state.active_ai_id = 0;
    SyncGeneratingClass(state);
    state.anchor_bubble = nullptr;
    state.anchor_stick_active = false;
    state.turn_spacer = nullptr;
    state.turn_spacer_height = -1.0f;
    state.loaded_start_index = 0;
    state.older_request_in_flight = false;
    state.older_request_exhausted = false;

    if (!state.chat) {
        return;
    }
    std::vector<Rml::Element*> to_remove;
    const int child_count = state.chat->GetNumChildren(false);
    to_remove.reserve(static_cast<size_t>(std::max(child_count, 0)));

    for (int i = 0; i < child_count; ++i) {
        Rml::Element* child = state.chat->GetChild(i);
        if (child &&
            (child->IsClassSet("chat-message") ||
             child->IsClassSet("ai-message") ||
             child->IsClassSet(kSpacerClass))) {
            to_remove.push_back(child);
        }
    }
    for (Rml::Element* child : to_remove) {
        state.chat->RemoveChild(child);
    }
}

std::vector<OwnedHistoryItem> CollectPersistentHistory(const InputState& state) {
    std::vector<OwnedHistoryItem> out;
    if (!state.chat) {
        return out;
    }

    const int child_count = state.chat->GetNumChildren(false);
    out.reserve(static_cast<size_t>(std::max(child_count, 0)));

    for (int i = 0; i < child_count; ++i) {
        Rml::Element* child = state.chat->GetChild(i);
        if (!child || child == state.turn_spacer || child == state.active_ai_element) {
            continue;
        }
        if (child->IsClassSet("chat-message")) {
            Rml::String text = GetBubbleText(child);
            if (!text.empty()) {
                out.push_back(OwnedHistoryItem{false, std::move(text)});
            }
        } else if (child->IsClassSet("ai-message") && !child->IsClassSet(kAiEphemeralClass)) {
            Rml::String text = GetDirectText(child);
            if (!text.empty()) {
                out.push_back(OwnedHistoryItem{true, std::move(text)});
            }
        }
    }
    return out;
}

void NotifyHistoryChanged(const InputState& state) {
    if ((!g_history_v2_sync_callback && !g_history_sync_callback) || !state.chat) {
        return;
    }

    const std::vector<OwnedHistoryItem> owned = CollectPersistentHistory(state);

    if (g_history_v2_sync_callback != nullptr) {
        std::vector<ChatMessageItem> items;
        items.reserve(owned.size());
        for (const OwnedHistoryItem& entry : owned) {
            items.push_back(ChatMessageItem{entry.is_ai, entry.text.c_str()});
        }
        g_history_v2_sync_callback(
            items.empty() ? nullptr : items.data(),
            items.size(),
            state.loaded_start_index);
    }

    if (g_history_sync_callback != nullptr) {
        std::vector<const char*> ptrs;
        ptrs.reserve(owned.size());
        for (const OwnedHistoryItem& entry : owned) {
            if (!entry.is_ai) {
                ptrs.push_back(entry.text.c_str());
            }
        }
        g_history_sync_callback(ptrs.empty() ? nullptr : ptrs.data(), ptrs.size());
    }
}

void NotifyAiHistoryLoadedFromDom(const InputState& state) {
    if (g_ai_history_loaded_callback == nullptr || !state.chat) {
        return;
    }

    const std::vector<OwnedHistoryItem> owned = CollectPersistentHistory(state);
    std::vector<ChatMessageItem> items;
    items.reserve(owned.size());
    for (const OwnedHistoryItem& entry : owned) {
        items.push_back(ChatMessageItem{entry.is_ai, entry.text.c_str()});
    }
    const size_t total = state.loaded_start_index + items.size();
    g_ai_history_loaded_callback(
        items.empty() ? nullptr : items.data(),
        items.size(),
        state.loaded_start_index,
        total);
}

// -----------------------------------------------------------------------------
// Chat Area & Multiline Configuration
// -----------------------------------------------------------------------------

void HideNativeScrollbars(Rml::Element* container) {
    if (!container) {
        return;
    }
    const int total_children = container->GetNumChildren(true);
    for (int i = 0; i < total_children; ++i) {
        Rml::Element* child = container->GetChild(i);
        if (!child) {
            continue;
        }
        const Rml::String& tag = child->GetTagName();
        if (tag == "scrollbarvertical") {
            child->SetProperty("width", "0px");
            child->SetProperty("visibility", "hidden");
        } else if (tag == "scrollbarhorizontal") {
            child->SetProperty("height", "0px");
            child->SetProperty("visibility", "hidden");
        }
    }
}

void ConfigureChatArea(InputState& state) {
    if (!state.chat) {
        return;
    }
    if (!state.chat_area_configured) {
        state.chat->SetProperty("width", "88%");
        state.chat->SetProperty("overflow-x", "hidden");
        state.chat_area_configured = true;
    }
    HideNativeScrollbars(state.chat);
}

void ConfigureMultilineWordBreak(InputState& state) {
    if (state.word_break_configured || !state.input) {
        return;
    }
    if (!state.input->SetProperty("word-break", "break-word")) {
        Rml::Log::Message(Rml::Log::LT_WARNING,
                          "ObsidianWingChat: Failed to configure word-break: break-word.");
        return;
    }
    state.word_break_configured = true;
}

// -----------------------------------------------------------------------------
// Text & Unit Helpers
// -----------------------------------------------------------------------------

bool HasVisibleText(const Rml::String& value) {
    return std::any_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isspace(ch) == 0;
    });
}

Rml::String TrimMessage(const Rml::String& value) {
    size_t start = 0;
    while (start < value.size() &&
           std::isspace(static_cast<unsigned char>(value[start])) != 0) {
        ++start;
    }
    size_t end = value.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
        --end;
    }
    return value.substr(start, end - start);
}

bool IsAppendOnly(const Rml::String& previous, const Rml::String& current) {
    return current.size() >= previous.size() &&
           std::equal(previous.begin(), previous.end(), current.begin());
}

void SetClass(Rml::Element* element, const char* class_name, bool enabled) {
    if (element != nullptr && element->IsClassSet(class_name) != enabled) {
        element->SetClass(class_name, enabled);
    }
}

Rml::String Pixels(float value) {
    return std::to_string(std::max(value, 0.0f)) + "px";
}

float GetDpRatio(const InputState& state) {
    if (state.document) {
        if (Rml::Context* context = state.document->GetContext()) {
            return std::max(context->GetDensityIndependentPixelRatio(), 1.0f);
        }
    }
    return std::max(api::dpi(), 1.0f);
}

// -----------------------------------------------------------------------------
// Turn Anchor & Temporary Spacer (Question Pins at Top While AI Streams)
// -----------------------------------------------------------------------------

float GetChatContentHeight(const InputState& state) {
    if (!state.chat) {
        return 0.0f;
    }
    const float content_h = state.chat->GetBox().GetSize(Rml::BoxArea::Content).y;
    if (content_h > kGeometryEpsilon) {
        return content_h;
    }
    return std::max(0.0f, state.chat->GetClientHeight());
}

float GetEffectiveViewportHeight(const InputState& state) {
    const float chat_h = GetChatContentHeight(state);
    if (chat_h > kGeometryEpsilon) {
        return chat_h;
    }
    if (state.document) {
        if (Rml::Context* ctx = state.document->GetContext()) {
            return static_cast<float>(ctx->GetDimensions().y) * 0.75f;
        }
    }
    return 0.0f;
}

float ComputeAnchorScrollTop(const InputState& state) {
    if (!state.chat || !state.anchor_bubble ||
        state.anchor_bubble->GetParentNode() != state.chat) {
        return 0.0f;
    }
    const float chat_content_top = state.chat->GetAbsoluteOffset(Rml::BoxArea::Content).y;
    const float bubble_top       = state.anchor_bubble->GetAbsoluteOffset(Rml::BoxArea::Border).y;
    const float current_scroll   = state.chat->GetScrollTop();
    return std::max(0.0f, current_scroll + (bubble_top - chat_content_top));
}

void SyncTurnSpacer(InputState& state) {
    if (!state.document || !state.chat || !state.anchor_bubble) {
        RemoveTurnSpacer(state);
        return;
    }
    if (state.anchor_bubble->GetParentNode() != state.chat) {
        state.anchor_bubble = nullptr;
        state.anchor_stick_active = false;
        RemoveTurnSpacer(state);
        return;
    }

    const float chat_content_h = GetChatContentHeight(state);
    if (chat_content_h <= kGeometryEpsilon) {
        return;
    }

    const float anchor_y = state.anchor_bubble->GetAbsoluteOffset(Rml::BoxArea::Border).y;
    float last_bottom =
        anchor_y +
        state.anchor_bubble->GetBox().GetSize(Rml::BoxArea::Border).y +
        state.anchor_bubble->GetBox().GetEdge(Rml::BoxArea::Margin, Rml::BoxEdge::Bottom);

    const int child_count = state.chat->GetNumChildren(false);
    for (int i = child_count - 1; i >= 0; --i) {
        Rml::Element* child = state.chat->GetChild(i);
        if (!child || child == state.turn_spacer) {
            continue;
        }
        last_bottom =
            child->GetAbsoluteOffset(Rml::BoxArea::Border).y +
            child->GetBox().GetSize(Rml::BoxArea::Border).y +
            child->GetBox().GetEdge(Rml::BoxArea::Margin, Rml::BoxEdge::Bottom);
        break;
    }

    const float below_anchor_h = std::max(0.0f, last_bottom - anchor_y);
    const float needed_spacer  = std::max(0.0f, std::ceil(chat_content_h - below_anchor_h));

    if (needed_spacer <= kGeometryEpsilon) {
        if (state.turn_spacer != nullptr) {
            RemoveTurnSpacer(state);
            state.document->UpdateDocument();
            HideNativeScrollbars(state.chat);
        }
        return;
    }

    bool changed = false;
    if (state.turn_spacer == nullptr) {
        Rml::ElementPtr spacer = state.document->CreateElement("div");
        if (!spacer) {
            return;
        }
        spacer->SetClass(kSpacerClass, true);
        spacer->SetProperty("display", "block");
        spacer->SetProperty("flex-shrink", "0");
        spacer->SetProperty("width", "100%");
        spacer->SetProperty("margin", "0px");
        spacer->SetProperty("padding", "0px");
        spacer->SetProperty("border", "0px");
        spacer->SetProperty("background-color", "transparent");
        spacer->SetProperty("pointer-events", "none");
        spacer->SetProperty("height", Pixels(needed_spacer));
        state.turn_spacer = state.chat->AppendChild(std::move(spacer));
        state.turn_spacer_height = needed_spacer;
        changed = (state.turn_spacer != nullptr);
    } else if (std::fabs(needed_spacer - state.turn_spacer_height) > kGeometryEpsilon) {
        state.turn_spacer->SetProperty("height", Pixels(needed_spacer));
        state.turn_spacer_height = needed_spacer;
        changed = true;
    }

    if (changed) {
        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);
    }
}

// -----------------------------------------------------------------------------
// Bottom-Edge Overscroll Navigation (New Chat)
// -----------------------------------------------------------------------------

void ApplyOverscrollVisual(InputState& state, float visual_px, bool ready_to_trigger) {
    if (!state.chat) {
        return;
    }
    if (visual_px <= kGeometryEpsilon) {
        state.chat->RemoveProperty("transform");
        state.chat->RemoveProperty("opacity");
        state.overscroll_visual_px = 0.0f;
        return;
    }

    const float max_shift = std::max(1.0f, kOverscrollMaxShiftDp * GetDpRatio(state));
    const float progress = std::clamp(visual_px / max_shift, 0.0f, 1.0f);
    const float opacity = ready_to_trigger
        ? 0.60f
        : std::clamp(1.0f - progress * 0.22f, 0.78f, 1.0f);

    state.chat->SetProperty("transform", "translateY(-" + Pixels(visual_px) + ")");
    state.chat->SetProperty("opacity", std::to_string(opacity));
    state.overscroll_visual_px = visual_px;
}

void ResetOverscrollImmediate(InputState& state) {
    state.overscroll_armed = false;
    state.overscroll_active = false;
    state.overscroll_start_y = 0.0f;
    state.overscroll_pull_px = 0.0f;
    state.overscroll_rebounding = false;

    if (state.chat && state.overscroll_visual_px > 0.0f) {
        state.chat->RemoveProperty("transform");
        state.chat->RemoveProperty("opacity");
    }
    state.overscroll_visual_px = 0.0f;
}

void StartOverscrollRebound(InputState& state) {
    if (state.overscroll_visual_px <= kGeometryEpsilon) {
        ResetOverscrollImmediate(state);
        return;
    }
    state.overscroll_rebounding = true;
}

void StartNewChatSession(InputState& state) {
    if (!state.document || !state.chat) {
        return;
    }

    CloseWingMenu();
    ResetOverscrollImmediate(state);
    StopScrollAnimation(state);
    ClearCarriedMomentum(state);
    ResetLastBubbleTap(state);
    CancelPendingLongPress(state);

    if (state.edit_active) {
        state.edit_active = false;
        state.edit_backup_items.clear();
    }

    ClearAllChatBubbles(state);
    NotifyAiReset();
    state.chat->SetScrollTop(0.0f);

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    if (g_history_v2_new_chat_callback != nullptr) {
        g_history_v2_new_chat_callback();
    }
    if (g_new_session_callback != nullptr) {
        g_new_session_callback();
    }
}

// -----------------------------------------------------------------------------
// Viewport-Anchored Layout (#chat-area + #input-bar)
// -----------------------------------------------------------------------------

void SyncViewportAndChatLayout(InputState& state, bool from_ime_step) {
    if (!state.document || !state.bar || !state.wing_hit || !state.chat) {
        return;
    }

    Rml::Context* context = state.document->GetContext();
    if (!context) {
        return;
    }

    const float viewport_height = static_cast<float>(context->GetDimensions().y);
    if (viewport_height <= kGeometryEpsilon) {
        return;
    }

    const float control_height = state.wing_hit->GetOffsetHeight();
    if (control_height <= kGeometryEpsilon) {
        return;
    }

    const float dp_ratio = GetDpRatio(state);
    const float resting_bar_bottom = control_height * (kBarBottomUnits / kControlUnits);
    const float bar_to_chat_gap = control_height * (kChatGapUnits / kControlUnits);

    const bool ime_active = state.display_ime_bottom > kGeometryEpsilon;
    const float bar_bottom = ime_active
        ? std::max(resting_bar_bottom, state.display_ime_bottom + kKeyboardBreathingGapDp * dp_ratio)
        : resting_bar_bottom;

    const float bar_height =
        (state.first_line_shifted && state.last_bar_height > kGeometryEpsilon)
            ? state.last_bar_height
            : control_height;

    const float top_margin = control_height * (2.0f / kControlUnits);
    const float chat_top = state.status_bar_top > kGeometryEpsilon
        ? state.status_bar_top + top_margin
        : control_height * (11.0f / kControlUnits);

    const float chat_bottom = bar_bottom + bar_height + bar_to_chat_gap;
    const float chat_height = std::max(1.0f, viewport_height - chat_top - chat_bottom);

    const bool bar_bottom_changed = std::fabs(bar_bottom - state.last_bar_bottom) > kGeometryEpsilon;
    if (bar_bottom_changed) {
        if (ime_active) {
            state.bar->SetProperty("bottom", Pixels(bar_bottom));
        } else {
            state.bar->RemoveProperty("bottom");
        }
        state.last_bar_bottom = bar_bottom;
    }

    const bool top_changed    = std::fabs(chat_top - state.last_chat_top) > kGeometryEpsilon;
    const bool bottom_changed = std::fabs(chat_bottom - state.last_chat_bottom) > kGeometryEpsilon;
    const bool height_changed = std::fabs(chat_height - state.last_chat_height) > kGeometryEpsilon;

    if (!bar_bottom_changed && !top_changed && !bottom_changed && !height_changed) {
        return;
    }

    const float prev_max_scroll = GetMaxChatScroll(state);
    const float prev_scroll_top = state.chat->GetScrollTop();
    const float bottom_pin_slop = 28.0f * dp_ratio;

    const bool user_touching_chat =
        state.touch_active && state.touch_target == TouchTarget::ChatArea;

    const bool ease_to_bottom =
        state.anim_mode == ScrollAnimMode::EaseToTarget &&
        state.anim_target == TouchTarget::ChatArea &&
        state.anim_goal_is_bottom;

    const bool ease_to_anchor =
        state.anchor_bubble != nullptr &&
        state.anchor_stick_active &&
        state.anim_mode == ScrollAnimMode::EaseToTarget &&
        state.anim_target == TouchTarget::ChatArea &&
        state.anim_goal_is_anchor;

    const bool was_at_bottom =
        !user_touching_chat &&
        (ease_to_bottom ||
         prev_max_scroll <= kGeometryEpsilon ||
         (prev_max_scroll - prev_scroll_top) <= bottom_pin_slop);

    if (top_changed) {
        state.chat->SetProperty("top", Pixels(chat_top));
        state.last_chat_top = chat_top;
    }
    if (bottom_changed) {
        state.chat->SetProperty("bottom", Pixels(chat_bottom));
        state.last_chat_bottom = chat_bottom;
    }
    if (height_changed) {
        state.chat->SetProperty("height", Pixels(chat_height));
        state.last_chat_height = chat_height;
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    if (state.anchor_bubble != nullptr) {
        SyncTurnSpacer(state);
    }

    const float new_max_scroll = GetMaxChatScroll(state);

    if (ease_to_anchor) {
        state.anim_goal_scroll = std::clamp(ComputeAnchorScrollTop(state), 0.0f, new_max_scroll);
        if (state.chat->GetScrollTop() > new_max_scroll + kGeometryEpsilon) {
            state.chat->SetScrollTop(new_max_scroll);
            state.anim_scroll_pos = new_max_scroll;
        }
    } else if (state.anchor_bubble != nullptr &&
               state.anchor_stick_active &&
               !user_touching_chat &&
               state.anim_mode == ScrollAnimMode::None) {
        const float anchor_scroll = std::clamp(ComputeAnchorScrollTop(state), 0.0f, new_max_scroll);
        state.chat->SetScrollTop(anchor_scroll);
        if (state.anim_target == TouchTarget::ChatArea) {
            state.anim_scroll_pos = anchor_scroll;
        }
    } else if (was_at_bottom) {
        if (ease_to_bottom) {
            state.anim_goal_scroll = new_max_scroll;
            if (state.chat->GetScrollTop() > new_max_scroll + kGeometryEpsilon) {
                state.chat->SetScrollTop(new_max_scroll);
                state.anim_scroll_pos = new_max_scroll;
            }
        } else if (new_max_scroll > prev_max_scroll + kGeometryEpsilon) {
            if (from_ime_step) {
                state.chat->SetScrollTop(new_max_scroll);
                if (state.anim_target == TouchTarget::ChatArea) {
                    state.anim_scroll_pos = new_max_scroll;
                }
            } else {
                StartSmoothScrollToBottom(state);
            }
        } else {
            state.chat->SetScrollTop(new_max_scroll);
            if (state.anim_target == TouchTarget::ChatArea) {
                state.anim_scroll_pos = new_max_scroll;
            }
        }
    } else if (state.chat->GetScrollTop() > new_max_scroll + kGeometryEpsilon) {
        state.chat->SetScrollTop(new_max_scroll);
        if (state.anim_target == TouchTarget::ChatArea) {
            state.anim_scroll_pos = new_max_scroll;
        }
    }
}

void SyncInsetsFromKeyboard(InputState& state) {
    KeyboardService* kb = GetKeyboardService();
    if (kb == nullptr) {
        return;
    }

    const bool scroll_busy =
        (state.touch_active && (state.is_scrolling || state.overscroll_active)) ||
        state.anim_mode == ScrollAnimMode::Momentum;

    kb->pause_insets_poll = scroll_busy;

    if (kb->top_inset > kGeometryEpsilon) {
        state.status_bar_top = kb->top_inset;
    }

    const float effective_ime = IsOverlayActive(state)
        ? 0.0f
        : std::max(0.0f, kb->ime_bottom);

    const bool ime_moved =
        std::fabs(effective_ime - state.display_ime_bottom) > kGeometryEpsilon;

    if (ime_moved) {
        state.display_ime_bottom = effective_ime;
    }

    if (ime_moved ||
        state.last_bar_bottom < 0.0f ||
        state.last_chat_top < 0.0f ||
        (state.status_bar_top > kGeometryEpsilon && !scroll_busy)) {
        SyncViewportAndChatLayout(state, ime_moved);
    }
}

// -----------------------------------------------------------------------------
// Horizontal Chat Bubble Sizing & 8-Line Auto-Collapse
// -----------------------------------------------------------------------------

float GetChatContentWidth(const InputState& state) {
    if (!state.chat) {
        return 0.0f;
    }

    const float content_width = state.chat->GetBox().GetSize(Rml::BoxArea::Content).x;
    const float client_width  = state.chat->GetClientWidth();

    float width = 0.0f;
    if (content_width > kGeometryEpsilon && client_width > kGeometryEpsilon) {
        width = std::min(content_width, client_width);
    } else if (content_width > kGeometryEpsilon) {
        width = content_width;
    } else if (client_width > kGeometryEpsilon) {
        width = client_width;
    } else if (state.document) {
        if (Rml::Context* context = state.document->GetContext()) {
            width = static_cast<float>(context->GetDimensions().x) * 0.88f;
        }
    }
    return std::max(width, 0.0f);
}

void LayoutChatBubble(Rml::Element* bubble, float chat_content_width) {
    if (!bubble || chat_content_width <= kGeometryEpsilon) {
        return;
    }

    Rml::Element* content_el  = GetBubbleContentElement(bubble);
    Rml::ElementText* text_el = GetTextElement(content_el);
    if (!content_el || !text_el) {
        return;
    }

    const Rml::String& text = text_el->GetText();
    float widest_line = 0.0f;
    size_t line_start = 0;

    while (line_start <= text.size()) {
        const size_t newline_pos = text.find('\n', line_start);
        const size_t line_end = newline_pos == Rml::String::npos ? text.size() : newline_pos;

        if (line_end > line_start) {
            const Rml::StringView segment(text, line_start, line_end - line_start);
            const float seg_width = static_cast<float>(
                Rml::ElementUtilities::GetStringWidth(text_el, segment));
            if (seg_width > widest_line) {
                widest_line = seg_width;
            }
        }
        if (newline_pos == Rml::String::npos) {
            break;
        }
        line_start = newline_pos + 1;
    }

    const float dp_ratio = std::max(
        Rml::ElementUtilities::GetDensityIndependentPixelRatio(text_el), 1.0f);

    const Rml::Box& box = bubble->GetBox();
    const float horizontal_frame =
        box.GetFrameSize(Rml::BoxArea::Padding).x +
        box.GetFrameSize(Rml::BoxArea::Border).x;

    const float max_outer_width   = chat_content_width * 0.88f;
    const float max_content_width = std::max(1.0f, max_outer_width - horizontal_frame);

    const float line_height = std::max(
        content_el->GetLineHeight(),
        std::max(bubble->GetLineHeight(), 1.0f));
    const float min_content_width = std::min(max_content_width, line_height * 0.7f);

    const float safety_px = std::ceil(dp_ratio * 3.0f);
    const float target_content_width = std::ceil(std::clamp(
        widest_line + safety_px, min_content_width, max_content_width));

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

bool ApplyBubbleCollapseVisual(Rml::Element* bubble) {
    if (!bubble) {
        return false;
    }
    Rml::Element* content_el = GetBubbleContentElement(bubble);
    if (!content_el) {
        return false;
    }

    const bool collapsible = bubble->IsClassSet("collapsible");
    const bool expanded    = bubble->IsClassSet("expanded-bubble");

    if (collapsible && !expanded) {
        const float line_height = std::max(content_el->GetLineHeight(), bubble->GetLineHeight());
        if (line_height > kGeometryEpsilon) {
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

bool SyncBubbleCollapse(Rml::Element* bubble) {
    if (!bubble) {
        return false;
    }
    Rml::Element* content_el  = GetBubbleContentElement(bubble);
    Rml::ElementText* text_el = GetTextElement(content_el);
    if (!content_el || !text_el) {
        return false;
    }

    const float line_height = std::max(content_el->GetLineHeight(), bubble->GetLineHeight());
    if (line_height <= kGeometryEpsilon) {
        return false;
    }

    const float natural_height = std::max(
        content_el->GetBox().GetSize(Rml::BoxArea::Content).y,
        content_el->GetScrollHeight());

    const float content_width = content_el->GetBox().GetSize(Rml::BoxArea::Content).x;
    const int counted_lines = content_width > kGeometryEpsilon
        ? CountWrappedLines(text_el, content_width, 0.0f)
        : 1;

    const bool exceeds_limit =
        (natural_height > (static_cast<float>(kBubbleCollapseLineLimit) + 0.35f) * line_height) ||
        (counted_lines > kBubbleCollapseLineLimit);

    bubble->SetClass("collapsible", exceeds_limit);
    if (!exceeds_limit) {
        bubble->SetClass("expanded-bubble", false);
    }
    return ApplyBubbleCollapseVisual(bubble);
}

void ToggleBubbleExpanded(InputState& state, Rml::Element* bubble) {
    if (!state.document || !state.chat || !bubble || !bubble->IsClassSet("collapsible")) {
        return;
    }

    const bool expand = !bubble->IsClassSet("expanded-bubble");
    bubble->SetClass("expanded-bubble", expand);
    ApplyBubbleCollapseVisual(bubble);

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    if (state.anchor_bubble != nullptr) {
        SyncTurnSpacer(state);
    }

    const float max_scroll     = GetMaxChatScroll(state);
    const float current_scroll = state.chat->GetScrollTop();

    if (current_scroll > max_scroll + kGeometryEpsilon) {
        StopScrollAnimation(state);
        state.chat->SetScrollTop(max_scroll);
        return;
    }

    if (expand && max_scroll > kGeometryEpsilon) {
        const float chat_top        = state.chat->GetAbsoluteOffset(Rml::BoxArea::Content).y;
        const float chat_vis_height = state.chat->GetClientHeight();
        const float chat_bottom     = chat_top + chat_vis_height;

        const float bubble_top    = bubble->GetAbsoluteOffset(Rml::BoxArea::Border).y;
        const float bubble_height = bubble->GetBox().GetSize(Rml::BoxArea::Border).y;
        const float bubble_bottom = bubble_top + bubble_height;

        if (bubble_bottom > chat_bottom + kGeometryEpsilon) {
            const float overflow_below = bubble_bottom - chat_bottom;
            const float room_above     = std::max(0.0f, bubble_top - chat_top);
            const float scroll_delta   = std::min(overflow_below, room_above);
            if (scroll_delta > kGeometryEpsilon) {
                StartSmoothScrollToPosition(state, current_scroll + scroll_delta);
            }
        }
    }
}

void RelayoutAllChatBubbles(InputState& state) {
    if (!state.chat || !state.document) {
        return;
    }
    ConfigureChatArea(state);

    const float chat_width = GetChatContentWidth(state);
    if (chat_width <= kGeometryEpsilon) {
        return;
    }

    const int child_count = state.chat->GetNumChildren(false);
    for (int i = 0; i < child_count; ++i) {
        Rml::Element* child = state.chat->GetChild(i);
        if (child && child->IsClassSet("chat-message")) {
            LayoutChatBubble(child, chat_width);
        }
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    bool any_collapsed = false;
    for (int i = 0; i < child_count; ++i) {
        Rml::Element* child = state.chat->GetChild(i);
        if (child && child->IsClassSet("chat-message")) {
            if (SyncBubbleCollapse(child)) {
                any_collapsed = true;
            }
        }
    }

    if (any_collapsed) {
        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);
    }

    if (state.anchor_bubble != nullptr) {
        SyncTurnSpacer(state);
    }
    state.last_chat_width = chat_width;
}

Rml::Element* InsertChatNode(InputState& state, Rml::ElementPtr node, Rml::Element* before) {
    if (!state.chat || !node) {
        return nullptr;
    }
    if (before != nullptr && before->GetParentNode() == state.chat) {
        return state.chat->InsertBefore(std::move(node), before);
    }
    if (state.turn_spacer != nullptr && state.turn_spacer->GetParentNode() == state.chat) {
        return state.chat->InsertBefore(std::move(node), state.turn_spacer);
    }
    return state.chat->AppendChild(std::move(node));
}

Rml::Element* InsertChatBubble(InputState& state, const Rml::String& message, Rml::Element* before) {
    if (!state.document || !state.chat) {
        return nullptr;
    }

    Rml::ElementPtr bubble = state.document->CreateElement("div");
    if (!bubble) {
        return nullptr;
    }

    bubble->SetClass("chat-message", true);
    bubble->SetProperty("word-break", "break-word");

    Rml::ElementPtr content = state.document->CreateElement("div");
    if (content) {
        content->SetClass("chat-message-content", true);
        content->SetProperty("display", "block");
        content->SetProperty("width", "100%");
        content->SetProperty("margin", "0px");
        content->SetProperty("padding", "0px");
        content->SetProperty("word-break", "break-word");

        if (Rml::ElementPtr text_node = state.document->CreateTextNode(message)) {
            content->AppendChild(std::move(text_node));
        }
        bubble->AppendChild(std::move(content));
    } else if (Rml::ElementPtr text_node = state.document->CreateTextNode(message)) {
        bubble->AppendChild(std::move(text_node));
    }

    return InsertChatNode(state, std::move(bubble), before);
}

Rml::Element* InsertAiResponseBlock(InputState& state, const Rml::String& message, Rml::Element* before) {
    if (!state.document || !state.chat) {
        return nullptr;
    }

    Rml::ElementPtr block = state.document->CreateElement("div");
    if (!block) {
        return nullptr;
    }

    block->SetClass("ai-message", true);
    block->SetProperty("word-break", "break-word");

    if (Rml::ElementPtr text_node = state.document->CreateTextNode(message)) {
        block->AppendChild(std::move(text_node));
    }

    return InsertChatNode(state, std::move(block), before);
}

Rml::Element* AppendChatBubble(InputState& state, const Rml::String& message) {
    return InsertChatBubble(state, message, nullptr);
}

Rml::Element* AppendAiResponseBlock(InputState& state, const Rml::String& message) {
    return InsertAiResponseBlock(state, message, nullptr);
}

Rml::Element* FindChatBubbleAtPoint(const InputState& state, float x, float y) {
    if (!state.chat) {
        return nullptr;
    }
    const Rml::Vector2f point{x, y};
    const int child_count = state.chat->GetNumChildren(false);
    for (int i = 0; i < child_count; ++i) {
        Rml::Element* child = state.chat->GetChild(i);
        if (child && child->IsClassSet("chat-message") && child->IsPointWithinElement(point)) {
            return child;
        }
    }
    return nullptr;
}

// -----------------------------------------------------------------------------
// Gemini-Style Incremental Turn Mounting & Preload Trigger
// -----------------------------------------------------------------------------

bool InsertTurnBefore(
    InputState& state,
    const ChatMessageItem* items,
    size_t turn_begin,
    size_t turn_end,
    Rml::Element* insert_before,
    float chat_width,
    Rml::Element** out_first_inserted,
    float* out_turn_height) {
    if (!state.document || !state.chat || items == nullptr || turn_begin >= turn_end) {
        return false;
    }

    std::vector<Rml::Element*> inserted;
    std::vector<Rml::Element*> user_bubbles;
    inserted.reserve(turn_end - turn_begin);

    for (size_t i = turn_begin; i < turn_end; ++i) {
        if (items[i].text == nullptr || items[i].text[0] == '\0') {
            continue;
        }
        Rml::Element* el = items[i].is_ai
            ? InsertAiResponseBlock(state, Rml::String(items[i].text), insert_before)
            : InsertChatBubble(state, Rml::String(items[i].text), insert_before);
        if (el != nullptr) {
            inserted.push_back(el);
            if (!items[i].is_ai) {
                user_bubbles.push_back(el);
            }
        }
    }

    if (inserted.empty()) {
        return false;
    }

    state.document->UpdateDocument();

    if (!user_bubbles.empty() && chat_width > kGeometryEpsilon) {
        for (Rml::Element* bubble : user_bubbles) {
            LayoutChatBubble(bubble, chat_width);
        }
        state.document->UpdateDocument();

        bool any_collapsed = false;
        for (Rml::Element* bubble : user_bubbles) {
            if (SyncBubbleCollapse(bubble)) {
                any_collapsed = true;
            }
        }
        if (any_collapsed) {
            state.document->UpdateDocument();
        }
    }

    HideNativeScrollbars(state.chat);

    if (out_first_inserted != nullptr) {
        *out_first_inserted = inserted.front();
    }
    if (out_turn_height != nullptr) {
        float height = 0.0f;
        for (Rml::Element* el : inserted) {
            const Rml::Box& box = el->GetBox();
            height += box.GetSize(Rml::BoxArea::Border).y +
                      box.GetEdge(Rml::BoxArea::Margin, Rml::BoxEdge::Top) +
                      box.GetEdge(Rml::BoxArea::Margin, Rml::BoxEdge::Bottom);
        }
        *out_turn_height = height;
    }
    return true;
}

// Walks backwards from items[count - 1], mounting complete user+AI turns
// until max_turns or target_height is reached (always mounting at least 1 turn).
size_t MountOlderTurns(
    InputState& state,
    const ChatMessageItem* items,
    size_t count,
    Rml::Element* insert_before,
    float chat_width,
    size_t max_turns,
    float target_height) {
    if (items == nullptr || count == 0 || max_turns == 0) {
        return 0;
    }

    size_t turns_loaded = 0;
    size_t cursor = count;
    float added_height = 0.0f;

    while (cursor > 0 && turns_loaded < max_turns) {
        size_t turn_begin = cursor - 1;
        if (items[turn_begin].is_ai) {
            while (turn_begin > 0 && items[turn_begin - 1].is_ai) {
                --turn_begin;
            }
            if (turn_begin > 0 && !items[turn_begin - 1].is_ai) {
                --turn_begin;
            }
        }

        Rml::Element* new_first = nullptr;
        float turn_h = 0.0f;
        if (InsertTurnBefore(state, items, turn_begin, cursor, insert_before, chat_width, &new_first, &turn_h)) {
            if (new_first != nullptr) {
                insert_before = new_first;
            }
            added_height += turn_h;
            ++turns_loaded;
        }
        cursor = turn_begin;

        if (target_height > kGeometryEpsilon && turns_loaded >= 1 && added_height >= target_height) {
            break;
        }
    }

    return count - cursor;
}

void MaybeRequestOlderMessages(InputState& state) {
    if (g_history_load_older_callback == nullptr ||
        state.loaded_start_index == 0 ||
        state.older_request_in_flight ||
        state.older_request_exhausted ||
        state.edit_active ||
        state.app_in_background ||
        !state.document ||
        !state.document->IsVisible() ||
        !state.chat) {
        return;
    }

    // Never interfere while auto-scrolling downward to a newly sent question or bottom.
    if (state.anim_mode == ScrollAnimMode::EaseToTarget &&
        state.anim_target == TouchTarget::ChatArea &&
        (state.anim_goal_is_anchor || state.anim_goal_is_bottom)) {
        return;
    }

    const float viewport_h = GetEffectiveViewportHeight(state);
    if (viewport_h <= kGeometryEpsilon) {
        return;
    }

    const float preload_threshold = viewport_h * kOlderPreloadThresholdScreens;
    if (state.chat->GetScrollTop() > preload_threshold) {
        return;
    }

    const size_t before_index = state.loaded_start_index;
    state.older_request_in_flight = true;
    g_history_load_older_callback(before_index, kMaxTurnsPerBatch);
    state.older_request_in_flight = false;

    if (state.loaded_start_index >= before_index) {
        state.older_request_exhausted = true;
    }
}

// -----------------------------------------------------------------------------
// First-Line Shift & Native Wrap Line Counting
// -----------------------------------------------------------------------------

bool IsFirstLineReadyToShift(Rml::ElementText* text_element, float available_width, float cursor_width) {
    if (!text_element || available_width <= 0.0f) {
        return false;
    }
    const Rml::String& text = text_element->GetText();
    if (text.empty()) {
        return false;
    }
    if (text.find('\n') != Rml::String::npos) {
        return true;
    }
    const Rml::StringView first_line(text, 0, text.size());
    const float occupied_width = static_cast<float>(
        Rml::ElementUtilities::GetStringWidth(text_element, first_line));
    return occupied_width + cursor_width >= available_width;
}

bool HasNativeWrapped(InputState& state) {
    const float line_height = state.input->GetLineHeight();
    if (line_height <= 0.0f) {
        return false;
    }
    const float client_height = state.input->GetClientHeight();
    if (client_height < line_height * 0.9f) {
        return false;
    }
    return state.input->GetScrollHeight() - client_height >= line_height * 0.75f;
}

int CountWrappedLines(Rml::ElementText* text_element, float available_width, float cursor_width) {
    if (!text_element) {
        return 1;
    }
    const Rml::String& text = text_element->GetText();
    if (text.empty()) {
        return 1;
    }
    const float maximum_line_width = available_width - cursor_width;
    if (maximum_line_width <= 0.0f) {
        return 1;
    }

    int line_begin = 0;
    int line_count = 0;
    bool last_line = false;
    bool counted_trailing_empty = false;

    do {
        Rml::String line_content;
        int line_size = 0;
        float line_width = 0.0f;

        last_line = text_element->GenerateLine(
            line_content, line_size, line_width,
            line_begin, maximum_line_width, 0.0f,
            false, false, false);

        int editable_length = static_cast<int>(line_content.size());
        if (!line_content.empty() && line_content.back() == '\n') {
            --editable_length;
        }

        const size_t space_begin = std::min(
            text.size(),
            static_cast<size_t>(line_begin + std::max(editable_length, 0)));

        const size_t found = text.find_first_not_of(' ', space_begin);
        const size_t space_end = found == Rml::String::npos ? text.size() : found;
        const size_t trailing_spaces = space_end - space_begin;

        if (trailing_spaces > 0) {
            line_size += static_cast<int>(trailing_spaces);
            if (space_end < text.size() && text[space_end] == '\n') {
                ++line_size;
            }
            if (space_end == text.size()) {
                last_line = true;
            }
        }

        if (line_size <= 0) {
            ++line_count;
            counted_trailing_empty = true;
            break;
        }

        line_begin += line_size;
        ++line_count;
    } while (!last_line);

    if (!counted_trailing_empty &&
        !text.empty() &&
        text.back() == '\n' &&
        line_begin >= static_cast<int>(text.size())) {
        ++line_count;
    }

    return std::max(line_count, 1);
}

float GetBarTargetClientWidth(const InputState& state) {
    float width = state.bar ? state.bar->GetClientWidth() : 0.0f;
    if (IsBarExpanded(state) && state.document) {
        if (Rml::Context* context = state.document->GetContext()) {
            const float viewport_width = static_cast<float>(context->GetDimensions().x);
            if (viewport_width > 0.0f) {
                width = std::max(width, viewport_width * 0.88f);
            }
        }
    }
    return width;
}

float GetTextWidth(InputState& state, float control_height, float left_units, float right_units) {
    const float scale = control_height / kControlUnits;
    const float horizontal_frame = state.input->GetBox().GetFrameSize(Rml::BoxArea::Padding).x;
    return std::max(
        1.0f,
        GetBarTargetClientWidth(state) - (left_units + right_units) * scale - horizontal_frame);
}

// -----------------------------------------------------------------------------
// Scroll Ranges & Fluid Scroll Engine
// -----------------------------------------------------------------------------

float GetMaxInputScroll(const InputState& state) {
    if (!state.input || !state.scroll || !state.first_line_shifted) {
        return 0.0f;
    }
    const float line_height = state.input->GetLineHeight();
    if (line_height <= 0.0f) {
        return 0.0f;
    }
    const int hidden_rows = std::max(0, state.last_line_count - state.last_max_rows);
    if (hidden_rows <= 0) {
        return 0.0f;
    }
    const float logical_max = static_cast<float>(hidden_rows) * line_height;
    const float native_max  = std::max(0.0f, state.scroll->GetScrollHeight() - state.scroll->GetClientHeight());
    return std::min(logical_max, native_max);
}

float GetMaxChatScroll(const InputState& state) {
    if (!state.chat) {
        return 0.0f;
    }
    return std::max(0.0f, state.chat->GetScrollHeight() - state.chat->GetClientHeight());
}

void StartMomentumScroll(
    InputState& state,
    TouchTarget target,
    float raw_velocity_px_per_sec,
    TouchTarget carried_target,
    float carried_velocity,
    Uint64 carried_time_ms,
    Uint64 release_ms) {
    if (target != TouchTarget::InputScroll && target != TouchTarget::ChatArea) {
        return;
    }

    const float dp_ratio = GetDpRatio(state);
    const float min_fling_velocity = kMinFlingVelocityDp * dp_ratio;
    if (std::fabs(raw_velocity_px_per_sec) < min_fling_velocity) {
        StopScrollAnimation(state);
        return;
    }

    const float abs_dp_vel = std::fabs(raw_velocity_px_per_sec) / dp_ratio;
    float speed_scale = 1.0f;
    if (abs_dp_vel > 500.0f) {
        const float t = std::min((abs_dp_vel - 500.0f) / 2700.0f, 1.0f);
        speed_scale = 1.0f + 1.25f * (t * (0.45f + 0.55f * t));
    }

    float velocity = raw_velocity_px_per_sec * speed_scale;

    if (carried_target == target &&
        release_ms >= carried_time_ms &&
        (release_ms - carried_time_ms) <= kChainWindowMs &&
        (carried_velocity * velocity) > 0.0f) {
        velocity += carried_velocity * kChainBoostFactor;
    }

    const float max_fling_dp =
        target == TouchTarget::ChatArea ? kChatMaxFlingVelocityDp : kInputMaxFlingVelocityDp;
    const float max_fling_velocity = max_fling_dp * dp_ratio;
    const float clamped_velocity = std::clamp(velocity, -max_fling_velocity, max_fling_velocity);

    const float current_scroll = target == TouchTarget::InputScroll
        ? (state.scroll ? state.scroll->GetScrollTop() : 0.0f)
        : (state.chat ? state.chat->GetScrollTop() : 0.0f);

    state.anim_mode = ScrollAnimMode::Momentum;
    state.anim_target = target;
    state.anim_goal_is_bottom = false;
    state.anim_goal_is_anchor = false;
    state.anim_scroll_pos = static_cast<double>(current_scroll);
    state.anim_velocity = clamped_velocity;
}

void StartSmoothScrollToBottom(InputState& state) {
    if (!state.chat) {
        return;
    }
    const float goal_scroll = GetMaxChatScroll(state);
    const float current_scroll = state.chat->GetScrollTop();

    if (std::fabs(goal_scroll - current_scroll) <= kGeometryEpsilon) {
        StopScrollAnimation(state);
        state.chat->SetScrollTop(goal_scroll);
        return;
    }

    state.anim_mode = ScrollAnimMode::EaseToTarget;
    state.anim_target = TouchTarget::ChatArea;
    state.anim_goal_is_bottom = true;
    state.anim_goal_is_anchor = false;
    state.anim_scroll_pos = static_cast<double>(current_scroll);
    state.anim_goal_scroll = goal_scroll;
    state.anim_velocity = 0.0f;
}

void StartSmoothScrollToPosition(InputState& state, float goal_scroll) {
    if (!state.chat) {
        return;
    }
    const float max_scroll = GetMaxChatScroll(state);
    const float clamped_goal = std::clamp(goal_scroll, 0.0f, max_scroll);
    const float current_scroll = state.chat->GetScrollTop();

    if (std::fabs(clamped_goal - current_scroll) <= kGeometryEpsilon) {
        StopScrollAnimation(state);
        state.chat->SetScrollTop(clamped_goal);
        return;
    }

    state.anim_mode = ScrollAnimMode::EaseToTarget;
    state.anim_target = TouchTarget::ChatArea;
    state.anim_goal_is_bottom = false;
    state.anim_goal_is_anchor = false;
    state.anim_scroll_pos = static_cast<double>(current_scroll);
    state.anim_goal_scroll = clamped_goal;
    state.anim_velocity = 0.0f;
}

void StartSmoothScrollToAnchor(InputState& state) {
    if (!state.chat || !state.anchor_bubble) {
        return;
    }
    const float max_scroll     = GetMaxChatScroll(state);
    const float clamped_goal   = std::clamp(ComputeAnchorScrollTop(state), 0.0f, max_scroll);
    const float current_scroll = state.chat->GetScrollTop();

    if (std::fabs(clamped_goal - current_scroll) <= kGeometryEpsilon) {
        StopScrollAnimation(state);
        state.chat->SetScrollTop(clamped_goal);
        return;
    }

    state.anim_mode = ScrollAnimMode::EaseToTarget;
    state.anim_target = TouchTarget::ChatArea;
    state.anim_goal_is_bottom = false;
    state.anim_goal_is_anchor = true;
    state.anim_scroll_pos = static_cast<double>(current_scroll);
    state.anim_goal_scroll = clamped_goal;
    state.anim_velocity = 0.0f;
}

// -----------------------------------------------------------------------------
// Scroll Sync, Multiline Reset & Wing Menu Action
// -----------------------------------------------------------------------------

void SyncScroll(InputState& state, bool force_top, bool follow_end) {
    if (!state.scroll || !state.input) {
        return;
    }
    if (state.anim_target == TouchTarget::InputScroll) {
        StopScrollAnimation(state);
    }

    state.input->SetScrollTop(0.0f);
    state.input->SetScrollLeft(0.0f);

    if (force_top) {
        state.scroll->SetScrollTop(0.0f);
        return;
    }

    const float line_height = state.input->GetLineHeight();
    if (line_height <= 0.0f) {
        return;
    }

    const int hidden_rows = std::max(0, state.last_line_count - state.last_max_rows);
    const float current_top = state.scroll->GetScrollTop();

    if (hidden_rows == 0) {
        if (current_top > kGeometryEpsilon) {
            state.scroll->SetScrollTop(0.0f);
        }
        return;
    }

    const float target = static_cast<float>(hidden_rows) * line_height;
    if (follow_end) {
        const float max_scroll = std::max(
            0.0f, state.scroll->GetScrollHeight() - state.scroll->GetClientHeight());
        if (max_scroll + kGeometryEpsilon < target && state.document) {
            state.document->UpdateDocument();
        }
        if (std::fabs(current_top - target) > kGeometryEpsilon) {
            state.scroll->SetScrollTop(target);
        }
    } else if (current_top > target + kGeometryEpsilon) {
        state.scroll->SetScrollTop(target);
    }
}

void ResetMultiline(InputState& state) {
    if (state.touch_target == TouchTarget::InputScroll) {
        ResetTouchScroll(state);
    }
    if (state.anim_target == TouchTarget::InputScroll) {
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

    if (state.word_break_configured) {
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

void HandleWingTap(InputState& state) {
    if (!state.bar) {
        return;
    }

    if (!IsBarExpanded(state)) {
        state.auto_expand_done = true;
        SetClass(state.bar, "expanded", true);
        return;
    }

    if (WingMenuService* menu = GetWingMenuService();
        menu != nullptr && menu->toggle != nullptr) {
        CancelPendingLongPress(state);
        DismissKeyboard(state);
        menu->toggle();
    }
}

// -----------------------------------------------------------------------------
// Long-Press Edit Lifecycle & Send Message
// -----------------------------------------------------------------------------

void CancelEdit(InputState& state, bool restore_scroll) {
    if (!state.edit_active) {
        return;
    }

    ResetLastBubbleTap(state);
    state.edit_active = false;

    std::vector<EditBackupItem> backup = std::move(state.edit_backup_items);
    state.edit_backup_items.clear();

    if (backup.empty() || !state.document || !state.chat) {
        return;
    }

    ConfigureChatArea(state);
    for (const EditBackupItem& item : backup) {
        if (item.is_ai) {
            if (Rml::Element* block = AppendAiResponseBlock(state, item.text)) {
                if (item.is_ephemeral) {
                    block->SetClass(kAiEphemeralClass, true);
                }
            }
        } else {
            AppendChatBubble(state, item.text);
        }
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);
    RelayoutAllChatBubbles(state);

    if (restore_scroll) {
        StopScrollAnimation(state);
        const float clamped_scroll = std::clamp(
            state.edit_saved_scroll_top, 0.0f, GetMaxChatScroll(state));
        state.chat->SetScrollTop(clamped_scroll);
    }

    NotifyAiHistoryLoadedFromDom(state);
}

void BeginEditMessage(InputState& state, Rml::Element* target_bubble) {
    if (!state.document || !IsBarExpanded(state) || !state.chat || !state.input || !target_bubble) {
        return;
    }

    ResetLastBubbleTap(state);
    ResetOverscrollImmediate(state);

    if (state.edit_active) {
        CancelEdit(state, false);
    }

    std::vector<Rml::Element*> to_remove;
    std::vector<EditBackupItem> backup_items;

    bool found_target = false;
    const int child_count = state.chat->GetNumChildren(false);
    for (int i = 0; i < child_count; ++i) {
        Rml::Element* child = state.chat->GetChild(i);
        if (!child) {
            continue;
        }
        const bool is_user = child->IsClassSet("chat-message");
        const bool is_ai   = child->IsClassSet("ai-message");
        if (!is_user && !is_ai) {
            continue;
        }
        if (is_user && child == target_bubble) {
            found_target = true;
        }
        if (found_target) {
            const bool is_ephemeral = is_ai &&
                (child->IsClassSet(kAiEphemeralClass) || child == state.active_ai_element);
            to_remove.push_back(child);
            backup_items.push_back(EditBackupItem{
                is_ai,
                is_ephemeral,
                is_ai ? GetDirectText(child) : GetBubbleText(child)
            });
        }
    }

    if (!found_target || backup_items.empty()) {
        return;
    }

    NotifyAiReset();
    state.active_ai_element = nullptr;
    state.active_ai_id = 0;
    SyncGeneratingClass(state);
    state.anchor_bubble = nullptr;
    state.anchor_stick_active = false;
    RemoveTurnSpacer(state);

    StopScrollAnimation(state);
    ClearCarriedMomentum(state);
    state.edit_saved_scroll_top = state.chat->GetScrollTop();

    const Rml::String selected_text = backup_items.front().text;
    for (Rml::Element* element : to_remove) {
        state.chat->RemoveChild(element);
    }

    state.edit_backup_items = std::move(backup_items);
    state.edit_active = true;

    struct EditEntryGuard {
        bool& flag;
        explicit EditEntryGuard(bool& v) : flag(v) { flag = true; }
        ~EditEntryGuard() { flag = false; }
    } entry_guard(state.entering_edit);

    ResetMultiline(state);

    state.input_sync_pending = false;
    {
        struct SetGuard {
            bool& flag;
            explicit SetGuard(bool& v) : flag(v) { flag = true; }
            ~SetGuard() { flag = false; }
        } set_guard(state.updating);

        state.input->SetValue(selected_text);
    }
    state.document->UpdateDocument();

    UpdateInput(state);
    state.document->UpdateDocument();

    SDL_Window* window = api::window();
    if (window != nullptr && !SDL_ScreenKeyboardShown(window)) {
        if (Rml::Context* context = state.document->GetContext();
            context != nullptr && context->GetFocusElement() == state.input) {
            state.input->Blur();
        }
    }

    state.input->Focus();
    const int end_pos = static_cast<int>(selected_text.size());
    state.input->SetSelectionRange(end_pos, end_pos);

    if (KeyboardService* kb = GetKeyboardService();
        kb != nullptr && kb->refresh_insets != nullptr) {
        kb->refresh_insets();
    }

    SyncScroll(state, false, true);

    const float max_chat_scroll = GetMaxChatScroll(state);
    if (state.chat->GetScrollTop() > max_chat_scroll) {
        state.chat->SetScrollTop(max_chat_scroll);
    }
}

void SendCurrentMessage(InputState& state) {
    if (!state.document || !IsBarExpanded(state) || !state.chat || !state.input) {
        return;
    }

    const Rml::String message = TrimMessage(state.input->GetValue());
    if (message.empty()) {
        return;
    }

    CloseWingMenu();
    DismissKeyboard(state);
    ResetLastBubbleTap(state);
    ResetOverscrollImmediate(state);
    ClearCarriedMomentum(state);

    state.input_sync_pending = false;
    {
        struct ClearGuard {
            bool& flag;
            explicit ClearGuard(bool& v) : flag(v) { flag = true; }
            ~ClearGuard() { flag = false; }
        } guard(state.updating);

        state.input->SetSelectionRange(0, 0);
        state.input->SetValue("");
    }

    ResetMultiline(state);
    SetClass(state.bar, "has-text", false);

    // Intercept local slash commands (/key, /url, /model, /limit, /stop, etc.)
    // before touching bubbles, turn anchor, or saved chat history.
    if (!state.edit_active &&
        g_ai_intercept_callback != nullptr &&
        g_ai_intercept_callback(message.c_str())) {
        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);
        return;
    }

    const bool was_editing = state.edit_active;
    if (state.edit_active) {
        state.edit_active = false;
        state.edit_backup_items.clear();
        NotifyAiHistoryLoadedFromDom(state);
    }

    if (!was_editing && state.active_ai_element != nullptr) {
        // Ensure any unfinished stream is never saved as a completed reply.
        state.active_ai_element->SetClass(kAiEphemeralClass, true);
        state.active_ai_element = nullptr;
        state.active_ai_id = 0;
        SyncGeneratingClass(state);
    }

    state.anchor_bubble = nullptr;
    state.anchor_stick_active = false;
    RemoveTurnSpacer(state);

    ConfigureChatArea(state);
    Rml::Element* appended_bubble = AppendChatBubble(state, message);

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    const float chat_width = GetChatContentWidth(state);
    if (std::fabs(chat_width - state.last_chat_width) > kGeometryEpsilon) {
        RelayoutAllChatBubbles(state);
    } else if (appended_bubble != nullptr) {
        LayoutChatBubble(appended_bubble, chat_width);
        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);

        if (SyncBubbleCollapse(appended_bubble)) {
            state.document->UpdateDocument();
            HideNativeScrollbars(state.chat);
        }
    }

    if (appended_bubble != nullptr) {
        state.anchor_bubble = appended_bubble;
        state.anchor_stick_active = true;
        SyncTurnSpacer(state);
        StartSmoothScrollToAnchor(state);
    } else {
        StartSmoothScrollToBottom(state);
    }

    NotifyHistoryChanged(state);

    if (g_ai_send_callback != nullptr) {
        g_ai_send_callback(message.c_str());
    }
}

void StopAiGeneration(InputState& state) {
    if (!IsAiGenerating(state)) {
        return;
    }

    if (g_ai_intercept_callback != nullptr) {
        g_ai_intercept_callback("/stop");
    }

    // Fallback in case the interceptor did not clear the active stream synchronously.
    if (IsAiGenerating(state)) {
        if (state.active_ai_element != nullptr) {
            const Rml::String current = GetDirectText(state.active_ai_element);
            if (current.empty() || current == "...") {
                if (state.chat != nullptr &&
                    state.active_ai_element->GetParentNode() == state.chat) {
                    state.chat->RemoveChild(state.active_ai_element);
                }
            } else {
                state.active_ai_element->SetClass(kAiEphemeralClass, true);
            }
        }
        state.active_ai_element = nullptr;
        state.active_ai_id = 0;
        SyncGeneratingClass(state);

        if (state.document != nullptr) {
            state.document->UpdateDocument();
        }
        if (state.chat != nullptr) {
            HideNativeScrollbars(state.chat);
            if (state.anchor_bubble != nullptr) {
                SyncTurnSpacer(state);
            }
        }
    }
}

// -----------------------------------------------------------------------------
// Multiline Geometry & Input Update
// -----------------------------------------------------------------------------

void ApplyMultilineLayout(
    InputState& state,
    int line_count,
    float control_height,
    float full_text_width) {
    const float padding_height = control_height * (1.23f / kControlUnits);
    const float extra_gap      = control_height * (kExtraGap / kControlUnits);
    const float line_height    = state.input->GetLineHeight();
    if (line_height <= 0.0f) {
        return;
    }

    int maximum_rows = kMaxInputVisibleRows;
    if (state.document) {
        if (Rml::Context* context = state.document->GetContext()) {
            const float viewport_height = static_cast<float>(context->GetDimensions().y);
            if (viewport_height > kGeometryEpsilon) {
                const float max_bar_height = viewport_height * 0.46f;
                const float max_scroll_px = std::max(
                    line_height,
                    max_bar_height - control_height - padding_height - extra_gap);
                const int viewport_rows = std::max(
                    2, static_cast<int>(std::floor(max_scroll_px / line_height + 0.05f)));
                maximum_rows = std::min(kMaxInputVisibleRows, viewport_rows);
            }
        }
    }

    const int clamped_lines = std::max(line_count, 1);
    const int visible_rows  = std::min(clamped_lines, maximum_rows);
    const int textarea_rows = clamped_lines >= maximum_rows ? clamped_lines + 1 : visible_rows;

    const float scroll_box_height = static_cast<float>(visible_rows) * line_height;
    const float textarea_height   = static_cast<float>(textarea_rows) * line_height;
    const float text_height       = scroll_box_height + padding_height;
    const float bar_height        = text_height + control_height + extra_gap;

    if (std::fabs(full_text_width - state.last_panel_width) > kGeometryEpsilon) {
        state.scroll->SetProperty("width", Pixels(full_text_width));
        state.input->SetProperty("width", Pixels(full_text_width));
        state.last_panel_width = full_text_width;
    }
    if (std::fabs(scroll_box_height - state.last_scroll_height) > kGeometryEpsilon) {
        state.scroll->SetProperty("height", Pixels(scroll_box_height));
        state.last_scroll_height = scroll_box_height;
    }
    if (std::fabs(textarea_height - state.last_textarea_height) > kGeometryEpsilon) {
        state.input->SetProperty("height", Pixels(textarea_height));
        state.last_textarea_height = textarea_height;
    }
    if (std::fabs(bar_height - state.last_bar_height) > kGeometryEpsilon) {
        state.bar->SetProperty("height", Pixels(bar_height));
        state.last_bar_height = bar_height;
    }

    state.last_line_count = clamped_lines;
    state.last_max_rows = maximum_rows;
    state.last_control_height = control_height;

    SyncViewportAndChatLayout(state, false);
}

void UpdateInput(InputState& state) {
    if (state.updating || !state.input || !state.scroll || !state.bar || !state.wing_hit || !state.chat) {
        return;
    }

    struct UpdateGuard {
        bool& flag;
        explicit UpdateGuard(bool& v) : flag(v) { flag = true; }
        ~UpdateGuard() { flag = false; }
    } guard(state.updating);

    const Rml::String value = state.input->GetValue();
    SetClass(state.bar, "has-text", HasVisibleText(value));

    if (value.empty()) {
        ResetMultiline(state);
        if (state.edit_active && !state.entering_edit) {
            CancelEdit(state, true);
        }
        return;
    }

    Rml::ElementText* text_element = GetTextElement(state.input);
    if (!text_element) {
        return;
    }

    const float control_height = state.wing_hit->GetOffsetHeight();
    if (control_height <= 0.0f) {
        return;
    }

    const float cursor_width = std::round(
        Rml::ElementUtilities::GetDensityIndependentPixelRatio(text_element));

    bool just_shifted = false;

    if (!state.first_line_shifted) {
        const float first_line_width = GetTextWidth(state, control_height, kFirstLeft, kFirstRight);
        const bool reached_width     = IsFirstLineReadyToShift(text_element, first_line_width, cursor_width);
        const bool already_wrapped   = !reached_width && HasNativeWrapped(state);

        if (!reached_width && !already_wrapped) {
            state.last_value = value;
            return;
        }

        state.first_line_shifted = true;
        just_shifted = true;
        SetClass(state.bar, "multiline", true);
        ConfigureMultilineWordBreak(state);
    }

    const float full_width = GetTextWidth(state, control_height, kMultilineLeft, kMultilineRight);
    const bool responsive_size_changed =
        std::fabs(control_height - state.last_control_height) > kGeometryEpsilon ||
        std::fabs(full_width - state.last_panel_width) > kGeometryEpsilon;

    const int corrected_line_count = CountWrappedLines(text_element, full_width, cursor_width);
    const bool append_only = IsAppendOnly(state.last_value, value);

    int final_line_count = corrected_line_count;
    if (append_only && !responsive_size_changed) {
        final_line_count = std::max(final_line_count, state.last_line_count);
    }

    if (just_shifted || final_line_count != state.last_line_count || responsive_size_changed) {
        ApplyMultilineLayout(state, final_line_count, control_height, full_width);
    }

    SyncScroll(state, just_shifted && final_line_count == 1, append_only);
    state.last_value = value;
}

// -----------------------------------------------------------------------------
// Weighted High-Res Fling Velocity Estimation
// -----------------------------------------------------------------------------

float ComputeFlingVelocity(const InputState& state, Uint64 release_perf) {
    if (state.velocity_sample_count < 2) {
        return 0.0f;
    }

    const Uint64 freq = SDL_GetPerformanceFrequency();
    if (freq == 0) {
        return 0.0f;
    }

    const double inv_freq = 1.0 / static_cast<double>(freq);
    if (release_perf > state.last_motion_perf) {
        const double pause_sec = static_cast<double>(release_perf - state.last_motion_perf) * inv_freq;
        if (pause_sec > kFlingStationaryCutoffSec) {
            return 0.0f;
        }
    }

    const size_t n = state.velocity_sample_count;
    const Uint64 newest_perf = state.velocity_samples[n - 1].perf_ticks;

    size_t first_idx = n - 1;
    for (size_t i = n; i-- > 0;) {
        const double age_sec = newest_perf >= state.velocity_samples[i].perf_ticks
            ? static_cast<double>(newest_perf - state.velocity_samples[i].perf_ticks) * inv_freq
            : 0.0;
        if (age_sec <= kVelocityWindowSec) {
            first_idx = i;
        } else {
            break;
        }
    }

    if (first_idx >= n - 1) {
        return 0.0f;
    }

    double weighted_vel_sum = 0.0;
    double weight_sum = 0.0;
    double prev_seg_vel = 0.0;
    bool have_prev_seg = false;

    const double total_span = std::max(
        0.001,
        static_cast<double>(newest_perf - state.velocity_samples[first_idx].perf_ticks) * inv_freq);

    for (size_t i = first_idx + 1; i < n; ++i) {
        const TouchSample& a = state.velocity_samples[i - 1];
        const TouchSample& b = state.velocity_samples[i];
        if (b.perf_ticks <= a.perf_ticks) {
            continue;
        }

        const double seg_dt = static_cast<double>(b.perf_ticks - a.perf_ticks) * inv_freq;
        if (seg_dt < 0.0006) {
            continue;
        }

        const double seg_vel = -static_cast<double>(b.y - a.y) / seg_dt;

        if (i == n - 1 &&
            have_prev_seg &&
            seg_dt < 0.014 &&
            std::fabs(seg_vel) < std::fabs(prev_seg_vel) * 0.45) {
            continue;
        }

        const double progress = std::clamp(
            static_cast<double>(b.perf_ticks - state.velocity_samples[first_idx].perf_ticks) *
                inv_freq / total_span,
            0.0, 1.0);

        const double recency_weight = (0.30 + 1.70 * progress * progress) * seg_dt;
        weighted_vel_sum += seg_vel * recency_weight;
        weight_sum += recency_weight;
        prev_seg_vel = seg_vel;
        have_prev_seg = true;
    }

    if (weight_sum <= 0.0) {
        return 0.0f;
    }
    return static_cast<float>(weighted_vel_sum / weight_sum);
}

// -----------------------------------------------------------------------------
// ChatService, ChatHistoryService & ChatAiService Implementations
// -----------------------------------------------------------------------------

size_t LoadChatItems(
    const ChatMessageItem* items,
    size_t count,
    size_t total_count,
    bool paginate) {
    InputState& state = State();
    if (!state.document || !state.chat) {
        return 0;
    }

    if (count > total_count) {
        total_count = count;
    }

    ResetOverscrollImmediate(state);
    StopScrollAnimation(state);
    ClearCarriedMomentum(state);
    ResetLastBubbleTap(state);
    CancelPendingLongPress(state);

    if (state.edit_active) {
        state.edit_active = false;
        state.edit_backup_items.clear();
    }

    ConfigureChatArea(state);
    SyncInsetsFromKeyboard(state);
    SyncViewportAndChatLayout(state, false);
    ClearAllChatBubbles(state);
    NotifyAiReset();

    size_t mounted = 0;

    if (items != nullptr && count > 0) {
        const float chat_width = GetChatContentWidth(state);
        if (paginate) {
            const float target_h = GetEffectiveViewportHeight(state) * kInitialBufferScreens;
            mounted = MountOlderTurns(
                state, items, count, nullptr, chat_width, kMaxTurnsPerBatch, target_h);
            state.loaded_start_index = (total_count >= mounted) ? (total_count - mounted) : 0;
            state.last_chat_width = chat_width;
        } else {
            bool any_added = false;
            for (size_t i = 0; i < count; ++i) {
                if (items[i].text == nullptr || items[i].text[0] == '\0') {
                    continue;
                }
                Rml::Element* el = items[i].is_ai
                    ? AppendAiResponseBlock(state, Rml::String(items[i].text))
                    : AppendChatBubble(state, Rml::String(items[i].text));
                if (el != nullptr) {
                    any_added = true;
                }
            }
            if (any_added) {
                state.document->UpdateDocument();
                HideNativeScrollbars(state.chat);
                RelayoutAllChatBubbles(state);
            }
            mounted = count;
            state.loaded_start_index = 0;
        }

        state.chat->SetScrollTop(GetMaxChatScroll(state));

        if (g_ai_history_loaded_callback != nullptr) {
            const size_t slice_start = (total_count >= count) ? (total_count - count) : 0;
            g_ai_history_loaded_callback(items, count, slice_start, total_count);
        }
        return mounted;
    }

    state.chat->SetScrollTop(0.0f);
    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);
    if (g_ai_history_loaded_callback != nullptr) {
        g_ai_history_loaded_callback(nullptr, 0, 0, 0);
    }
    return 0;
}

void SvcSetHistoryCallbacks(ChatHistorySyncFn on_changed, ChatNewSessionFn on_new_chat) {
    g_history_sync_callback = on_changed;
    g_new_session_callback  = on_new_chat;
}

void SvcLoadMessages(const char* const* messages, size_t count) {
    if (messages == nullptr || count == 0) {
        LoadChatItems(nullptr, 0, 0, false);
        return;
    }
    std::vector<ChatMessageItem> items;
    items.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        items.push_back(ChatMessageItem{false, messages[i]});
    }
    LoadChatItems(items.data(), items.size(), items.size(), false);
}

void SvcSetHistoryV2Callbacks(
    ChatHistoryV2SyncFn on_changed,
    ChatNewSessionFn on_new_chat,
    ChatLoadOlderFn on_load_older) {
    g_history_v2_sync_callback     = on_changed;
    g_history_v2_new_chat_callback = on_new_chat;
    g_history_load_older_callback  = on_load_older;
}

size_t SvcLoadMessagesV2(const ChatMessageItem* items, size_t count, size_t total_count) {
    return LoadChatItems(items, count, total_count, true);
}

size_t SvcPrependMessagesV2(const ChatMessageItem* items, size_t count, size_t end_index) {
    InputState& state = State();
    if (!state.document || !state.chat ||
        items == nullptr || count == 0 ||
        end_index != state.loaded_start_index) {
        return 0;
    }

    ConfigureChatArea(state);

    Rml::Element* ref_el = FindFirstChatElement(state);
    const float prev_ref_y = ref_el != nullptr
        ? ref_el->GetAbsoluteOffset(Rml::BoxArea::Border).y
        : 0.0f;
    const float prev_scroll_top = state.chat->GetScrollTop();

    const float chat_width = GetChatContentWidth(state);
    const float target_h   = GetEffectiveViewportHeight(state) * kPrependBufferScreens;

    const size_t mounted = MountOlderTurns(
        state, items, count, ref_el, chat_width, kMaxTurnsPerBatch, target_h);

    if (mounted == 0) {
        return 0;
    }

    state.loaded_start_index = (end_index >= mounted) ? (end_index - mounted) : 0;
    state.older_request_exhausted = false;
    state.last_chat_width = chat_width;

    float shift_y = 0.0f;
    if (ref_el != nullptr && ref_el->GetParentNode() == state.chat) {
        shift_y = ref_el->GetAbsoluteOffset(Rml::BoxArea::Border).y - prev_ref_y;
    }

    if (std::fabs(shift_y) > kGeometryEpsilon) {
        const float max_scroll = GetMaxChatScroll(state);
        const float next_scroll = std::clamp(prev_scroll_top + shift_y, 0.0f, max_scroll);
        state.chat->SetScrollTop(next_scroll);

        if (state.touch_active && state.is_scrolling &&
            state.touch_target == TouchTarget::ChatArea) {
            state.touch_start_scroll_top += shift_y;
        }
        if (state.anim_mode != ScrollAnimMode::None &&
            state.anim_target == TouchTarget::ChatArea) {
            state.anim_scroll_pos = std::clamp(
                state.anim_scroll_pos + static_cast<double>(shift_y),
                0.0,
                static_cast<double>(max_scroll));
            if (state.anim_mode == ScrollAnimMode::EaseToTarget && !state.anim_goal_is_bottom) {
                state.anim_goal_scroll = std::clamp(
                    state.anim_goal_scroll + shift_y, 0.0f, max_scroll);
            }
        }
        if (state.edit_active) {
            state.edit_saved_scroll_top = std::max(0.0f, state.edit_saved_scroll_top + shift_y);
        }
    }

    return mounted;
}

void SvcCancelTouch() {
    InputState& state = State();
    StopScrollAnimation(state);
    ClearCarriedMomentum(state);
    ResetOverscrollImmediate(state);
    ResetLastBubbleTap(state);
    ResetTouchScroll(state);
}

bool SvcIsScrolling() {
    const InputState& state = State();
    return state.is_scrolling || state.overscroll_active;
}

void SvcSyncInputLayout() {
    InputState& state = State();
    if (!state.document || !state.input || !state.bar || !state.scroll) {
        return;
    }

    state.input_sync_pending = false;
    state.last_value = "\x01";
    state.last_line_count = 0;

    state.document->UpdateDocument();
    UpdateInput(state);
    state.document->UpdateDocument();

    if (state.first_line_shifted) {
        SyncScroll(state, false, false);
    }
}

void SvcAppendAiMessage(const char* text) {
    InputState& state = State();
    if (!state.document || !state.chat || text == nullptr || text[0] == '\0') {
        return;
    }

    ConfigureChatArea(state);
    AppendAiResponseBlock(state, Rml::String(text));

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);
    if (state.anchor_bubble != nullptr) {
        SyncTurnSpacer(state);
    } else {
        StartSmoothScrollToBottom(state);
    }
}

bool IsChatNearBottom(const InputState& state) {
    if (!state.chat) {
        return false;
    }
    const bool user_touching_chat =
        state.touch_active && state.touch_target == TouchTarget::ChatArea;
    if (user_touching_chat || state.anim_mode == ScrollAnimMode::Momentum) {
        return false;
    }
    const float max_scroll = GetMaxChatScroll(state);
    if (max_scroll <= kGeometryEpsilon) {
        return true;
    }
    const bool easing_to_bottom =
        state.anim_mode == ScrollAnimMode::EaseToTarget &&
        state.anim_target == TouchTarget::ChatArea &&
        state.anim_goal_is_bottom;
    if (easing_to_bottom) {
        return true;
    }
    return (max_scroll - state.chat->GetScrollTop()) <= 36.0f * GetDpRatio(state);
}

void SvcSetAiCallbacks(ChatAiSendFn on_send, ChatAiResetFn on_reset) {
    g_ai_send_callback  = on_send;
    g_ai_reset_callback = on_reset;
}

void SvcSetAiCommandInterceptor(ChatAiInterceptFn on_command) {
    g_ai_intercept_callback = on_command;
}

void SvcSetAiHistoryLoadedCallback(ChatAiHistoryLoadedFn on_loaded) {
    g_ai_history_loaded_callback = on_loaded;
}

uint64_t SvcBeginAiMessage(const char* initial_text) {
    InputState& state = State();
    if (!state.document || !state.chat) {
        return 0;
    }

    if (state.active_ai_element != nullptr) {
        state.active_ai_element->SetClass(kAiEphemeralClass, true);
        state.active_ai_element = nullptr;
        state.active_ai_id = 0;
        SyncGeneratingClass(state);
    }

    ConfigureChatArea(state);
    const Rml::String text = (initial_text != nullptr) ? Rml::String(initial_text) : Rml::String();
    Rml::Element* block = AppendAiResponseBlock(state, text);
    if (block == nullptr) {
        return 0;
    }

    const uint64_t id = g_next_ai_message_id++;
    if (g_next_ai_message_id == 0) {
        g_next_ai_message_id = 1;
    }
    state.active_ai_element = block;
    state.active_ai_id = id;
    SyncGeneratingClass(state);

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    if (state.anchor_bubble != nullptr) {
        SyncTurnSpacer(state);
        if (state.anchor_stick_active) {
            StartSmoothScrollToAnchor(state);
        }
    } else {
        StartSmoothScrollToBottom(state);
    }
    return id;
}

void SvcUpdateAiMessage(uint64_t id, const char* text) {
    InputState& state = State();
    if (id == 0 || id != state.active_ai_id ||
        state.active_ai_element == nullptr || !state.document || !state.chat) {
        return;
    }

    const bool pin_bottom = (state.anchor_bubble == nullptr) && IsChatNearBottom(state);
    const bool ease_to_anchor =
        state.anchor_bubble != nullptr &&
        state.anchor_stick_active &&
        state.anim_mode == ScrollAnimMode::EaseToTarget &&
        state.anim_goal_is_anchor;

    const Rml::String next_text = (text != nullptr) ? Rml::String(text) : Rml::String();

    if (Rml::ElementText* text_el = GetTextElement(state.active_ai_element)) {
        text_el->SetText(next_text);
    } else if (Rml::ElementPtr text_node = state.document->CreateTextNode(next_text)) {
        state.active_ai_element->AppendChild(std::move(text_node));
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    if (state.anchor_bubble != nullptr) {
        SyncTurnSpacer(state);
        if (ease_to_anchor) {
            state.anim_goal_scroll = std::clamp(
                ComputeAnchorScrollTop(state), 0.0f, GetMaxChatScroll(state));
        }
    } else if (pin_bottom) {
        StartSmoothScrollToBottom(state);
    }
}

void SvcFinishAiMessage(uint64_t id, bool save_to_history) {
    InputState& state = State();
    if (id == 0 || id != state.active_ai_id) {
        return;
    }

    Rml::Element* block = state.active_ai_element;
    state.active_ai_element = nullptr;
    state.active_ai_id = 0;
    SyncGeneratingClass(state);

    if (block != nullptr) {
        block->SetClass(kAiEphemeralClass, !save_to_history);
        if (save_to_history) {
            NotifyHistoryChanged(state);
        }
    }
}

void SvcRemoveAiMessage(uint64_t id) {
    InputState& state = State();
    if (id == 0 || id != state.active_ai_id ||
        state.active_ai_element == nullptr || !state.document || !state.chat) {
        return;
    }

    Rml::Element* block = state.active_ai_element;
    state.active_ai_element = nullptr;
    state.active_ai_id = 0;
    SyncGeneratingClass(state);

    if (block->GetParentNode() == state.chat) {
        state.chat->RemoveChild(block);
    }
    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    if (state.anchor_bubble != nullptr) {
        SyncTurnSpacer(state);
    }
}

void SvcAppendNotice(const char* text) {
    InputState& state = State();
    if (!state.document || !state.chat || text == nullptr || text[0] == '\0') {
        return;
    }

    const bool pin_bottom =
        (state.anchor_bubble == nullptr || !state.anchor_stick_active) &&
        IsChatNearBottom(state);

    ConfigureChatArea(state);
    if (Rml::Element* block = AppendAiResponseBlock(state, Rml::String(text))) {
        block->SetClass(kAiEphemeralClass, true);
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    if (state.anchor_bubble != nullptr) {
        SyncTurnSpacer(state);
    }
    if (pin_bottom) {
        StartSmoothScrollToBottom(state);
    }
}

void SvcNewChat() {
    StartNewChatSession(State());
}

ChatService g_chat_service{
    1,
    &SvcSetHistoryCallbacks,
    &SvcLoadMessages,
    &SvcCancelTouch,
    &SvcIsScrolling,
    &SvcSyncInputLayout,
    &SvcAppendAiMessage
};

ChatHistoryService g_chat_history_service{
    1,
    &SvcSetHistoryV2Callbacks,
    &SvcLoadMessagesV2,
    &SvcPrependMessagesV2
};

ChatAiService g_chat_ai_service{
    1,
    &SvcSetAiCallbacks,
    &SvcSetAiCommandInterceptor,
    &SvcSetAiHistoryLoadedCallback,
    &SvcBeginAiMessage,
    &SvcUpdateAiMessage,
    &SvcFinishAiMessage,
    &SvcRemoveAiMessage,
    &SvcAppendNotice,
    &SvcNewChat
};

// -----------------------------------------------------------------------------
// Independent Chat Module (InitPriority = 100, RenderLayer = 1001)
// -----------------------------------------------------------------------------

class ObsidianWingChatModule final : public api::Module {
public:
    const char* name() const override { return "obsidian_wing_chat"; }

    void onInit() override {
        g_history_sync_callback        = nullptr;
        g_new_session_callback         = nullptr;
        g_history_v2_sync_callback     = nullptr;
        g_history_v2_new_chat_callback = nullptr;
        g_history_load_older_callback  = nullptr;
        g_ai_send_callback             = nullptr;
        g_ai_reset_callback            = nullptr;
        g_ai_intercept_callback        = nullptr;
        g_ai_history_loaded_callback   = nullptr;
        m_handles.clear();
        m_service_provided = false;
        State() = InputState{};

        if (!BindFromContext()) {
            return;
        }

        AttachRmlListeners();
        api::provide("chat", &g_chat_service);
        api::provide("chat_history", &g_chat_history_service);
        api::provide("chat_ai", &g_chat_ai_service);
        m_service_provided = true;
    }

    bool onEvent(const SDL_Event& event) override {
        InputState& state = State();

        if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED ||
            event.type == SDL_EVENT_WINDOW_SHOWN ||
            event.type == SDL_EVENT_WINDOW_RESTORED ||
            event.type == SDL_EVENT_WILL_ENTER_FOREGROUND ||
            event.type == SDL_EVENT_DID_ENTER_FOREGROUND) {
            state.app_in_background = false;
            state.last_frame_perf = 0;
            InvalidateViewportLayoutCache(state);
            return false;
        }

        if (event.type == SDL_EVENT_FINGER_CANCELED) {
            if (state.touch_active &&
                event.tfinger.touchID == state.touch_id &&
                event.tfinger.fingerID == state.finger_id) {
                ClearCarriedMomentum(state);
                ResetOverscrollImmediate(state);
                ResetLastBubbleTap(state);
                ResetTouchScroll(state);
                return true;
            }
            return false;
        }

        if (event.type != SDL_EVENT_FINGER_DOWN &&
            event.type != SDL_EVENT_FINGER_MOTION &&
            event.type != SDL_EVENT_FINGER_UP) {
            return false;
        }

        if (event.type == SDL_EVENT_FINGER_DOWN && state.app_in_background) {
            state.app_in_background = false;
            state.last_frame_perf = 0;
            InvalidateViewportLayoutCache(state);
        }

        if (IsOverlayActive(state)) {
            if (state.touch_active || state.overscroll_visual_px > 0.0f) {
                ClearCarriedMomentum(state);
                ResetOverscrollImmediate(state);
                ResetLastBubbleTap(state);
                ResetTouchScroll(state);
            }
            return false;
        }

        if (!state.document || !state.document->IsVisible() ||
            !state.bar || !state.wing_hit || !state.scroll ||
            !state.send_button || !state.chat || !state.input) {
            return false;
        }

        Rml::Context* context = state.document->GetContext();
        if (!context) {
            return false;
        }

        const Rml::Vector2i dims = context->GetDimensions();
        if (dims.x <= 0 || dims.y <= 0) {
            return false;
        }

        const float x = event.tfinger.x * static_cast<float>(dims.x);
        const float y = event.tfinger.y * static_cast<float>(dims.y);

        const auto is_point_inside = [x, y](Rml::Element* element, float pad) {
            if (!element) {
                return false;
            }
            const Rml::Vector2f box_pos  = element->GetAbsoluteOffset(Rml::BoxArea::Border);
            const Rml::Vector2f box_size = element->GetBox().GetSize(Rml::BoxArea::Border);
            if (box_size.x <= 0.0f || box_size.y <= 0.0f) {
                return false;
            }
            return x >= box_pos.x - pad &&
                   x <= box_pos.x + box_size.x + pad &&
                   y >= box_pos.y - pad &&
                   y <= box_pos.y + box_size.y + pad;
        };

        const float control_height = state.wing_hit->GetOffsetHeight();

        if (event.type == SDL_EVENT_FINGER_DOWN) {
            if (state.touch_active) {
                return false;
            }

            TouchTarget target = TouchTarget::None;
            float start_scroll_top = 0.0f;

            const bool expanded = IsBarExpanded(state);
            const float send_pad = std::max(8.0f, control_height * 0.18f);

            if (expanded &&
                IsAiGenerating(state) &&
                is_point_inside(state.send_button, send_pad)) {
                target = TouchTarget::StopButton;
            } else if (expanded &&
                HasVisibleText(state.input->GetValue()) &&
                is_point_inside(state.send_button, send_pad)) {
                target = TouchTarget::SendButton;
            } else if (is_point_inside(state.wing_hit, 0.0f)) {
                target = TouchTarget::WingHit;
            } else if (expanded && is_point_inside(state.scroll, 0.0f)) {
                target = TouchTarget::InputScroll;
                start_scroll_top = state.scroll->GetScrollTop();
            } else if (expanded && is_point_inside(state.bar, 0.0f)) {
                target = TouchTarget::InputGuard;
            } else if (is_point_inside(state.chat, 0.0f)) {
                target = TouchTarget::ChatArea;
                start_scroll_top = state.chat->GetScrollTop();
            } else if (expanded && !HasDataActionAtPoint(state.document, x, y)) {
                target = TouchTarget::InputGuard;
            }

            if (target == TouchTarget::None) {
                return false;
            }

            if (target != TouchTarget::ChatArea) {
                ResetLastBubbleTap(state);
            }

            const Uint64 now_ms   = SDL_GetTicks();
            const Uint64 now_perf = SDL_GetPerformanceCounter();
            const float dp_ratio  = GetDpRatio(state);

            const bool was_gliding =
                (target == TouchTarget::InputScroll || target == TouchTarget::ChatArea) &&
                state.anim_mode == ScrollAnimMode::Momentum &&
                state.anim_target == target &&
                std::fabs(state.anim_velocity) > 70.0f * dp_ratio;

            if (was_gliding) {
                state.carried_target   = target;
                state.carried_velocity = state.anim_velocity;
                state.carried_time_ms  = now_ms;
            } else {
                ClearCarriedMomentum(state);
            }

            if (state.anim_target == target) {
                StopScrollAnimation(state);
            }
            if (target == TouchTarget::ChatArea && state.overscroll_rebounding) {
                ResetOverscrollImmediate(state);
            }

            state.touch_target           = target;
            state.touch_active           = true;
            state.is_scrolling           = false;
            state.touch_moved            = false;
            state.caught_momentum        = was_gliding;
            state.long_press_triggered   = false;
            state.touch_id               = event.tfinger.touchID;
            state.finger_id              = event.tfinger.fingerID;
            state.touch_start_x          = x;
            state.touch_start_y          = y;
            state.touch_start_scroll_top = start_scroll_top;
            state.smoothed_drag_y        = y;
            state.have_smoothed_drag_y   = false;
            state.last_motion_perf       = now_perf;
            state.velocity_sample_count  = 0;

            state.overscroll_armed   = false;
            state.overscroll_active  = false;
            state.overscroll_start_y = y;
            state.overscroll_pull_px = 0.0f;

            if (target == TouchTarget::ChatArea &&
                !was_gliding &&
                !state.edit_active &&
                HasChatMessages(state)) {
                const float max_chat_scroll = GetMaxChatScroll(state);
                const bool started_at_bottom =
                    max_chat_scroll <= kGeometryEpsilon ||
                    (max_chat_scroll - start_scroll_top) <= kOverscrollBottomSlopDp * dp_ratio;
                state.overscroll_armed = started_at_bottom;
            }

            if (target == TouchTarget::InputScroll || target == TouchTarget::ChatArea) {
                PushVelocitySample(state, now_perf, y);
            }

            if (target == TouchTarget::ChatArea && expanded && !was_gliding) {
                if (Rml::Element* bubble = FindChatBubbleAtPoint(state, x, y)) {
                    state.long_press_pending  = true;
                    state.long_press_start_ms = now_ms;
                    state.long_press_bubble   = bubble;
                } else {
                    CancelPendingLongPress(state);
                }
            } else {
                CancelPendingLongPress(state);
            }

            return true;
        }

        if (!state.touch_active ||
            event.tfinger.touchID != state.touch_id ||
            event.tfinger.fingerID != state.finger_id) {
            return false;
        }

        if (event.type == SDL_EVENT_FINGER_MOTION) {
            if (state.touch_target == TouchTarget::SendButton ||
                state.touch_target == TouchTarget::StopButton ||
                state.touch_target == TouchTarget::WingHit ||
                state.touch_target == TouchTarget::InputGuard ||
                state.long_press_triggered) {
                return true;
            }

            const Uint64 now_perf = SDL_GetPerformanceCounter();
            state.last_motion_perf = now_perf;
            PushVelocitySample(state, now_perf, y);

            const float dp_ratio            = GetDpRatio(state);
            const float drag_threshold      = std::max(5.5f, kLightScrollDragDp * dp_ratio);
            const float overscroll_activate = kOverscrollActivateDragDp * dp_ratio;

            const float dx = x - state.touch_start_x;
            const float dy = y - state.touch_start_y;

            if (state.overscroll_active) {
                const float raw_pull = std::max(0.0f, state.overscroll_start_y - y);
                state.overscroll_pull_px = raw_pull;

                if (raw_pull <= kGeometryEpsilon) {
                    ApplyOverscrollVisual(state, 0.0f, false);
                } else {
                    const float max_shift = kOverscrollMaxShiftDp * dp_ratio;
                    const float visual_px =
                        max_shift * (1.0f - std::exp(-raw_pull / (max_shift * 2.1f)));
                    const bool ready = raw_pull >= kOverscrollTriggerDp * dp_ratio;
                    ApplyOverscrollVisual(state, visual_px, ready);
                }
                return true;
            }

            const float max_scroll = state.touch_target == TouchTarget::InputScroll
                ? GetMaxInputScroll(state)
                : GetMaxChatScroll(state);

            if (!state.is_scrolling) {
                if (std::fabs(dx) >= drag_threshold || std::fabs(dy) >= drag_threshold) {
                    state.touch_moved = true;
                    CancelPendingLongPress(state);
                    ResetLastBubbleTap(state);
                }

                if (state.touch_target == TouchTarget::ChatArea &&
                    state.overscroll_armed &&
                    dy < 0.0f) {
                    if (dy <= -overscroll_activate &&
                        std::fabs(dy) >= std::fabs(dx) * kOverscrollVerticalRatio) {
                        state.overscroll_active  = true;
                        state.overscroll_start_y = y;
                        state.overscroll_pull_px = 0.0f;
                        CancelPendingLongPress(state);
                        ResetLastBubbleTap(state);
                    }
                    return true;
                }

                if (max_scroll > kGeometryEpsilon && std::fabs(dy) >= drag_threshold) {
                    state.overscroll_armed = false;
                    state.is_scrolling     = true;
                    if (state.touch_target == TouchTarget::ChatArea) {
                        state.anchor_stick_active = false;
                    }
                    CancelPendingLongPress(state);
                    ResetLastBubbleTap(state);
                    state.touch_start_y        = y;
                    state.smoothed_drag_y      = y;
                    state.have_smoothed_drag_y = true;
                    state.touch_start_scroll_top =
                        state.touch_target == TouchTarget::InputScroll
                            ? state.scroll->GetScrollTop()
                            : state.chat->GetScrollTop();
                }
                return true;
            }

            if (max_scroll <= kGeometryEpsilon) {
                return true;
            }

            state.smoothed_drag_y = state.have_smoothed_drag_y
                ? (state.smoothed_drag_y * 0.16f + y * 0.84f)
                : y;
            state.have_smoothed_drag_y = true;

            const float delta_y = state.smoothed_drag_y - state.touch_start_y;
            const float target_scroll = std::clamp(
                state.touch_start_scroll_top - delta_y, 0.0f, max_scroll);

            if (state.touch_target == TouchTarget::InputScroll) {
                state.scroll->SetScrollTop(target_scroll);
                state.input->SetScrollTop(0.0f);
            } else if (state.touch_target == TouchTarget::ChatArea) {
                state.chat->SetScrollTop(target_scroll);
            }
            return true;
        }

        if (event.type == SDL_EVENT_FINGER_UP) {
            const TouchTarget target = state.touch_target;

            if (target == TouchTarget::InputGuard) {
                ResetTouchScroll(state);
                return true;
            }

            if (target == TouchTarget::StopButton) {
                const float release_slop = std::max(18.0f, control_height * 0.45f);
                const bool still_on_button = is_point_inside(state.send_button, release_slop);
                ResetTouchScroll(state);
                if (still_on_button) {
                    StopAiGeneration(state);
                }
                return true;
            }

            if (target == TouchTarget::SendButton) {
                const float release_slop = std::max(18.0f, control_height * 0.45f);
                const bool still_on_button = is_point_inside(state.send_button, release_slop);
                ResetTouchScroll(state);
                if (still_on_button) {
                    SendCurrentMessage(state);
                }
                return true;
            }

            if (target == TouchTarget::WingHit) {
                const float release_slop = std::max(14.0f, control_height * 0.30f);
                const bool still_on_wing = is_point_inside(state.wing_hit, release_slop);
                ResetTouchScroll(state);
                if (still_on_wing) {
                    HandleWingTap(state);
                }
                return true;
            }

            if (state.overscroll_active) {
                const float pull_px    = state.overscroll_pull_px;
                const float trigger_px = kOverscrollTriggerDp * GetDpRatio(state);
                ResetLastBubbleTap(state);
                ResetTouchScroll(state);

                if (pull_px >= trigger_px) {
                    StartNewChatSession(state);
                } else {
                    StartOverscrollRebound(state);
                }
                return true;
            }

            if (state.long_press_triggered) {
                ResetLastBubbleTap(state);
                ResetTouchScroll(state);
                return true;
            }

            const Uint64 now_ms      = SDL_GetTicks();
            const Uint64 now_perf    = SDL_GetPerformanceCounter();
            const bool was_scrolling = state.is_scrolling;
            const bool was_moved     = state.touch_moved;
            const bool was_catching  = state.caught_momentum;
            const float tap_x        = state.touch_start_x;
            const float tap_y        = state.touch_start_y;

            const TouchTarget carried_target = state.carried_target;
            const float carried_velocity     = state.carried_velocity;
            const Uint64 carried_time_ms     = state.carried_time_ms;
            ClearCarriedMomentum(state);

            const float fling_velocity =
                was_scrolling ? ComputeFlingVelocity(state, now_perf) : 0.0f;

            ResetTouchScroll(state);

            if (was_scrolling) {
                ResetLastBubbleTap(state);
                StartMomentumScroll(
                    state, target, fling_velocity,
                    carried_target, carried_velocity, carried_time_ms, now_ms);
            } else if (!was_moved && !was_catching) {
                if (target == TouchTarget::ChatArea) {
                    Rml::Element* tapped_bubble = FindChatBubbleAtPoint(state, tap_x, tap_y);
                    if (tapped_bubble != nullptr && tapped_bubble->IsClassSet("collapsible")) {
                        const float max_dist = kDoubleTapMaxDistanceDp * GetDpRatio(state);
                        const float dx = tap_x - state.last_tap_x;
                        const float dy = tap_y - state.last_tap_y;
                        const bool is_double_tap =
                            state.last_tap_bubble == tapped_bubble &&
                            now_ms >= state.last_tap_ms &&
                            (now_ms - state.last_tap_ms) <= kDoubleTapMaxIntervalMs &&
                            (dx * dx + dy * dy) <= (max_dist * max_dist);

                        if (is_double_tap) {
                            ResetLastBubbleTap(state);
                            ToggleBubbleExpanded(state, tapped_bubble);
                        } else {
                            state.last_tap_bubble = tapped_bubble;
                            state.last_tap_ms     = now_ms;
                            state.last_tap_x      = tap_x;
                            state.last_tap_y      = tap_y;
                        }
                        return true;
                    }

                    ResetLastBubbleTap(state);

                    if (HasDataActionAtPoint(state.chat, tap_x, tap_y)) {
                        const int px = static_cast<int>(std::round(tap_x));
                        const int py = static_cast<int>(std::round(tap_y));
                        context->ProcessMouseMove(px, py, 0);
                        context->ProcessMouseButtonDown(0, 0);
                        context->ProcessMouseButtonUp(0, 0);
                    }
                    return true;
                }

                if (target == TouchTarget::InputScroll) {
                    const Rml::Vector2f in_pos  = state.input->GetAbsoluteOffset(Rml::BoxArea::Content);
                    const Rml::Vector2f in_size = state.input->GetBox().GetSize(Rml::BoxArea::Content);
                    const Rml::Vector2f sc_pos  = state.scroll->GetAbsoluteOffset(Rml::BoxArea::Content);
                    const Rml::Vector2f sc_size = state.scroll->GetBox().GetSize(Rml::BoxArea::Content);

                    const float min_x = std::max(in_pos.x, sc_pos.x) + 1.0f;
                    const float max_x = std::min(in_pos.x + in_size.x, sc_pos.x + sc_size.x) - 1.0f;
                    const float min_y = std::max(in_pos.y, sc_pos.y) + 1.0f;
                    const float max_y = std::min(in_pos.y + in_size.y, sc_pos.y + sc_size.y) - 1.0f;

                    float clamped_x = max_x > min_x ? std::clamp(tap_x, min_x, max_x) : tap_x;
                    float clamped_y = max_y > min_y ? std::clamp(tap_y, min_y, max_y) : tap_y;

                    const int px = static_cast<int>(std::round(clamped_x));
                    const int py = static_cast<int>(std::round(clamped_y));
                    context->ProcessMouseMove(px, py, 0);
                    context->ProcessMouseButtonDown(0, 0);
                    context->ProcessMouseButtonUp(0, 0);

                    if (SDL_Window* window = api::window();
                        window != nullptr &&
                        !SDL_ScreenKeyboardShown(window) &&
                        context->GetFocusElement() == state.input) {
                        state.input->Blur();
                    }

                    if (context->GetFocusElement() != state.input) {
                        state.input->Focus();
                    }
                    ClearTextSelection(state);

                    if (KeyboardService* kb = GetKeyboardService();
                        kb != nullptr && kb->refresh_insets != nullptr) {
                        kb->refresh_insets();
                    }
                }
            } else {
                ResetLastBubbleTap(state);
            }
            return true;
        }

        return false;
    }

    void onUpdate(float fallback_dt) override {
        InputState& state = State();

        const Uint64 now_ms   = SDL_GetTicks();
        const Uint64 now_perf = SDL_GetPerformanceCounter();
        const Uint64 freq     = SDL_GetPerformanceFrequency();

        double dt = static_cast<double>(std::clamp(fallback_dt, 0.0f, 0.05f));
        if (state.last_frame_perf != 0 && now_perf > state.last_frame_perf && freq > 0) {
            const double measured =
                static_cast<double>(now_perf - state.last_frame_perf) / static_cast<double>(freq);
            if (measured > 0.0 && measured <= 0.12) {
                dt = std::clamp(measured, 0.0005, 0.05);
            }
        }
        state.last_frame_perf = now_perf;

        if (state.app_in_background || !state.document || !state.document->IsVisible()) {
            if (KeyboardService* kb = GetKeyboardService()) {
                kb->pause_insets_poll = false;
            }
            if (state.overscroll_rebounding) {
                ResetOverscrollImmediate(state);
            }
            return;
        }

        if (!state.auto_expand_done && state.bar != nullptr) {
            if (IsBarExpanded(state)) {
                state.auto_expand_done = true;
            } else if (!IsOverlayActive(state)) {
                state.auto_expand_elapsed += static_cast<float>(dt);
                if (state.auto_expand_elapsed >= kAutoExpandDelaySec) {
                    state.auto_expand_done = true;
                    SetClass(state.bar, "expanded", true);
                }
            }
        }

        if (state.input_sync_pending) {
            state.input_sync_pending = false;
            UpdateInput(state);
        }

        SyncInsetsFromKeyboard(state);

        if (state.long_press_pending) {
            if (IsOverlayActive(state) ||
                !state.touch_active ||
                state.touch_target != TouchTarget::ChatArea ||
                state.is_scrolling ||
                state.overscroll_active ||
                state.touch_moved ||
                !state.long_press_bubble ||
                !IsBarExpanded(state)) {
                CancelPendingLongPress(state);
            } else if (now_ms >= state.long_press_start_ms &&
                       (now_ms - state.long_press_start_ms) >= kLongPressDurationMs) {
                Rml::Element* target_bubble = state.long_press_bubble;
                CancelPendingLongPress(state);
                state.long_press_triggered = true;
                BeginEditMessage(state, target_bubble);
            }
        }

        if (state.overscroll_rebounding && state.chat) {
            const float decay = std::exp(-kOverscrollSpringSnappiness * static_cast<float>(dt));
            const float next_visual = state.overscroll_visual_px * decay;
            if (next_visual <= kGeometryEpsilon) {
                ResetOverscrollImmediate(state);
            } else {
                ApplyOverscrollVisual(state, next_visual, false);
            }
        }

        if (state.anim_mode != ScrollAnimMode::None) {
            Rml::Element* container =
                state.anim_target == TouchTarget::InputScroll ? state.scroll : state.chat;
            if (!container) {
                StopScrollAnimation(state);
            } else {
                const float max_scroll = state.anim_target == TouchTarget::InputScroll
                    ? GetMaxInputScroll(state)
                    : GetMaxChatScroll(state);

                if (max_scroll <= kGeometryEpsilon) {
                    container->SetScrollTop(0.0f);
                    StopScrollAnimation(state);
                } else if (state.anim_mode == ScrollAnimMode::Momentum) {
                    const float dp_ratio = GetDpRatio(state);
                    const float speed_dp = std::fabs(state.anim_velocity) / dp_ratio;
                    const float high_t   = std::clamp(speed_dp / kFrictionBlendSpeedDp, 0.0f, 1.0f);
                    const float smooth_t = high_t * high_t * (3.0f - 2.0f * high_t);
                    const double friction = static_cast<double>(
                        kFrictionLowSpeed + (kFrictionHighSpeed - kFrictionLowSpeed) * smooth_t);

                    const double decay = std::exp(-friction * dt);
                    const double delta =
                        static_cast<double>(state.anim_velocity) * (1.0 - decay) / friction;

                    state.anim_scroll_pos += delta;
                    state.anim_velocity =
                        static_cast<float>(static_cast<double>(state.anim_velocity) * decay);

                    bool hit_top = false;
                    bool hit_bottom = false;
                    if (state.anim_scroll_pos <= 0.0) {
                        state.anim_scroll_pos = 0.0;
                        hit_top = true;
                    } else if (state.anim_scroll_pos >= static_cast<double>(max_scroll)) {
                        state.anim_scroll_pos = static_cast<double>(max_scroll);
                        hit_bottom = true;
                    }

                    container->SetScrollTop(static_cast<float>(state.anim_scroll_pos));
                    if (state.anim_target == TouchTarget::InputScroll && state.input) {
                        state.input->SetScrollTop(0.0f);
                    }

                    // Preload older turns before stopping an upward fling at the top edge.
                    if (state.anim_target == TouchTarget::ChatArea && state.anim_velocity < 0.0f) {
                        MaybeRequestOlderMessages(state);
                        if (hit_top && state.anim_scroll_pos > static_cast<double>(kGeometryEpsilon)) {
                            hit_top = false;
                        }
                    }

                    const float stop_threshold = kStopVelocityDp * dp_ratio;
                    if (hit_top || hit_bottom || std::fabs(state.anim_velocity) < stop_threshold) {
                        StopScrollAnimation(state);
                    }
                } else if (state.anim_mode == ScrollAnimMode::EaseToTarget) {
                    const double goal = static_cast<double>(
                        state.anim_goal_is_bottom
                            ? max_scroll
                            : std::clamp(state.anim_goal_scroll, 0.0f, max_scroll));

                    const double alpha = 1.0 - std::exp(-static_cast<double>(kAutoScrollSnappiness) * dt);
                    state.anim_scroll_pos += (goal - state.anim_scroll_pos) * alpha;

                    if (std::fabs(goal - state.anim_scroll_pos) <= static_cast<double>(kGeometryEpsilon)) {
                        container->SetScrollTop(static_cast<float>(goal));
                        StopScrollAnimation(state);
                    } else {
                        container->SetScrollTop(static_cast<float>(state.anim_scroll_pos));
                    }
                }
            }
        }

        MaybeRequestOlderMessages(state);
    }

    void onResize(int /*w*/, int /*h*/, float /*dpi*/) override {
        InputState& state = State();
        if (state.document && state.document->IsVisible() && state.chat) {
            InvalidateViewportLayoutCache(state);
            state.document->UpdateDocument();
            SyncInsetsFromKeyboard(state);
            SyncViewportAndChatLayout(state, false);
            RelayoutAllChatBubbles(state);
            if (state.anchor_bubble != nullptr && state.anchor_stick_active) {
                const float max_scroll = GetMaxChatScroll(state);
                state.chat->SetScrollTop(std::clamp(ComputeAnchorScrollTop(state), 0.0f, max_scroll));
            }
        }
    }

    void onPause(bool paused) override {
        InputState& state = State();
        state.app_in_background = paused;
        if (paused) {
            CloseWingMenu();
            if (KeyboardService* kb = GetKeyboardService()) {
                kb->pause_insets_poll = false;
            }
            StopScrollAnimation(state);
            ClearCarriedMomentum(state);
            ResetOverscrollImmediate(state);
            ResetLastBubbleTap(state);
            ResetTouchScroll(state);
        } else {
            state.last_frame_perf = 0;
            InvalidateViewportLayoutCache(state);
            if (state.document && state.document->IsVisible()) {
                SyncInsetsFromKeyboard(state);
                SyncViewportAndChatLayout(state, false);
            }
        }
    }

    void onShutdown() override {
        if (m_service_provided) {
            api::removeService("chat_ai");
            api::removeService("chat_history");
            api::removeService("chat");
            m_service_provided = false;
        }
        if (KeyboardService* kb = GetKeyboardService()) {
            kb->pause_insets_poll = false;
        }

        for (api::Handle h : m_handles) {
            api::off(h);
        }
        m_handles.clear();

        g_history_sync_callback        = nullptr;
        g_new_session_callback         = nullptr;
        g_history_v2_sync_callback     = nullptr;
        g_history_v2_new_chat_callback = nullptr;
        g_history_load_older_callback  = nullptr;
        g_ai_send_callback             = nullptr;
        g_ai_reset_callback            = nullptr;
        g_ai_intercept_callback        = nullptr;
        g_ai_history_loaded_callback   = nullptr;
        State() = InputState{};
    }

private:
    void TrackHandle(api::Handle h) {
        if (h != 0) {
            m_handles.push_back(h);
        }
    }

    void AttachRmlListeners() {
        InputState& state = State();

        TrackHandle(api::on(state.wing_hit, "click", [](Rml::Event&) {
            InputState& st = State();
            if (!IsOverlayActive(st)) {
                HandleWingTap(st);
            }
        }));

        TrackHandle(api::on(state.send_button, "click", [](Rml::Event& ev) {
            InputState& st = State();
            if (!IsOverlayActive(st)) {
                if (IsAiGenerating(st)) {
                    StopAiGeneration(st);
                } else {
                    SendCurrentMessage(st);
                }
                ev.StopPropagation();
            }
        }));

        TrackHandle(api::on(state.input, "change", [](Rml::Event&) {
            InputState& st = State();
            if (!st.updating) {
                st.input_sync_pending = true;
            }
        }));

        TrackHandle(api::on(state.chat, "dblclick", [](Rml::Event& ev) {
            InputState& st = State();
            if (IsOverlayActive(st)) {
                return;
            }
            if (Rml::Element* bubble = FindChatBubbleAncestor(ev.GetTargetElement());
                bubble != nullptr && bubble->IsClassSet("collapsible")) {
                ToggleBubbleExpanded(st, bubble);
            }
            ClearTextSelection(st);
            ev.StopPropagation();
        }));

        TrackHandle(api::on(state.scroll, "dblclick", [](Rml::Event& ev) {
            InputState& st = State();
            if (!IsOverlayActive(st) && IsInsideInput(ev.GetTargetElement())) {
                ClearTextSelection(st);
                ev.StopPropagation();
            }
        }));

        auto on_transition = [](Rml::Event& ev) {
            Rml::Element* target = ev.GetTargetElement();
            if (target == nullptr) {
                return;
            }
            InputState& st = State();
            if (!st.first_line_shifted || st.updating) {
                return;
            }
            const Rml::String& id = target->GetId();
            if (id == kBarId) {
                UpdateInput(st);
            } else if (id == kInputId || id == kScrollId || id == kChatId) {
                SyncScroll(st, false, false);
            }
        };

        TrackHandle(api::on(state.bar,    "transitionend", on_transition));
        TrackHandle(api::on(state.scroll, "transitionend", on_transition));
        TrackHandle(api::on(state.input,  "transitionend", on_transition));
        TrackHandle(api::on(state.chat,   "transitionend", on_transition));
    }

    std::vector<api::Handle> m_handles;
    bool m_service_provided = false;
};

} // namespace

REGISTER_MODULE_EX(ObsidianWingChatModule, 100, 1001)
