#if !defined(__ANDROID__)
#error "core/keyboard.cpp targets Android."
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

// -----------------------------------------------------------------------------
// Universal Service Contract
// -----------------------------------------------------------------------------

struct KeyboardService {
    float topInset = 0.0f;
    float imeBottom = 0.0f;
    float imeTarget = 0.0f;
    bool visible = false;
    bool pauseInsetsPoll = false;
    void (*show)() = nullptr;
    void (*dismiss)() = nullptr;
};

namespace {

constexpr const char* kServiceName = "keyboard";

constexpr Uint64 kSmoothBackspaceBaseMs = 26;
constexpr Uint64 kSmoothBackspaceFastMs = 16;
constexpr int kMaxPendingBackspaces = 256;
constexpr Uint64 kReopenCooldownMs = 350;

constexpr float kGeometryEpsilon = 0.5f;
constexpr float kImeEaseSnappiness = 22.0f;
constexpr Uint64 kInsetsPollIdleMs = 50;
constexpr Uint64 kInsetsPollActiveImeMs = 16;

// -----------------------------------------------------------------------------
// Text Control Helpers
// -----------------------------------------------------------------------------

Rml::ElementFormControl* AsTextControl(Rml::Element* el) {
    if (el == nullptr) {
        return nullptr;
    }

    const Rml::String& tag = el->GetTagName();

    if (tag == "textarea") {
        return static_cast<Rml::ElementFormControl*>(el);
    }

    if (tag == "input") {
        const Rml::String type =
            el->GetAttribute<Rml::String>("type", "text");

        if (type.empty() ||
            type == "text" ||
            type == "password" ||
            type == "search" ||
            type == "email" ||
            type == "number" ||
            type == "tel" ||
            type == "url") {
            return static_cast<Rml::ElementFormControl*>(el);
        }
    }

    return nullptr;
}

Rml::ElementFormControl* GetFocusedTextControl() {
    Rml::Context* ctx = api::rml();

    return ctx != nullptr
        ? AsTextControl(ctx->GetFocusElement())
        : nullptr;
}

// -----------------------------------------------------------------------------
// Android Live System & IME Insets
// API 30+ WindowInsets + API 26-29 Fallback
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

    bool has_api30 = false;

    jint ime_mask = 0;
    jint top_mask = 0;

    jmethodID window_insets_get_insets = nullptr;
    jmethodID window_insets_get_insets_ignoring_vis = nullptr;

    jfieldID insets_top = nullptr;
    jfieldID insets_bottom = nullptr;

    jclass rect_class = nullptr;
    jmethodID rect_ctor = nullptr;

    jfieldID rect_top = nullptr;
    jfieldID rect_bottom = nullptr;
};

void ClearJniException(JNIEnv* env) {
    if (env != nullptr && env->ExceptionCheck()) {
        env->ExceptionClear();
    }
}

