#if !defined(__ANDROID__)
#error "core/keyboard.cpp targets Android only."
#endif

#include <SDL3/SDL.h>
#include <SDL3/SDL_system.h>
#include <jni.h>

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>

#include "RmlUi_Platform_SDL.h"
#include "api.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>

// -----------------------------------------------------------------------------
// Shared Keyboard & Android Insets Service (Fetched via api::get("keyboard"))
// -----------------------------------------------------------------------------

struct KeyboardService {
    uint32_t version = 1;
    float top_inset = 0.0f;         // Status bar + display cutout (RmlUi viewport px)
    float ime_bottom = 0.0f;        // Smoothly eased live keyboard height (px)
    float ime_target = 0.0f;        // Raw target keyboard height (px)
    bool ime_visible = false;       // True while Android soft keyboard is open
    bool pause_insets_poll = false; // Set true during active fling scroll to skip JNI
    void (*dismiss)() = nullptr;
    void (*refresh_insets)() = nullptr;
};

namespace {

constexpr float kGeometryEpsilon      = 0.5f;
constexpr float kImeEaseSnappiness    = 22.0f;
constexpr Uint64 kInsetsPollIdleMs    = 50;
constexpr Uint64 kInsetsPollActiveMs  = 16;
constexpr Uint64 kImeOpenPollBoostMs  = 650;

constexpr Uint64 kBackspaceBaseMs     = 26;
constexpr Uint64 kBackspaceFastMs     = 16;
constexpr int kMaxPendingBackspaces   = 256;

// -----------------------------------------------------------------------------
// Android Live System & IME Insets (API 30+ WindowInsets + VisibleFrame Fallback)
// -----------------------------------------------------------------------------

struct AndroidInsets {
    int top = 0;
    int ime_bottom = 0;
    int decor_height = 0;
    bool valid = false;
};

struct AndroidInsetsJNI {
    bool initialized = false;
    bool available = false;
    int sdk_version = 0;

    jmethodID activity_get_window = nullptr;
    jmethodID window_get_decor_view = nullptr;
    jmethodID view_get_height = nullptr;
    jmethodID view_get_root_insets = nullptr;
    jmethodID view_get_visible_frame = nullptr;

    // API 30+ WindowInsets.Type & Insets
    bool has_api30 = false;
    jint ime_mask = 0;
    jint top_mask = 0;
    jmethodID window_insets_get_insets = nullptr;
    jmethodID window_insets_get_insets_ignoring_vis = nullptr;
    jfieldID insets_top = nullptr;
    jfieldID insets_bottom = nullptr;

    // Visible display frame Rect (used on API 26-29 and as API 30+ resume fallback)
    jclass rect_class = nullptr;
    jmethodID rect_ctor = nullptr;
    jfieldID rect_top = nullptr;
    jfieldID rect_bottom = nullptr;
};

AndroidInsetsJNI& GetInsetsJNI() {
    static AndroidInsetsJNI jni;
    return jni;
}

void ClearJniException(JNIEnv* env) {
    if (env != nullptr && env->ExceptionCheck()) {
        env->ExceptionClear();
    }
}

void ShutdownAndroidInsetsJNI() {
    AndroidInsetsJNI& jni = GetInsetsJNI();
    if (jni.rect_class != nullptr) {
        if (JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())) {
            env->DeleteGlobalRef(jni.rect_class);
            ClearJniException(env);
        }
        jni.rect_class = nullptr;
    }
    jni = AndroidInsetsJNI{};
}