bool InitAndroidInsetsJNI(
    AndroidInsetsJNI& jni,
    JNIEnv* env,
    jobject activity) {

    if (jni.initialized) {
        return jni.available;
    }

    jni.initialized = true;
    jni.sdk_version = SDL_GetAndroidSDKVersion();

    if (env == nullptr || activity == nullptr) {
        return false;
    }

    jclass activity_cls = env->GetObjectClass(activity);
    jclass window_cls = env->FindClass("android/view/Window");
    jclass view_cls = env->FindClass("android/view/View");

    ClearJniException(env);

    if (activity_cls == nullptr ||
        window_cls == nullptr ||
        view_cls == nullptr) {
        return false;
    }

    jni.activity_get_window = env->GetMethodID(
        activity_cls,
        "getWindow",
        "()Landroid/view/Window;");

    jni.window_get_decor_view = env->GetMethodID(
        window_cls,
        "getDecorView",
        "()Landroid/view/View;");

    jni.view_get_height = env->GetMethodID(
        view_cls,
        "getHeight",
        "()I");

    jni.view_get_root_insets = env->GetMethodID(
        view_cls,
        "getRootWindowInsets",
        "()Landroid/view/WindowInsets;");

    jni.view_get_visible_frame = env->GetMethodID(
        view_cls,
        "getWindowVisibleDisplayFrame",
        "(Landroid/graphics/Rect;)V");

    ClearJniException(env);

    if (jni.activity_get_window == nullptr ||
        jni.window_get_decor_view == nullptr ||
        jni.view_get_height == nullptr) {
        return false;
    }

    // API 30+
    if (jni.sdk_version >= 30 &&
        jni.view_get_root_insets != nullptr) {

        jclass wi_cls =
            env->FindClass("android/view/WindowInsets");

        jclass type_cls =
            env->FindClass("android/view/WindowInsets$Type");

        jclass insets_cls =
            env->FindClass("android/graphics/Insets");

        ClearJniException(env);

        if (wi_cls != nullptr &&
            type_cls != nullptr &&
            insets_cls != nullptr) {

            jmethodID m_ime =
                env->GetStaticMethodID(type_cls, "ime", "()I");

            jmethodID m_status =
                env->GetStaticMethodID(type_cls, "statusBars", "()I");

            jmethodID m_cutout =
                env->GetStaticMethodID(type_cls, "displayCutout", "()I");

            jmethodID m_get_insets =
                env->GetMethodID(
                    wi_cls,
                    "getInsets",
                    "(I)Landroid/graphics/Insets;");

            jmethodID m_get_insets_ignoring_vis =
                env->GetMethodID(
                    wi_cls,
                    "getInsetsIgnoringVisibility",
                    "(I)Landroid/graphics/Insets;");

            jfieldID f_top =
                env->GetFieldID(insets_cls, "top", "I");

            jfieldID f_bottom =
                env->GetFieldID(insets_cls, "bottom", "I");

            ClearJniException(env);

            if (m_ime && m_status && m_cutout &&
                m_get_insets && f_top && f_bottom) {

                const jint ime_bit =
                    env->CallStaticIntMethod(type_cls, m_ime);

                const jint status_bit =
                    env->CallStaticIntMethod(type_cls, m_status);

                const jint cutout_bit =
                    env->CallStaticIntMethod(type_cls, m_cutout);

                ClearJniException(env);

                jni.ime_mask = ime_bit;
                jni.top_mask = status_bit | cutout_bit;

                jni.window_insets_get_insets = m_get_insets;

                jni.window_insets_get_insets_ignoring_vis =
                    m_get_insets_ignoring_vis;

                jni.insets_top = f_top;
                jni.insets_bottom = f_bottom;

                jni.has_api30 = true;
            }
        }
    }

    // API 26-29 fallback
    if (!jni.has_api30 &&
        jni.view_get_visible_frame != nullptr) {

        jclass rect_local =
            env->FindClass("android/graphics/Rect");

        ClearJniException(env);

        if (rect_local != nullptr) {

            jni.rect_ctor =
                env->GetMethodID(rect_local, "<init>", "()V");

            jni.rect_top =
                env->GetFieldID(rect_local, "top", "I");

            jni.rect_bottom =
                env->GetFieldID(rect_local, "bottom", "I");

            ClearJniException(env);

            if (jni.rect_ctor &&
                jni.rect_top &&
                jni.rect_bottom) {

                jni.rect_class =
                    static_cast<jclass>(
                        env->NewGlobalRef(rect_local));
            }
        }
    }

    jni.available =
        jni.has_api30 ||
        (jni.rect_class != nullptr);

    return jni.available;
}

AndroidInsets QueryAndroidInsets(AndroidInsetsJNI& jni) {

    AndroidInsets result{};

    JNIEnv* env =
        static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());

    if (env == nullptr) {
        return result;
    }

    if (env->PushLocalFrame(32) < 0) {
        ClearJniException(env);
        return result;
    }

    jobject activity =
        static_cast<jobject>(SDL_GetAndroidActivity());

    if (activity != nullptr &&
        InitAndroidInsetsJNI(jni, env, activity)) {

        jobject window =
            env->CallObjectMethod(
                activity,
                jni.activity_get_window);

        ClearJniException(env);

        if (window != nullptr) {

            jobject decor =
                env->CallObjectMethod(
                    window,
                    jni.window_get_decor_view);

            ClearJniException(env);

            if (decor != nullptr) {

                result.decor_height =
                    static_cast<int>(
                        env->CallIntMethod(
                            decor,
                            jni.view_get_height));

                ClearJniException(env);

                if (jni.has_api30) {

                    jobject root_insets =
                        env->CallObjectMethod(
                            decor,
                            jni.view_get_root_insets);

                    ClearJniException(env);

                    if (root_insets != nullptr) {

                        jmethodID top_method =
                            jni.window_insets_get_insets_ignoring_vis
                                != nullptr
                            ? jni.window_insets_get_insets_ignoring_vis
                            : jni.window_insets_get_insets;

                        jobject top_insets =
                            env->CallObjectMethod(
                                root_insets,
                                top_method,
                                jni.top_mask);

                        ClearJniException(env);

                        if (top_insets != nullptr) {

                            result.top = std::max(
                                0,
                                static_cast<int>(
                                    env->GetIntField(
                                        top_insets,
                                        jni.insets_top)));
                        }

                        jobject ime_insets =
                            env->CallObjectMethod(
                                root_insets,
                                jni.window_insets_get_insets,
                                jni.ime_mask);

                        ClearJniException(env);

                        if (ime_insets != nullptr) {

                            result.ime_bottom = std::max(
                                0,
                                static_cast<int>(
                                    env->GetIntField(
                                        ime_insets,
                                        jni.insets_bottom)));
                        }

                        result.valid = true;
                    }

                } else if (jni.rect_class != nullptr) {

                    jobject rect =
                        env->NewObject(
                            jni.rect_class,
                            jni.rect_ctor);

                    ClearJniException(env);

                    if (rect != nullptr) {

                        env->CallVoidMethod(
                            decor,
                            jni.view_get_visible_frame,
                            rect);

                        ClearJniException(env);

                        const int r_top =
                            static_cast<int>(
                                env->GetIntField(
                                    rect,
                                    jni.rect_top));

                        const int r_bottom =
                            static_cast<int>(
                                env->GetIntField(
                                    rect,
                                    jni.rect_bottom));

                        result.top = std::max(0, r_top);

                        const int bottom_diff =
                            result.decor_height - r_bottom;

                        result.ime_bottom =
                            (result.decor_height > 0 &&
                             bottom_diff > result.decor_height / 6)
                            ? bottom_diff
                            : 0;

                        result.valid = true;
                    }
                }
            }
        }
    }

    env->PopLocalFrame(nullptr);

    return result;
}

void ReleaseAndroidInsetsJNI(AndroidInsetsJNI& jni) {

    if (jni.rect_class != nullptr) {

        if (JNIEnv* env =
                static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())) {

            env->DeleteGlobalRef(jni.rect_class);
            ClearJniException(env);
        }

        jni.rect_class = nullptr;
    }

    jni = AndroidInsetsJNI{};
}

// -----------------------------------------------------------------------------
// Independent Android Keyboard & Insets Module
// -----------------------------------------------------------------------------

class KeyboardModule;
KeyboardModule* g_active_keyboard = nullptr;

class KeyboardModule final : public api::Module {

public:

    const char* name() const override {
        return "keyboard";
    }

    void onInit() override {

        g_active_keyboard = this;

        m_paused = false;
        m_focus_dirty = false;

        m_last_focused = nullptr;
        m_last_start_ms = 0;
        m_last_insets_poll_ms = 0;

        ResetPendingBackspaces();

        m_service = KeyboardService{};

        m_service.show = &ServiceShow;
        m_service.dismiss = &ServiceDismiss;

        CreateImeProperties();

        AttachFocusListeners();
        PollInsetsNow();

        api::provide(kServiceName, &m_service);
    }