bool InitAndroidInsetsJNI(JNIEnv* env, jobject activity) {
    AndroidInsetsJNI& jni = GetInsetsJNI();
    if (jni.initialized) {
        return jni.available;
    }

    jni.initialized = true;
    jni.sdk_version = SDL_GetAndroidSDKVersion();

    if (env == nullptr || activity == nullptr) {
        return false;
    }

    jclass activity_cls = env->GetObjectClass(activity);
    jclass window_cls   = env->FindClass("android/view/Window");
    jclass view_cls     = env->FindClass("android/view/View");
    ClearJniException(env);

    if (activity_cls == nullptr || window_cls == nullptr || view_cls == nullptr) {
        return false;
    }

    jni.activity_get_window    = env->GetMethodID(activity_cls, "getWindow", "()Landroid/view/Window;");
    jni.window_get_decor_view  = env->GetMethodID(window_cls, "getDecorView", "()Landroid/view/View;");
    jni.view_get_height        = env->GetMethodID(view_cls, "getHeight", "()I");
    jni.view_get_root_insets   = env->GetMethodID(view_cls, "getRootWindowInsets", "()Landroid/view/WindowInsets;");
    jni.view_get_visible_frame = env->GetMethodID(view_cls, "getWindowVisibleDisplayFrame", "(Landroid/graphics/Rect;)V");
    ClearJniException(env);

    if (jni.activity_get_window == nullptr ||
        jni.window_get_decor_view == nullptr ||
        jni.view_get_height == nullptr) {
        return false;
    }

    if (jni.sdk_version >= 30 && jni.view_get_root_insets != nullptr) {
        jclass wi_cls     = env->FindClass("android/view/WindowInsets");
        jclass type_cls   = env->FindClass("android/view/WindowInsets$Type");
        jclass insets_cls = env->FindClass("android/graphics/Insets");
        ClearJniException(env);

        if (wi_cls != nullptr && type_cls != nullptr && insets_cls != nullptr) {
            jmethodID m_ime     = env->GetStaticMethodID(type_cls, "ime", "()I");
            jmethodID m_status  = env->GetStaticMethodID(type_cls, "statusBars", "()I");
            jmethodID m_cutout  = env->GetStaticMethodID(type_cls, "displayCutout", "()I");
            jmethodID m_get     = env->GetMethodID(wi_cls, "getInsets", "(I)Landroid/graphics/Insets;");
            jmethodID m_get_ign = env->GetMethodID(wi_cls, "getInsetsIgnoringVisibility", "(I)Landroid/graphics/Insets;");
            jfieldID f_top      = env->GetFieldID(insets_cls, "top", "I");
            jfieldID f_bottom   = env->GetFieldID(insets_cls, "bottom", "I");
            ClearJniException(env);

            if (m_ime && m_status && m_cutout && m_get && f_top && f_bottom) {
                const jint ime_bit    = env->CallStaticIntMethod(type_cls, m_ime);
                const jint status_bit = env->CallStaticIntMethod(type_cls, m_status);
                const jint cutout_bit = env->CallStaticIntMethod(type_cls, m_cutout);
                ClearJniException(env);

                jni.ime_mask = ime_bit;
                jni.top_mask = status_bit | cutout_bit;
                jni.window_insets_get_insets = m_get;
                jni.window_insets_get_insets_ignoring_vis = m_get_ign;
                jni.insets_top = f_top;
                jni.insets_bottom = f_bottom;
                jni.has_api30 = true;
            }
        }
    }

    // Always prepare Rect fallback so stale API 30+ root insets after app switch still recover.
    if (jni.view_get_visible_frame != nullptr) {
        jclass rect_local = env->FindClass("android/graphics/Rect");
        ClearJniException(env);

        if (rect_local != nullptr) {
            jni.rect_ctor   = env->GetMethodID(rect_local, "<init>", "()V");
            jni.rect_top    = env->GetFieldID(rect_local, "top", "I");
            jni.rect_bottom = env->GetFieldID(rect_local, "bottom", "I");
            ClearJniException(env);

            if (jni.rect_ctor && jni.rect_top && jni.rect_bottom) {
                jni.rect_class = static_cast<jclass>(env->NewGlobalRef(rect_local));
            }
        }
    }

    jni.available = jni.has_api30 || (jni.rect_class != nullptr);
    return jni.available;
}