    bool onEvent(const SDL_Event& event) override {

        Rml::Context* ctx = api::rml();
        SDL_Window* win = api::window();

        if (ctx == nullptr || win == nullptr) {
            return false;
        }

        switch (event.type) {

            case SDL_EVENT_FINGER_DOWN:

                FlushPendingBackspaces(ctx, win);
                return false;

            case SDL_EVENT_TEXT_EDITING:

                // Patched SDLInputConnection already converts
                // composing text directly into SDL_EVENT_TEXT_INPUT
                // + KEYCODE_DEL.

                return GetFocusedTextControl() != nullptr;

            case SDL_EVENT_TEXT_INPUT: {

                if (GetFocusedTextControl() == nullptr) {
                    return false;
                }

                FlushPendingBackspaces(ctx, win);

                SDL_Event mutable_ev = event;

                RmlSDL::InputEventHandler(
                    ctx,
                    win,
                    mutable_ev);

                return true;
            }

            case SDL_EVENT_KEY_DOWN: {

                if (event.key.key == SDLK_AC_BACK &&
                    !event.key.repeat) {

                    if (IsKeyboardActive(win)) {
                        DismissInternal();
                        return true;
                    }

                    return false;
                }

                if (event.key.key == SDLK_BACKSPACE) {

                    Rml::ElementFormControl* control =
                        GetFocusedTextControl();

                    if (control != nullptr) {

                        if (control->GetValue().empty()) {
                            m_pending_backspaces = 0;
                            return true;
                        }

                        const Uint64 now = SDL_GetTicks();

                        if (m_pending_backspaces == 0 &&
                            (m_last_backspace_ms == 0 ||
                             now - m_last_backspace_ms >=
                                kSmoothBackspaceBaseMs)) {

                            m_last_backspace_ms = now;

                            SDL_Event mutable_ev = event;

                            ApplyOneBackspace(
                                ctx,
                                win,
                                mutable_ev);

                        } else if (
                            m_pending_backspaces <
                            kMaxPendingBackspaces) {

                            m_pending_backspace_event = event;
                            ++m_pending_backspaces;
                        }

                        return true;
                    }
                }

                if (GetFocusedTextControl() != nullptr) {

                    FlushPendingBackspaces(ctx, win);

                    SDL_Event mutable_ev = event;

                    RmlSDL::InputEventHandler(
                        ctx,
                        win,
                        mutable_ev);

                    return true;
                }

                SDL_Event mutable_ev = event;

                RmlSDL::InputEventHandler(
                    ctx,
                    win,
                    mutable_ev);

                return false;
            }

            case SDL_EVENT_KEY_UP: {

                SDL_Event mutable_ev = event;

                RmlSDL::InputEventHandler(
                    ctx,
                    win,
                    mutable_ev);

                return false;
            }

            default:
                return false;
        }
    }

    void onUpdate(float dt) override {

        if (m_paused) {
            return;
        }

        Rml::Context* ctx = api::rml();
        SDL_Window* win = api::window();

        if (ctx != nullptr && win != nullptr) {

            if (m_attached_root == nullptr) {
                AttachFocusListeners();
            }

            SyncFocusState(ctx, win);
            StepSmoothBackspace(ctx, win);
        }

        UpdateAndroidInsets(dt);
    }

    void onResize(int /*w*/, int /*h*/, float /*dpi*/) override {

        // The native input rectangle is reapplied whenever a new
        // Android text-input session is started.

        m_last_insets_poll_ms = 0;
    }

    void onPause(bool paused) override {

        m_paused = paused;

        if (paused) {

            DismissInternal();

            m_service.imeTarget = 0.0f;
            m_service.imeBottom = 0.0f;
            m_service.visible = false;

        } else {

            m_last_insets_poll_ms = 0;
        }
    }

    void onShutdown() override {

        api::removeService(kServiceName);

        g_active_keyboard = nullptr;

        DetachFocusListeners();

        DismissInternal();

        if (m_ime_props != 0) {

            SDL_DestroyProperties(m_ime_props);
            m_ime_props = 0;
        }

        ReleaseAndroidInsetsJNI(m_jni);

        m_last_focused = nullptr;

        m_service = KeyboardService{};
    }

    void OnRmlFocusEvent(Rml::Element* target) {

        if (m_paused) {
            return;
        }

        if (Rml::ElementFormControl* control =
                AsTextControl(target)) {

            m_focus_dirty = false;
            m_last_focused = control;

            if (SDL_Window* win = api::window()) {
                ActivateTextInput(win, false);
            }

        } else {

            m_focus_dirty = true;
        }
    }

    void OnRmlBlurEvent(Rml::Element* target) {

        if (target == m_last_focused ||
            AsTextControl(target) != nullptr) {

            m_focus_dirty = true;
        }
    }

    void OnRootDetached() {
        m_attached_root = nullptr;
    }

private:

    // -------------------------------------------------------------------------
    // Focus Listener
    // -------------------------------------------------------------------------

    class FocusEventListener final : public Rml::EventListener {

    public:

        explicit FocusEventListener(KeyboardModule& owner)
            : m_owner(owner) {}

        void ProcessEvent(Rml::Event& event) override {

            const Rml::String& type = event.GetType();

            if (type == "focus") {

                m_owner.OnRmlFocusEvent(
                    event.GetTargetElement());

            } else if (type == "blur") {

                m_owner.OnRmlBlurEvent(
                    event.GetTargetElement());
            }
        }

        void OnDetach(Rml::Element*) override {
            m_owner.OnRootDetached();
        }

    private:

        KeyboardModule& m_owner;
    };

    // -------------------------------------------------------------------------
    // Service Callbacks
    // -------------------------------------------------------------------------

    static void ServiceShow() {

        if (g_active_keyboard != nullptr) {
            g_active_keyboard->ShowInternal();
        }
    }

    static void ServiceDismiss() {

        if (g_active_keyboard != nullptr) {
            g_active_keyboard->DismissInternal();
        }
    }

    // -------------------------------------------------------------------------
    // Android IME Properties
    // -------------------------------------------------------------------------

    void CreateImeProperties() {

        m_ime_props = SDL_CreateProperties();

        if (m_ime_props == 0) {

            SDL_LogWarn(
                SDL_LOG_CATEGORY_APPLICATION,
                "Keyboard: SDL_CreateProperties failed: %s",
                SDL_GetError());

            SDL_ClearError();

            return;
        }

        constexpr Sint64 kTypeClassText = 0x00000001;
        constexpr Sint64 kTypeTextFlagMultiLine = 0x00020000;
        constexpr Sint64 kTypeTextFlagNoSuggest = 0x00080000;

        const bool ok =

            SDL_SetNumberProperty(
                m_ime_props,
                SDL_PROP_TEXTINPUT_TYPE_NUMBER,
                SDL_TEXTINPUT_TYPE_TEXT) &&

            SDL_SetBooleanProperty(
                m_ime_props,
                SDL_PROP_TEXTINPUT_AUTOCORRECT_BOOLEAN,
                false) &&

            SDL_SetBooleanProperty(
                m_ime_props,
                SDL_PROP_TEXTINPUT_MULTILINE_BOOLEAN,
                true) &&

            SDL_SetNumberProperty(
                m_ime_props,
                SDL_PROP_TEXTINPUT_ANDROID_INPUTTYPE_NUMBER,
                kTypeClassText |
                kTypeTextFlagMultiLine |
                kTypeTextFlagNoSuggest);

        if (!ok) {

            SDL_LogWarn(
                SDL_LOG_CATEGORY_APPLICATION,
                "Keyboard: failed to set Android IME properties: %s",
                SDL_GetError());

            SDL_ClearError();
        }
    }

    // -------------------------------------------------------------------------
    // RmlUi Focus Listener Management
    // -------------------------------------------------------------------------

    void AttachFocusListeners() {

        Rml::Context* ctx = api::rml();

        if (ctx == nullptr) {
            return;
        }

        Rml::Element* root = ctx->GetRootElement();

        if (root == nullptr || root == m_attached_root) {
            return;
        }

        DetachFocusListeners();

        m_attached_root = root;

        m_attached_root->AddEventListener(
            "focus",
            &m_focus_listener,
            true);

        m_attached_root->AddEventListener(
            "blur",
            &m_focus_listener,
            true);
    }

    void DetachFocusListeners() {

        if (m_attached_root != nullptr) {

            Rml::Element* root = m_attached_root;

            m_attached_root = nullptr;

            root->RemoveEventListener(
                "focus",
                &m_focus_listener,
                true);

            root->RemoveEventListener(
                "blur",
                &m_focus_listener,
                true);
        }
    }

    // -------------------------------------------------------------------------
    // Android Native Input View
    //
    // SDL3 Android uses a native SDLDummyEdit for the IME.
    //
    // Keep its text-input rectangle at 1x1 at screen origin.
    // Reapply the rectangle immediately before every new IME session.
    // Do not rely on a cached boolean across focus/reopen/resize cycles.
    // -------------------------------------------------------------------------

    static bool IsKeyboardActive(SDL_Window* win) {

        if (win == nullptr) {
            return false;
        }

        return SDL_TextInputActive(win) ||
               SDL_ScreenKeyboardShown(win);
    }