AndroidInsets QueryAndroidInsets() {
    AndroidInsets result{};

    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    if (env == nullptr) {
        return result;
    }

    if (env->PushLocalFrame(64) < 0) {
        ClearJniException(env);
        return result;
    }

    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (activity != nullptr && InitAndroidInsetsJNI(env, activity)) {
        const AndroidInsetsJNI& jni = GetInsetsJNI();

        jobject window = env->CallObjectMethod(activity, jni.activity_get_window);
        ClearJniException(env);

        if (window != nullptr) {
            jobject decor = env->CallObjectMethod(window, jni.window_get_decor_view);
            ClearJniException(env);

            if (decor != nullptr) {
                result.decor_height = static_cast<int>(
                    env->CallIntMethod(decor, jni.view_get_height));
                ClearJniException(env);

                if (jni.has_api30) {
                    jobject root_insets = env->CallObjectMethod(decor, jni.view_get_root_insets);
                    ClearJniException(env);

                    if (root_insets != nullptr) {
                        jmethodID top_method =
                            jni.window_insets_get_insets_ignoring_vis != nullptr
                                ? jni.window_insets_get_insets_ignoring_vis
                                : jni.window_insets_get_insets;

                        jobject top_insets = env->CallObjectMethod(root_insets, top_method, jni.top_mask);
                        ClearJniException(env);
                        if (top_insets != nullptr) {
                            result.top = std::max(0, static_cast<int>(env->GetIntField(top_insets, jni.insets_top)));
                        }

                        jobject ime_insets = env->CallObjectMethod(root_insets, jni.window_insets_get_insets, jni.ime_mask);
                        ClearJniException(env);
                        if (ime_insets != nullptr) {
                            result.ime_bottom = std::max(0, static_cast<int>(env->GetIntField(ime_insets, jni.insets_bottom)));
                        }

                        result.valid = true;
                    }
                }

                // Fallback when API < 30 OR when API 30+ root insets stay stale (0) after app switch.
                if (jni.rect_class != nullptr &&
                    jni.view_get_visible_frame != nullptr &&
                    (!result.valid || result.ime_bottom == 0)) {
                    jobject rect = env->NewObject(jni.rect_class, jni.rect_ctor);
                    ClearJniException(env);

                    if (rect != nullptr) {
                        env->CallVoidMethod(decor, jni.view_get_visible_frame, rect);
                        ClearJniException(env);

                        const int r_top    = static_cast<int>(env->GetIntField(rect, jni.rect_top));
                        const int r_bottom = static_cast<int>(env->GetIntField(rect, jni.rect_bottom));

                        if (!result.valid || result.top == 0) {
                            result.top = std::max(0, r_top);
                        }
                        const int bottom_diff = result.decor_height - r_bottom;
                        if (result.decor_height > 0 && bottom_diff > result.decor_height / 6) {
                            result.ime_bottom = std::max(result.ime_bottom, bottom_diff);
                        }
                        result.valid = true;
                    }
                }
            }
        }
    }

    env->PopLocalFrame(nullptr);
    return result;
}

// -----------------------------------------------------------------------------
// Editable Control & Hardware Key Helpers
// -----------------------------------------------------------------------------

bool IsEditableTextElement(const Rml::Element* el) {
    if (el == nullptr || el->HasAttribute("disabled") || el->HasAttribute("readonly")) {
        return false;
    }

    const Rml::String& tag = el->GetTagName();
    if (tag == "textarea") {
        return true;
    }
    if (tag == "input") {
        const Rml::String type = el->GetAttribute<Rml::String>("type", Rml::String("text"));
        return type.empty() ||
               type == "text" ||
               type == "password" ||
               type == "search" ||
               type == "email" ||
               type == "number" ||
               type == "tel" ||
               type == "url";
    }
    return false;
}

Rml::ElementFormControl* GetFocusedTextControl() {
    Rml::Context* ctx = api::rml();
    if (ctx == nullptr) {
        return nullptr;
    }
    Rml::Element* focused = ctx->GetFocusElement();
    if (!IsEditableTextElement(focused)) {
        return nullptr;
    }
    return static_cast<Rml::ElementFormControl*>(focused);
}

bool IsSystemPassThroughKey(SDL_Keycode key) {
    return key == SDLK_VOLUMEUP ||
           key == SDLK_VOLUMEDOWN ||
           key == SDLK_MUTE;
}

// -----------------------------------------------------------------------------
// Independent Android Keyboard & Insets Module (InitPriority = 10, Layer = 1005)
// -----------------------------------------------------------------------------

class KeyboardModule;
KeyboardModule* g_instance = nullptr;

class KeyboardModule final : public api::Module {
public:
    const char* name() const override { return "android_keyboard"; }

    void onInit() override {
        g_instance = this;
        m_paused = false;
        m_keyboard_active = false;
        m_has_input_area = false;
        m_last_insets_poll_ms = 0;
        m_ime_boost_until_ms = 0;
        ResetPendingBackspaces();

        CreateAndroidTextInputProps();
        AttachFocusListeners();

        m_service = KeyboardService{};
        m_service.dismiss = &DismissTrampoline;
        m_service.refresh_insets = &RefreshInsetsTrampoline;

        PollAndroidInsetsNow(true);
        api::provide("keyboard", &m_service);
    }

    bool onEvent(const SDL_Event& event) override {
        SDL_Window* win = api::window();
        Rml::Context* ctx = api::rml();
        if (win == nullptr || ctx == nullptr) {
            return false;
        }

        switch (event.type) {
            case SDL_EVENT_FINGER_DOWN:
                // User touching our window guarantees we are in foreground.
                if (m_paused) {
                    RecoverForeground();
                }
                FlushPendingBackspaces(win);
                return false;

            case SDL_EVENT_TEXT_EDITING:
                return true;

            case SDL_EVENT_TEXT_INPUT: {
                if (m_paused) {
                    RecoverForeground();
                }
                if (GetFocusedTextControl() == nullptr) {
                    return false;
                }
                if (event.text.text == nullptr || event.text.text[0] == '\0') {
                    return true;
                }
                FlushPendingBackspaces(win);
                SDL_Event mutable_ev = event;
                RmlSDL::InputEventHandler(ctx, win, mutable_ev);
                return true;
            }

            case SDL_EVENT_KEY_DOWN: {
                const SDL_Keycode key = event.key.key;

                if (key == SDLK_AC_BACK && !event.key.repeat) {
                    if (IsKeyboardOpen(win)) {
                        DismissKeyboard();
                        return true;
                    }
                    return false;
                }

                if (IsSystemPassThroughKey(key)) {
                    return false;
                }

                Rml::ElementFormControl* control = GetFocusedTextControl();
                if (control == nullptr) {
                    return false;
                }

                if (key == SDLK_BACKSPACE) {
                    if (control->GetValue().empty()) {
                        m_pending_backspaces = 0;
                        return true;
                    }
                    const Uint64 now = SDL_GetTicks();
                    if (m_pending_backspaces == 0 &&
                        (m_last_backspace_ms == 0 ||
                         now - m_last_backspace_ms >= kBackspaceBaseMs)) {
                        m_last_backspace_ms = now;
                        SDL_Event mutable_ev = event;
                        ApplyOneBackspace(win, mutable_ev);
                    } else if (m_pending_backspaces < kMaxPendingBackspaces) {
                        m_pending_backspace_event = event;
                        ++m_pending_backspaces;
                    }
                    return true;
                }

                FlushPendingBackspaces(win);
                SDL_Event mutable_ev = event;
                RmlSDL::InputEventHandler(ctx, win, mutable_ev);
                return true;
            }

            case SDL_EVENT_KEY_UP: {
                const SDL_Keycode key = event.key.key;
                if (key == SDLK_AC_BACK || IsSystemPassThroughKey(key)) {
                    return false;
                }
                if (GetFocusedTextControl() != nullptr) {
                    SDL_Event mutable_ev = event;
                    RmlSDL::InputEventHandler(ctx, win, mutable_ev);
                }
                return false;
            }

            case SDL_EVENT_WINDOW_FOCUS_LOST:
            case SDL_EVENT_WINDOW_HIDDEN:
                ResetPendingBackspaces();
                StopAndroidTextInput(win);
                return false;

            case SDL_EVENT_WINDOW_FOCUS_GAINED:
            case SDL_EVENT_WINDOW_SHOWN:
            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WILL_ENTER_FOREGROUND:
            case SDL_EVENT_DID_ENTER_FOREGROUND:
                RecoverForeground();
                return false;

            default:
                return false;
        }
    }

    void onUpdate(float dt) override {
        if (m_paused) {
            return;
        }

        SDL_Window* win = api::window();
        if (win == nullptr) {
            return;
        }

        if (m_keyboard_active && GetFocusedTextControl() == nullptr) {
            StopAndroidTextInput(win);
        }

        StepSmoothBackspace(win);
        UpdateAndroidInsets(dt);
    }

    void onResize(int /*w*/, int /*h*/, float /*dpi*/) override {
        m_has_input_area = false;
        m_last_insets_poll_ms = 0;
        PollAndroidInsetsNow(true);
    }

    void onPause(bool paused) override {
        m_paused = paused;
        if (paused) {
            ResetPendingBackspaces();
            if (Rml::Context* ctx = api::rml()) {
                if (Rml::Element* focused = ctx->GetFocusElement()) {
                    if (IsEditableTextElement(focused)) {
                        focused->Blur();
                    }
                }
            }
            StopAndroidTextInput(api::window());
            m_service.ime_target = 0.0f;
            m_service.ime_bottom = 0.0f;
            m_service.ime_visible = false;
            m_service.pause_insets_poll = false;
        } else {
            RecoverForeground();
        }
    }