    void ParkTextInputArea(SDL_Window* win) {

        if (win == nullptr) {
            return;
        }

        const SDL_Rect area{
            0,
            0,
            1,
            1
        };

        if (!SDL_SetTextInputArea(win, &area, 0)) {

            SDL_LogWarn(
                SDL_LOG_CATEGORY_APPLICATION,
                "Keyboard: unable to park native Android input view: %s",
                SDL_GetError());

            SDL_ClearError();
        }
    }

    // -------------------------------------------------------------------------
    // Activate Android Text Input
    // -------------------------------------------------------------------------

    void ActivateTextInput(
        SDL_Window* win,
        bool force_reopen) {

        if (win == nullptr) {
            return;
        }

        const Uint64 now = SDL_GetTicks();

        const bool active =
            SDL_TextInputActive(win);

        const bool shown =
            SDL_ScreenKeyboardShown(win);

        // Reopen only when the previous session is active
        // but the Android soft keyboard is no longer visible.

        if (active &&
            !shown &&
            force_reopen &&
            now >= m_last_start_ms &&
            (now - m_last_start_ms) >= kReopenCooldownMs) {

            SDL_StopTextInput(win);
        }

        // Set the native input rectangle immediately before
        // starting a new session.
        //
        // This ordering matters because SDL3 Android obtains
        // the rectangle when it creates/shows SDLDummyEdit.

        if (!SDL_TextInputActive(win)) {

            ParkTextInputArea(win);

            const bool started =
                m_ime_props != 0
                    ? SDL_StartTextInputWithProperties(
                          win,
                          m_ime_props)
                    : SDL_StartTextInput(win);

            if (started) {

                m_last_start_ms = now;

            } else {

                SDL_LogWarn(
                    SDL_LOG_CATEGORY_APPLICATION,
                    "Keyboard: unable to start text input: %s",
                    SDL_GetError());

                SDL_ClearError();
            }
        }
    }

    // -------------------------------------------------------------------------
    // Deactivate Android Text Input
    // -------------------------------------------------------------------------