    void onShutdown() override {
        api::removeService("keyboard");
        g_instance = nullptr;

        ResetPendingBackspaces();
        StopAndroidTextInput(api::window());
        DetachFocusListeners();

        if (m_text_input_props != 0) {
            SDL_DestroyProperties(m_text_input_props);
            m_text_input_props = 0;
        }

        ShutdownAndroidInsetsJNI();
    }

    void OnFocusEvent(Rml::Event& event) {
        Rml::Element* target = event.GetTargetElement();
        if (IsEditableTextElement(target)) {
            if (m_paused) {
                RecoverForeground();
            }
            StartAndroidTextInput(api::window(), target);
        }
    }

    void OnBlurEvent(Rml::Event& event) {
        if (!IsEditableTextElement(event.GetTargetElement())) {
            return;
        }
        if (GetFocusedTextControl() == nullptr) {
            StopAndroidTextInput(api::window());
        }
    }

    void OnRootDetached() {
        m_root_element = nullptr;
    }

    void DismissKeyboard() {
        ResetPendingBackspaces();
        if (Rml::Context* ctx = api::rml()) {
            if (Rml::Element* focused = ctx->GetFocusElement()) {
                focused->Blur();
            }
        }
        StopAndroidTextInput(api::window());
    }

    void PollAndroidInsetsNow(bool snap_ime) {
        Rml::Context* ctx = api::rml();
        const float viewport_h = ctx != nullptr
            ? static_cast<float>(ctx->GetDimensions().y)
            : static_cast<float>(api::height());

        if (viewport_h <= kGeometryEpsilon) {
            return;
        }

        const AndroidInsets insets = QueryAndroidInsets();
        if (!insets.valid) {
            return;
        }

        const float scale_y = insets.decor_height > 0
            ? (viewport_h / static_cast<float>(insets.decor_height))
            : 1.0f;

        const float scaled_top = static_cast<float>(insets.top) * scale_y;
        const float scaled_ime = std::max(0.0f, static_cast<float>(insets.ime_bottom) * scale_y);

        if (scaled_top > kGeometryEpsilon) {
            m_service.top_inset = scaled_top;
        }
        m_service.ime_target = scaled_ime;
        m_service.ime_visible = scaled_ime > kGeometryEpsilon;

        if (snap_ime) {
            m_service.ime_bottom = scaled_ime;
        }
    }

private:
    class FocusBridgeListener final : public Rml::EventListener {
    public:
        FocusBridgeListener(KeyboardModule& owner, bool is_focus)
            : m_owner(owner), m_is_focus(is_focus) {}

        void ProcessEvent(Rml::Event& event) override {
            if (m_is_focus) {
                m_owner.OnFocusEvent(event);
            } else {
                m_owner.OnBlurEvent(event);
            }
        }

        void OnDetach(Rml::Element*) override {
            m_owner.OnRootDetached();
        }

    private:
        KeyboardModule& m_owner;
        bool m_is_focus;
    };

    static void DismissTrampoline() {
        if (g_instance != nullptr) {
            g_instance->DismissKeyboard();
        }
    }

    static void RefreshInsetsTrampoline() {
        if (g_instance != nullptr) {
            g_instance->m_paused = false;
            g_instance->m_service.pause_insets_poll = false;
            g_instance->m_last_insets_poll_ms = 0;
            g_instance->m_ime_boost_until_ms = SDL_GetTicks() + kImeOpenPollBoostMs;
            g_instance->PollAndroidInsetsNow(false);
        }
    }

    void RecoverForeground() {
        m_paused = false;
        m_has_input_area = false;
        m_service.pause_insets_poll = false;
        m_last_insets_poll_ms = 0;
        m_ime_boost_until_ms = SDL_GetTicks() + kImeOpenPollBoostMs;
        PollAndroidInsetsNow(false);
    }