    void DeactivateTextInput(SDL_Window* win) {

        ResetPendingBackspaces();

        m_last_focused = nullptr;

        if (win != nullptr) {

            SDL_ClearComposition(win);

            if (SDL_TextInputActive(win)) {

                if (!SDL_StopTextInput(win)) {
                    SDL_ClearError();
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // Show / Dismiss
    // -------------------------------------------------------------------------

    void ShowInternal() {

        SDL_Window* win = api::window();

        Rml::ElementFormControl* control =
            GetFocusedTextControl();

        if (win != nullptr && control != nullptr) {

            m_last_focused = control;
            m_focus_dirty = false;

            ActivateTextInput(win, true);
        }
    }

    void DismissInternal() {

        if (Rml::ElementFormControl* control =
                GetFocusedTextControl()) {

            control->Blur();
        }

        m_focus_dirty = false;

        DeactivateTextInput(api::window());
    }

    // -------------------------------------------------------------------------
    // Synchronize Focus State
    // -------------------------------------------------------------------------

    void SyncFocusState(
        Rml::Context* ctx,
        SDL_Window* win) {

        Rml::ElementFormControl* current =
            AsTextControl(ctx->GetFocusElement());

        if (current != m_last_focused) {

            m_last_focused = current;
            m_focus_dirty = false;

            if (current != nullptr) {

                ActivateTextInput(win, false);

            } else {

                DeactivateTextInput(win);
            }

        } else if (m_focus_dirty) {

            m_focus_dirty = false;

            if (current == nullptr) {
                DeactivateTextInput(win);
            }
        }
    }

    // -------------------------------------------------------------------------
    // Backspace Handling
    // -------------------------------------------------------------------------

    void ResetPendingBackspaces() {

        m_pending_backspaces = 0;
        m_last_backspace_ms = 0;
        m_pending_backspace_event = {};
    }

    void ApplyOneBackspace(
        Rml::Context* ctx,
        SDL_Window* win,
        SDL_Event& event) {

        Rml::ElementFormControl* control =
            GetFocusedTextControl();

        if (control == nullptr ||
            control->GetValue().empty()) {

            m_pending_backspaces = 0;
            return;
        }

        RmlSDL::InputEventHandler(
            ctx,
            win,
            event);

        if (control->GetValue().empty()) {

            m_pending_backspaces = 0;

            SDL_ClearComposition(win);
        }
    }

    void FlushPendingBackspaces(
        Rml::Context* ctx,
        SDL_Window* win) {

        while (m_pending_backspaces > 0) {

            --m_pending_backspaces;

            ApplyOneBackspace(
                ctx,
                win,
                m_pending_backspace_event);
        }
    }

    void StepSmoothBackspace(
        Rml::Context* ctx,
        SDL_Window* win) {

        if (m_pending_backspaces <= 0) {
            return;
        }

        const Uint64 now = SDL_GetTicks();

        Uint64 interval_ms = kSmoothBackspaceBaseMs;

        int chars_per_step = 1;

        if (m_pending_backspaces > 18) {

            interval_ms = kSmoothBackspaceFastMs;
            chars_per_step = 2;

        } else if (m_pending_backspaces > 6) {

            interval_ms = kSmoothBackspaceFastMs;
        }

        if (now - m_last_backspace_ms < interval_ms) {
            return;
        }

        m_last_backspace_ms = now;

        for (int i = 0;
             i < chars_per_step && m_pending_backspaces > 0;
             ++i) {

            --m_pending_backspaces;

            ApplyOneBackspace(
                ctx,
                win,
                m_pending_backspace_event);
        }
    }

    // -------------------------------------------------------------------------
    // Android Insets
    // -------------------------------------------------------------------------

    void PollInsetsNow() {

        const int vh = api::height();

        if (vh <= 0) {
            return;
        }

        const AndroidInsets insets =
            QueryAndroidInsets(m_jni);

        if (!insets.valid) {
            return;
        }

        const float scale_y =
            insets.decor_height > 0
                ? static_cast<float>(vh) /
                  static_cast<float>(insets.decor_height)
                : 1.0f;

        const float scaled_top =
            static_cast<float>(insets.top) * scale_y;

        const float scaled_ime =
            static_cast<float>(insets.ime_bottom) * scale_y;

        if (scaled_top > kGeometryEpsilon) {
            m_service.topInset = scaled_top;
        }

        m_service.imeTarget =
            std::max(0.0f, scaled_ime);
    }

    void UpdateAndroidInsets(float dt) {

        const Uint64 now_ms = SDL_GetTicks();

        const bool ime_gliding =
            std::fabs(
                m_service.imeTarget -
                m_service.imeBottom) > kGeometryEpsilon;

        if (!m_service.pauseInsetsPoll || ime_gliding) {

            const Uint64 interval =
                ime_gliding
                    ? kInsetsPollActiveImeMs
                    : kInsetsPollIdleMs;

            if (m_last_insets_poll_ms == 0 ||
                (now_ms >= m_last_insets_poll_ms &&
                 (now_ms - m_last_insets_poll_ms) >= interval)) {

                m_last_insets_poll_ms = now_ms;

                PollInsetsNow();
            }
        }

        const float diff =
            m_service.imeTarget -
            m_service.imeBottom;

        if (std::fabs(diff) <= kGeometryEpsilon) {

            m_service.imeBottom =
                m_service.imeTarget;

        } else {

            const float alpha =
                1.0f - std::exp(-kImeEaseSnappiness * dt);

            m_service.imeBottom += diff * alpha;

            if (std::fabs(
                    m_service.imeTarget -
                    m_service.imeBottom) <= kGeometryEpsilon) {

                m_service.imeBottom =
                    m_service.imeTarget;
            }
        }

        SDL_Window* win = api::window();

        m_service.visible =
            (m_service.imeTarget > kGeometryEpsilon) ||
            (win != nullptr &&
             SDL_ScreenKeyboardShown(win));
    }

    // -------------------------------------------------------------------------
    // Module State
    // -------------------------------------------------------------------------

    KeyboardService m_service{};

    AndroidInsetsJNI m_jni{};

    FocusEventListener m_focus_listener{*this};

    SDL_PropertiesID m_ime_props = 0;

    Rml::Element* m_attached_root = nullptr;
    Rml::Element* m_last_focused = nullptr;

    bool m_focus_dirty = false;
    bool m_paused = false;

    int m_pending_backspaces = 0;

    Uint64 m_last_backspace_ms = 0;
    Uint64 m_last_start_ms = 0;

    SDL_Event m_pending_backspace_event{};

    Uint64 m_last_insets_poll_ms = 0;
};

} // namespace

REGISTER_MODULE_EX(KeyboardModule, 10, 1005)