    void CreateAndroidTextInputProps() {
        m_text_input_props = SDL_CreateProperties();
        if (m_text_input_props == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Keyboard: SDL_CreateProperties failed: %s", SDL_GetError());
            SDL_ClearError();
            return;
        }

        constexpr Sint64 kTypeClassText         = 0x00000001;
        constexpr Sint64 kTypeTextFlagMultiLine = 0x00020000;
        constexpr Sint64 kTypeTextFlagNoSuggest = 0x00080000;

        const bool ok =
            SDL_SetNumberProperty(m_text_input_props,
                                  SDL_PROP_TEXTINPUT_TYPE_NUMBER,
                                  SDL_TEXTINPUT_TYPE_TEXT) &&
            SDL_SetBooleanProperty(m_text_input_props,
                                   SDL_PROP_TEXTINPUT_AUTOCORRECT_BOOLEAN,
                                   false) &&
            SDL_SetBooleanProperty(m_text_input_props,
                                   SDL_PROP_TEXTINPUT_MULTILINE_BOOLEAN,
                                   true) &&
            SDL_SetNumberProperty(m_text_input_props,
                                  SDL_PROP_TEXTINPUT_ANDROID_INPUTTYPE_NUMBER,
                                  kTypeClassText | kTypeTextFlagMultiLine | kTypeTextFlagNoSuggest);

        if (!ok) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Keyboard: failed to set Android text input props: %s", SDL_GetError());
            SDL_ClearError();
        }
    }

    void AttachFocusListeners() {
        Rml::Context* ctx = api::rml();
        if (ctx == nullptr) {
            return;
        }
        m_root_element = ctx->GetRootElement();
        if (m_root_element == nullptr) {
            return;
        }

        m_focus_listener = std::make_unique<FocusBridgeListener>(*this, true);
        m_blur_listener  = std::make_unique<FocusBridgeListener>(*this, false);

        m_root_element->AddEventListener("focus", m_focus_listener.get(), true);
        m_root_element->AddEventListener("blur", m_blur_listener.get(), true);
    }

    void DetachFocusListeners() {
        if (m_root_element != nullptr) {
            Rml::Element* root = m_root_element;
            m_root_element = nullptr;
            if (m_focus_listener != nullptr) {
                root->RemoveEventListener("focus", m_focus_listener.get(), true);
            }
            if (m_blur_listener != nullptr) {
                root->RemoveEventListener("blur", m_blur_listener.get(), true);
            }
        }
        m_focus_listener.reset();
        m_blur_listener.reset();
    }

    bool IsKeyboardOpen(SDL_Window* win) const {
        return (win != nullptr &&
                (SDL_TextInputActive(win) || SDL_ScreenKeyboardShown(win))) ||
               m_service.ime_visible;
    }

    void StartAndroidTextInput(SDL_Window* win, Rml::Element* el) {
        if (win == nullptr) {
            return;
        }

        if (el != nullptr) {
            const Rml::Vector2f pos  = el->GetAbsoluteOffset(Rml::BoxArea::Border);
            const Rml::Vector2f size = el->GetBox().GetSize(Rml::BoxArea::Border);
            const SDL_Rect area{
                static_cast<int>(std::max(pos.x, 0.0f)),
                static_cast<int>(std::max(pos.y, 0.0f)),
                std::max(1, static_cast<int>(std::ceil(size.x))),
                std::max(1, static_cast<int>(std::ceil(size.y)))
            };

            const bool area_changed =
                !m_has_input_area ||
                area.x != m_last_input_area.x ||
                area.y != m_last_input_area.y ||
                area.w != m_last_input_area.w ||
                area.h != m_last_input_area.h;

            if (area_changed) {
                if (SDL_SetTextInputArea(win, &area, 0)) {
                    m_last_input_area = area;
                    m_has_input_area = true;
                } else {
                    SDL_ClearError();
                }
            }
        }

        if (!SDL_TextInputActive(win) || !SDL_ScreenKeyboardShown(win)) {
            if (SDL_TextInputActive(win)) {
                SDL_StopTextInput(win);
            }
            const bool started = m_text_input_props != 0
                ? SDL_StartTextInputWithProperties(win, m_text_input_props)
                : SDL_StartTextInput(win);
            if (!started) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Keyboard: unable to start text input: %s", SDL_GetError());
                SDL_ClearError();
                return;
            }
        }

        m_keyboard_active = true;
        m_service.pause_insets_poll = false;
        m_last_insets_poll_ms = 0;
        m_ime_boost_until_ms = SDL_GetTicks() + kImeOpenPollBoostMs;
    }

    void StopAndroidTextInput(SDL_Window* win) {
        ResetPendingBackspaces();
        const bool was_active = m_keyboard_active;
        m_keyboard_active = false;
        m_has_input_area = false;

        if (win != nullptr && (was_active || SDL_TextInputActive(win))) {
            if (SDL_TextInputActive(win)) {
                if (!SDL_StopTextInput(win)) {
                    SDL_ClearError();
                }
            }
        }
    }

    void ResetPendingBackspaces() {
        m_pending_backspaces = 0;
        m_last_backspace_ms = 0;
        m_pending_backspace_event = {};
    }

    void ApplyOneBackspace(SDL_Window* win, SDL_Event& event) {
        Rml::Context* ctx = api::rml();
        Rml::ElementFormControl* control = GetFocusedTextControl();
        if (ctx == nullptr || control == nullptr || control->GetValue().empty()) {
            m_pending_backspaces = 0;
            return;
        }

        RmlSDL::InputEventHandler(ctx, win, event);

        control = GetFocusedTextControl();
        if (control == nullptr || control->GetValue().empty()) {
            m_pending_backspaces = 0;
        }
    }

    void FlushPendingBackspaces(SDL_Window* win) {
        while (m_pending_backspaces > 0) {
            --m_pending_backspaces;
            ApplyOneBackspace(win, m_pending_backspace_event);
        }
    }

    void StepSmoothBackspace(SDL_Window* win) {
        if (m_pending_backspaces <= 0) {
            return;
        }

        const Uint64 now = SDL_GetTicks();
        Uint64 interval_ms = kBackspaceBaseMs;
        int chars_per_step = 1;

        if (m_pending_backspaces > 18) {
            interval_ms = kBackspaceFastMs;
            chars_per_step = 2;
        } else if (m_pending_backspaces > 6) {
            interval_ms = kBackspaceFastMs;
        }

        if (now - m_last_backspace_ms < interval_ms) {
            return;
        }

        m_last_backspace_ms = now;
        for (int i = 0; i < chars_per_step && m_pending_backspaces > 0; ++i) {
            --m_pending_backspaces;
            ApplyOneBackspace(win, m_pending_backspace_event);
        }
    }

    void UpdateAndroidInsets(float dt) {
        const Uint64 now_ms = SDL_GetTicks();
        const bool ime_gliding =
            std::fabs(m_service.ime_target - m_service.ime_bottom) > kGeometryEpsilon;
        const bool boost_active = now_ms < m_ime_boost_until_ms;

        if (!m_service.pause_insets_poll || ime_gliding || boost_active) {
            const Uint64 poll_interval =
                (ime_gliding || boost_active) ? kInsetsPollActiveMs : kInsetsPollIdleMs;
            if (m_last_insets_poll_ms == 0 ||
                (now_ms >= m_last_insets_poll_ms &&
                 (now_ms - m_last_insets_poll_ms) >= poll_interval)) {
                m_last_insets_poll_ms = now_ms;
                PollAndroidInsetsNow(false);
            }
        }

        const float diff = m_service.ime_target - m_service.ime_bottom;
        if (std::fabs(diff) <= kGeometryEpsilon) {
            m_service.ime_bottom = m_service.ime_target;
        } else {
            const float alpha = 1.0f - std::exp(-kImeEaseSnappiness * std::max(dt, 0.0f));
            m_service.ime_bottom += diff * alpha;
            if (std::fabs(m_service.ime_target - m_service.ime_bottom) <= kGeometryEpsilon) {
                m_service.ime_bottom = m_service.ime_target;
            }
        }
    }

    KeyboardService m_service{};
    SDL_PropertiesID m_text_input_props = 0;
    SDL_Rect m_last_input_area{};
    bool m_has_input_area = false;
    bool m_keyboard_active = false;
    bool m_paused = false;

    Rml::Element* m_root_element = nullptr;
    std::unique_ptr<FocusBridgeListener> m_focus_listener;
    std::unique_ptr<FocusBridgeListener> m_blur_listener;

    int m_pending_backspaces = 0;
    Uint64 m_last_backspace_ms = 0;
    SDL_Event m_pending_backspace_event{};

    Uint64 m_last_insets_poll_ms = 0;
    Uint64 m_ime_boost_until_ms = 0;
};

} // namespace

REGISTER_MODULE_EX(KeyboardModule, 10, 1005)
