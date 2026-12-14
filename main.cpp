#if !defined(__ANDROID__)
#error "This universal runtime targets Android only."
#endif

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_system.h>

#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <filament/Engine.h>
#include <filament/Renderer.h>
#include <filament/SwapChain.h>

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/EventListener.h>

#include "api.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// -----------------------------------------------------------------------------
// Runtime State (Reset Cleanly on Every Android Activity Entry)
// -----------------------------------------------------------------------------

constexpr int kFallbackWidth       = 1280;
constexpr int kFallbackHeight      = 720;
constexpr Sint32 kSkipRetryWaitMs  = 2;
constexpr Sint32 kNoSurfaceWaitMs  = 8;
constexpr size_t kMaxPendingTasks  = 2048;

std::atomic_bool g_running{true};
std::atomic_bool g_paused{false};
std::atomic_bool g_low_memory{false};
std::atomic_bool g_accept_tasks{false};
std::atomic_bool g_swapchain_active{false};
std::atomic_bool g_surface_busy{false};
std::atomic_bool g_surface_dirty{true};
std::atomic_bool g_teardown_complete{false};

std::thread::id g_main_thread_id{};
std::mutex g_pause_mutex;
std::condition_variable g_pause_cv;

SDL_Window* g_window = nullptr;
ANativeWindow* g_held_native_window = nullptr;

filament::Engine* g_engine = nullptr;
filament::SwapChain* g_swap_chain = nullptr;
filament::Renderer* g_renderer = nullptr;
Rml::Context* g_rml = nullptr;

int g_width = kFallbackWidth;
int g_height = kFallbackHeight;
float g_dpi = 1.0f;
float g_fps = 60.0f;
float g_refresh_rate = 60.0f;
bool g_pause_notified = false;
bool g_resume_reset = false;
int g_dispatch_depth = 0;

std::vector<api::ModuleEntry*> g_init_order;
std::vector<api::ModuleEntry*> g_render_order;

inline void AssertMainThread(const char* fn_name) {
#if !defined(NDEBUG)
    if (g_main_thread_id != std::thread::id{} &&
        std::this_thread::get_id() != g_main_thread_id) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Core: '%s' must be called on the main thread.", fn_name);
        SDL_assert(false && "Filament/RmlUi API called off main thread");
    }
#else
    (void)fn_name;
#endif
}

inline void PushWakeEvent() {
    SDL_Event wake{};
    wake.type = SDL_EVENT_USER;
    SDL_PushEvent(&wake);
}

// -----------------------------------------------------------------------------
// Service Locator Storage
// -----------------------------------------------------------------------------

std::mutex& ServiceMutex() {
    static std::mutex m;
    return m;
}

std::unordered_map<std::string, void*>& Services() {
    static std::unordered_map<std::string, void*> map;
    return map;
}

// -----------------------------------------------------------------------------
// Thread-Safe Main-Thread Task Queue (Bounded, Double-Buffered, Zero Deadlock)
// -----------------------------------------------------------------------------

std::mutex& TaskMutex() {
    static std::mutex m;
    return m;
}

std::vector<api::TaskFn>& PendingTasks() {
    static std::vector<api::TaskFn> queue;
    return queue;
}

void DrainTasks() {
    std::vector<api::TaskFn> batch;
    {
        std::lock_guard lock(TaskMutex());
        if (PendingTasks().empty()) {
            return;
        }
        batch.swap(PendingTasks());
    }

    for (auto& task : batch) {
        if (!g_running.load(std::memory_order_acquire)) {
            break;
        }
        if (!task) {
            continue;
        }
        try {
            task();
        } catch (const std::exception& e) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: posted task threw: %s", e.what());
        } catch (...) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: posted task threw unknown exception.");
        }
    }
}

void ClearTasks() {
    std::lock_guard lock(TaskMutex());
    PendingTasks().clear();
}

// -----------------------------------------------------------------------------
// Re-Entrancy Safe RmlUi Event Listeners (Deferred Deletion)
// -----------------------------------------------------------------------------

struct DispatchGuard {
    DispatchGuard()  { ++g_dispatch_depth; }
    ~DispatchGuard() { --g_dispatch_depth; }
};

struct FnListener final : Rml::EventListener {
    api::Handle handle = 0;
    Rml::Element* target = nullptr;
    std::string eventName;
    api::EventFn fn;
    bool dead = false;

    void ProcessEvent(Rml::Event& event) override {
        if (dead || !fn) {
            return;
        }
        DispatchGuard guard;
        try {
            auto cb = fn;
            cb(event);
        } catch (const std::exception& e) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: UI listener '%s' threw: %s",
                         eventName.c_str(), e.what());
        } catch (...) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: UI listener '%s' threw unknown exception.",
                         eventName.c_str());
        }
    }

    void OnDetach(Rml::Element*) override {
        target = nullptr;
        fn = nullptr;
        dead = true;
    }
};

std::vector<std::unique_ptr<FnListener>>& Listeners() {
    static std::vector<std::unique_ptr<FnListener>> list;
    return list;
}

// Monotonic across Android Activity re-entries to prevent stale handle collisions
api::Handle g_next_handle = 1;

void PruneDeadListeners() {
    if (g_dispatch_depth > 0) {
        return;
    }
    auto& list = Listeners();
    std::erase_if(list, [](const std::unique_ptr<FnListener>& l) {
        return !l || l->dead;
    });
}

void ClearAllListeners() {
    auto& list = Listeners();
    for (size_t i = 0; i < list.size(); ++i) {
        auto& l = list[i];
        if (!l) {
            continue;
        }
        l->dead = true;
        l->fn = nullptr;
        if (l->target != nullptr) {
            Rml::Element* t = l->target;
            l->target = nullptr;
            t->RemoveEventListener(l->eventName, l.get());
        }
    }
    if (g_dispatch_depth == 0) {
        list.clear();
    }
}

// -----------------------------------------------------------------------------
// Android Live Surface (Refcounted ANativeWindow) & Filament SwapChain
// -----------------------------------------------------------------------------

ANativeWindow* AcquireLiveNativeWindow() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (env == nullptr || activity == nullptr) {
        return nullptr;
    }

    ANativeWindow* win = nullptr;
    jclass actCls = env->GetObjectClass(activity);
    jmethodID getSurf = actCls != nullptr
        ? env->GetStaticMethodID(actCls, "getNativeSurface", "()Landroid/view/Surface;")
        : nullptr;

    jobject surface = nullptr;
    if (getSurf != nullptr) {
        surface = env->CallStaticObjectMethod(actCls, getSurf);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        surface = nullptr;
    }

    if (surface != nullptr) {
        bool valid = true;
        jclass surfCls = env->GetObjectClass(surface);
        jmethodID isValid = surfCls != nullptr
            ? env->GetMethodID(surfCls, "isValid", "()Z")
            : nullptr;

        if (isValid != nullptr) {
            valid = (env->CallBooleanMethod(surface, isValid) == JNI_TRUE);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                valid = false;
            }
        }
        if (surfCls != nullptr) {
            env->DeleteLocalRef(surfCls);
        }
        if (valid) {
            win = ANativeWindow_fromSurface(env, surface);
            if (win != nullptr &&
                (ANativeWindow_getWidth(win) <= 0 || ANativeWindow_getHeight(win) <= 0)) {
                ANativeWindow_release(win);
                win = nullptr;
            }
        }
        env->DeleteLocalRef(surface);
    }

    if (actCls != nullptr) {
        env->DeleteLocalRef(actCls);
    }
    env->DeleteLocalRef(activity);
    return win;
}

void UpdateDisplayRefreshRate(bool force = false) {
    if (g_window == nullptr || g_renderer == nullptr) {
        return;
    }

    float hz = 60.0f;
    const SDL_DisplayID displayId = SDL_GetDisplayForWindow(g_window);
    if (displayId != 0) {
        if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(displayId)) {
            if (mode->refresh_rate >= 30.0f && mode->refresh_rate <= 240.0f) {
                hz = mode->refresh_rate;
            }
        }
    }

    if (force || hz != g_refresh_rate) {
        g_refresh_rate = hz;
        if (force) {
            g_fps = hz;
        }
        filament::Renderer::DisplayInfo displayInfo{};
        displayInfo.refreshRate = g_refresh_rate;
        g_renderer->setDisplayInfo(displayInfo);
    }
}

void DestroySwapChain() {
    if (g_engine != nullptr && g_swap_chain != nullptr) {
        g_engine->destroy(g_swap_chain);
        g_engine->flushAndWait();
        g_swap_chain = nullptr;
    }
    if (g_held_native_window != nullptr) {
        ANativeWindow_release(g_held_native_window);
        g_held_native_window = nullptr;
    }
    {
        std::lock_guard lock(g_pause_mutex);
        g_swapchain_active.store(false, std::memory_order_release);
    }
    g_pause_cv.notify_all();
}

bool EnsureSwapChain() {
    if (g_engine == nullptr) {
        return false;
    }

    {
        std::lock_guard lock(g_pause_mutex);
        if (g_paused.load(std::memory_order_acquire)) {
            return false;
        }
        if (g_swap_chain != nullptr && !g_surface_dirty.load(std::memory_order_acquire)) {
            return true;
        }
        g_surface_busy.store(true, std::memory_order_release);
    }

    auto finishBusy = []() {
        std::lock_guard lock(g_pause_mutex);
        g_surface_busy.store(false, std::memory_order_release);
        g_pause_cv.notify_all();
    };

    ANativeWindow* fresh = AcquireLiveNativeWindow();
    if (fresh == nullptr) {
        finishBusy();
        return false;
    }

    if (g_swap_chain != nullptr && fresh == g_held_native_window) {
        ANativeWindow_release(fresh);
        g_surface_dirty.store(false, std::memory_order_release);
        finishBusy();
        if (g_paused.load(std::memory_order_acquire)) {
            DestroySwapChain();
            return false;
        }
        return true;
    }

    DestroySwapChain();

    if (g_paused.load(std::memory_order_acquire)) {
        ANativeWindow_release(fresh);
        finishBusy();
        return false;
    }

    g_swap_chain = g_engine->createSwapChain(fresh);
    if (g_swap_chain == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: Filament createSwapChain failed.");
        ANativeWindow_release(fresh);
        finishBusy();
        return false;
    }

    g_held_native_window = fresh;
    g_surface_dirty.store(false, std::memory_order_release);
    {
        std::lock_guard lock(g_pause_mutex);
        g_swapchain_active.store(true, std::memory_order_release);
        g_surface_busy.store(false, std::memory_order_release);
    }

    if (g_paused.load(std::memory_order_acquire)) {
        DestroySwapChain();
        return false;
    }

    g_pause_cv.notify_all();
    return true;
}

// -----------------------------------------------------------------------------
// Android UI-Thread Event Watch (Synchronously Tears Down SwapChain Before Surface Destroy)
// -----------------------------------------------------------------------------

bool SDLCALL AndroidLifecycleWatch(void*, SDL_Event* event) {
    if (event == nullptr) {
        return true;
    }

    switch (event->type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
            if (std::this_thread::get_id() == g_main_thread_id) {
                g_paused.store(true, std::memory_order_release);
                g_surface_dirty.store(true, std::memory_order_release);
                DestroySwapChain();
            } else {
                std::unique_lock lock(g_pause_mutex);
                g_paused.store(true, std::memory_order_release);
                g_surface_dirty.store(true, std::memory_order_release);

                const bool needWait =
                    g_swapchain_active.load(std::memory_order_acquire) ||
                    g_surface_busy.load(std::memory_order_acquire);

                if (needWait) {
                    lock.unlock();
                    PushWakeEvent();
                    lock.lock();

                    g_pause_cv.wait_for(lock, std::chrono::milliseconds(500), [] {
                        return (!g_swapchain_active.load(std::memory_order_acquire) &&
                                !g_surface_busy.load(std::memory_order_acquire)) ||
                               g_teardown_complete.load(std::memory_order_acquire);
                    });
                }
            }
            break;

        case SDL_EVENT_WILL_ENTER_FOREGROUND:
            g_paused.store(true, std::memory_order_release);
            g_surface_dirty.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_DID_ENTER_FOREGROUND:
            g_surface_dirty.store(true, std::memory_order_release);
            g_paused.store(false, std::memory_order_release);
            break;

        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            g_surface_dirty.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_LOW_MEMORY:
            g_low_memory.store(true, std::memory_order_release);
            // Wake main thread immediately even if sleeping in background pause
            PushWakeEvent();
            break;

        case SDL_EVENT_TERMINATING:
            g_running.store(false, std::memory_order_release);
            g_pause_cv.notify_all();
            PushWakeEvent();
            if (std::this_thread::get_id() != g_main_thread_id) {
                std::unique_lock lock(g_pause_mutex);
                g_pause_cv.wait_for(lock, std::chrono::milliseconds(1000), [] {
                    return g_teardown_complete.load(std::memory_order_acquire);
                });
            }
            break;

        default:
            break;
    }
    return true;
}

bool InitFilament() {
    g_engine = filament::Engine::create(filament::Engine::Backend::OPENGL);
    if (g_engine == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: Filament Engine::create failed.");
        return false;
    }

    g_renderer = g_engine->createRenderer();
    if (g_renderer == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: Filament createRenderer failed.");
        return false;
    }

    UpdateDisplayRefreshRate(true);

    filament::Renderer::FrameRateOptions frameOpts{};
    frameOpts.interval = 1;
    frameOpts.headRoomRatio = 0.0f;
    frameOpts.history = 15;
    g_renderer->setFrameRateOptions(frameOpts);

    filament::Renderer::ClearOptions clearOpts{};
    clearOpts.clearColor = {0.0f, 0.0f, 0.0f, 1.0f};
    clearOpts.clear = true;
    clearOpts.discard = true;
    g_renderer->setClearOptions(clearOpts);

    // Best-effort initial SwapChain; if Surface isn't ready yet, main loop creates it automatically
    (void)EnsureSwapChain();
    return true;
}

void ShutdownFilament() {
    if (g_engine == nullptr) {
        return;
    }
    if (g_renderer != nullptr) {
        g_engine->destroy(g_renderer);
        g_renderer = nullptr;
    }
    DestroySwapChain();
    filament::Engine::destroy(&g_engine);
    g_engine = nullptr;
}

// -----------------------------------------------------------------------------
// Module Ordering & Safe Dispatch
// -----------------------------------------------------------------------------

void BuildModuleOrders() {
    api::Registry::frozen().store(true, std::memory_order_release);

    auto& entries = api::Registry::all();
    g_init_order.clear();
    g_render_order.clear();
    g_init_order.reserve(entries.size());
    g_render_order.reserve(entries.size());

    for (api::ModuleEntry& e : entries) {
        e.initialized = false;
        if (e.module != nullptr) {
            g_init_order.push_back(&e);
            g_render_order.push_back(&e);
        }
    }

    std::stable_sort(g_init_order.begin(), g_init_order.end(),
        [](const api::ModuleEntry* a, const api::ModuleEntry* b) {
            return a->initPriority < b->initPriority;
        });

    std::stable_sort(g_render_order.begin(), g_render_order.end(),
        [](const api::ModuleEntry* a, const api::ModuleEntry* b) {
            return a->renderLayer < b->renderLayer;
        });
}

void InitModules() {
    for (api::ModuleEntry* e : g_init_order) {
        if (e->initialized) {
            continue;
        }
        try {
            e->module->onInit();
            e->initialized = true;
        } catch (const std::exception& ex) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onInit threw: %s", e->module->name(), ex.what());
        } catch (...) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onInit threw unknown exception.", e->module->name());
        }
    }
}

void NotifyPause(bool paused) {
    if (paused) {
        for (auto it = g_init_order.rbegin(); it != g_init_order.rend(); ++it) {
            api::ModuleEntry* e = *it;
            if (!e->initialized) {
                continue;
            }
            try {
                e->module->onPause(true);
            } catch (const std::exception& ex) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Core: '%s' onPause(true) threw: %s", e->module->name(), ex.what());
            } catch (...) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Core: '%s' onPause(true) threw unknown exception.", e->module->name());
            }
        }
    } else {
        for (api::ModuleEntry* e : g_init_order) {
            if (!e->initialized) {
                continue;
            }
            try {
                e->module->onPause(false);
            } catch (const std::exception& ex) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Core: '%s' onPause(false) threw: %s", e->module->name(), ex.what());
            } catch (...) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Core: '%s' onPause(false) threw unknown exception.", e->module->name());
            }
        }
    }
}

void NotifyLowMemory() {
    for (auto it = g_init_order.rbegin(); it != g_init_order.rend(); ++it) {
        api::ModuleEntry* e = *it;
        if (!e->initialized) {
            continue;
        }
        try {
            e->module->onLowMemory();
        } catch (const std::exception& ex) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onLowMemory threw: %s", e->module->name(), ex.what());
        } catch (...) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onLowMemory threw unknown exception.", e->module->name());
        }
    }
}

void NotifyResize(int w, int h, float dpi) {
    for (api::ModuleEntry* e : g_init_order) {
        if (!e->initialized) {
            continue;
        }
        try {
            e->module->onResize(w, h, dpi);
        } catch (const std::exception& ex) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onResize threw: %s", e->module->name(), ex.what());
        } catch (...) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onResize threw unknown exception.", e->module->name());
        }
    }
}

bool IsNonConsumableEvent(Uint32 type) {
    if (type >= SDL_EVENT_WINDOW_FIRST && type <= SDL_EVENT_WINDOW_LAST) {
        return true;
    }
    switch (type) {
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
        case SDL_EVENT_MOUSE_BUTTON_UP:
        case SDL_EVENT_KEY_UP:
            return true;
        default:
            return false;
    }
}

bool DispatchEvent(const SDL_Event& event) {
    const bool allowConsume = !IsNonConsumableEvent(event.type);

    for (auto it = g_render_order.rbegin(); it != g_render_order.rend(); ++it) {
        api::ModuleEntry* e = *it;
        if (!e->initialized) {
            continue;
        }
        try {
            if (e->module->onEvent(event) && allowConsume) {
                return true;
            }
        } catch (const std::exception& ex) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onEvent threw: %s", e->module->name(), ex.what());
        } catch (...) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onEvent threw unknown exception.", e->module->name());
        }
    }
    return false;
}

void UpdateModules(float dt) {
    for (api::ModuleEntry* e : g_init_order) {
        if (!e->initialized) {
            continue;
        }
        try {
            e->module->onUpdate(dt);
        } catch (const std::exception& ex) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onUpdate threw: %s", e->module->name(), ex.what());
        } catch (...) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onUpdate threw unknown exception.", e->module->name());
        }
    }
}

void RenderModules() {
    for (api::ModuleEntry* e : g_render_order) {
        if (!e->initialized) {
            continue;
        }
        try {
            e->module->onRender(g_renderer);
        } catch (const std::exception& ex) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onRender threw: %s", e->module->name(), ex.what());
        } catch (...) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onRender threw unknown exception.", e->module->name());
        }
    }
}

void ShutdownModules() {
    for (auto it = g_init_order.rbegin(); it != g_init_order.rend(); ++it) {
        api::ModuleEntry* e = *it;
        if (!e->initialized) {
            continue;
        }
        e->initialized = false;
        try {
            e->module->onShutdown();
        } catch (const std::exception& ex) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onShutdown threw: %s", e->module->name(), ex.what());
        } catch (...) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' onShutdown threw unknown exception.", e->module->name());
        }
    }
    g_init_order.clear();
    g_render_order.clear();
}

void HandleLifecycleEvent(const SDL_Event& event) {
    switch (event.type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
        case SDL_EVENT_WILL_ENTER_FOREGROUND:
            g_paused.store(true, std::memory_order_release);
            g_surface_dirty.store(true, std::memory_order_release);
            g_resume_reset = true;
            DestroySwapChain();
            if (!g_pause_notified) {
                g_pause_notified = true;
                NotifyPause(true);
            }
            break;

        case SDL_EVENT_DID_ENTER_FOREGROUND:
            g_surface_dirty.store(true, std::memory_order_release);
            g_paused.store(false, std::memory_order_release);
            g_resume_reset = true;
            UpdateDisplayRefreshRate();
            if (g_pause_notified) {
                g_pause_notified = false;
                NotifyPause(false);
            }
            break;

        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            g_surface_dirty.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            UpdateDisplayRefreshRate();
            break;

        case SDL_EVENT_RENDER_DEVICE_RESET:
        case SDL_EVENT_RENDER_DEVICE_LOST:
            SDL_Log("Core: graphics surface reset; rebuilding SwapChain.");
            g_surface_dirty.store(true, std::memory_order_release);
            g_resume_reset = true;
            DestroySwapChain();
            break;

        case SDL_EVENT_LOW_MEMORY:
            g_low_memory.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_TERMINATING:
            if (!g_pause_notified) {
                g_pause_notified = true;
                NotifyPause(true);
            }
            g_running.store(false, std::memory_order_release);
            break;

        default:
            break;
    }
}

void HandleForegroundEvent(const SDL_Event& event) {
    HandleLifecycleEvent(event);

    if (event.type == SDL_EVENT_QUIT) {
        g_running.store(false, std::memory_order_release);
        return;
    }
    if (!g_running.load(std::memory_order_acquire)) {
        return;
    }

    const bool consumed = DispatchEvent(event);

    if (!consumed &&
        event.type == SDL_EVENT_KEY_DOWN &&
        event.key.key == SDLK_AC_BACK &&
        !event.key.repeat) {
        if (!SDL_MinimizeWindow(g_window)) {
            g_running.store(false, std::memory_order_release);
        }
    }
}

void ProcessPendingLowMemory() {
    if (g_low_memory.exchange(false, std::memory_order_acq_rel)) {
        SDL_Log("Core: Android low-memory event; notifying modules.");
        NotifyLowMemory();
    }
}

} // namespace

// -----------------------------------------------------------------------------
// Public api:: Implementation
// -----------------------------------------------------------------------------

namespace api {

SDL_Window* window()           { return g_window; }
filament::Engine* engine()     { AssertMainThread("api::engine"); return g_engine; }
filament::Renderer* renderer() { AssertMainThread("api::renderer"); return g_renderer; }
Rml::Context* rml()            { AssertMainThread("api::rml"); return g_rml; }

void setRml(Rml::Context* ctx) {
    AssertMainThread("api::setRml");
    if (ctx != g_rml) {
        ClearAllListeners();
        g_rml = ctx;
    }
}

int width()         { return g_width; }
int height()        { return g_height; }
float dpi()         { return g_dpi; }
float fps()         { return g_fps; }
float refreshRate() { return g_refresh_rate; }
bool running()      { return g_running.load(std::memory_order_acquire); }

void quit() {
    if (g_running.exchange(false, std::memory_order_acq_rel)) {
        g_pause_cv.notify_all();
        PushWakeEvent();
    }
}

Rml::Element* el(const char* id) {
    AssertMainThread("api::el");
    if (g_rml == nullptr || id == nullptr || id[0] == '\0') {
        return nullptr;
    }
    const int count = g_rml->GetNumDocuments();
    for (int i = count - 1; i >= 0; --i) {
        if (Rml::ElementDocument* doc = g_rml->GetDocument(i)) {
            if (Rml::Element* found = doc->GetElementById(id)) {
                return found;
            }
        }
    }
    return nullptr;
}

Handle on(Rml::Element* element, const char* event, EventFn fn) {
    AssertMainThread("api::on");
    if (g_rml == nullptr || element == nullptr || event == nullptr || event[0] == '\0' || !fn) {
        return 0;
    }
    auto listener = std::make_unique<FnListener>();
    listener->handle = g_next_handle++;
    listener->target = element;
    listener->eventName = event;
    listener->fn = std::move(fn);

    const Handle h = listener->handle;
    element->AddEventListener(listener->eventName, listener.get());
    Listeners().push_back(std::move(listener));
    return h;
}

Handle on(const char* id, const char* event, EventFn fn) {
    return on(el(id), event, std::move(fn));
}

void off(Handle handle) {
    AssertMainThread("api::off");
    if (handle == 0) {
        return;
    }
    for (auto& l : Listeners()) {
        if (l && l->handle == handle && !l->dead) {
            l->dead = true;
            l->fn = nullptr;
            if (l->target != nullptr) {
                Rml::Element* t = l->target;
                l->target = nullptr;
                t->RemoveEventListener(l->eventName, l.get());
            }
            break;
        }
    }
}

bool provideRaw(const char* name, void* ptr) {
    if (name == nullptr || name[0] == '\0') {
        return false;
    }
    std::lock_guard lock(ServiceMutex());
    Services()[name] = ptr;
    return true;
}

void* getRaw(const char* name) {
    if (name == nullptr || name[0] == '\0') {
        return nullptr;
    }
    std::lock_guard lock(ServiceMutex());
    const auto it = Services().find(name);
    return it != Services().end() ? it->second : nullptr;
}

void removeService(const char* name) {
    if (name == nullptr || name[0] == '\0') {
        return;
    }
    std::lock_guard lock(ServiceMutex());
    Services().erase(name);
}

bool post(TaskFn fn) {
    if (!fn || !g_accept_tasks.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard lock(TaskMutex());
    if (!g_accept_tasks.load(std::memory_order_acquire)) {
        return false;
    }
    if (PendingTasks().size() >= kMaxPendingTasks) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Core: task queue full (%zu); dropping task.", kMaxPendingTasks);
        return false;
    }
    PendingTasks().push_back(std::move(fn));
    return true;
}

} // namespace api

// -----------------------------------------------------------------------------
// Android Entry Point (SDL3 + Filament OpenGL ES Microkernel)
// -----------------------------------------------------------------------------

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    g_main_thread_id = std::this_thread::get_id();

    // Clean reset for Android Activity re-entry within the same process
    g_running.store(true, std::memory_order_relaxed);
    g_paused.store(false, std::memory_order_relaxed);
    g_low_memory.store(false, std::memory_order_relaxed);
    g_accept_tasks.store(false, std::memory_order_relaxed);
    g_swapchain_active.store(false, std::memory_order_relaxed);
    g_surface_busy.store(false, std::memory_order_relaxed);
    g_surface_dirty.store(true, std::memory_order_relaxed);
    g_teardown_complete.store(false, std::memory_order_release);

    g_window = nullptr;
    g_held_native_window = nullptr;
    g_engine = nullptr;
    g_swap_chain = nullptr;
    g_renderer = nullptr;
    g_rml = nullptr;

    g_width = kFallbackWidth;
    g_height = kFallbackHeight;
    g_dpi = 1.0f;
    g_fps = 60.0f;
    g_refresh_rate = 60.0f;
    g_pause_notified = false;
    g_resume_reset = false;
    g_dispatch_depth = 0;

    SDL_SetLogPriority(SDL_LOG_CATEGORY_APPLICATION, SDL_LOG_PRIORITY_INFO);

    // Crucial: keep main thread unblocked during Android pause so we can
    // destroy Filament's SwapChain BEFORE Android tears down the Surface.
    SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: SDL_Init failed: %s", SDL_GetError());
        return 1;
    }

    SDL_AddEventWatch(AndroidLifecycleWatch, nullptr);

    // Raw Android window (NO SDL_WINDOW_OPENGL: Filament owns EGL/GLES exclusively)
    SDL_PropertiesID props = SDL_CreateProperties();
    if (props == 0) {
        SDL_RemoveEventWatch(AndroidLifecycleWatch, nullptr);
        SDL_Quit();
        return 2;
    }

    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Ultron");
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, g_width);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, g_height);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);

    g_window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);

    if (g_window == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: window failed: %s", SDL_GetError());
        SDL_RemoveEventWatch(AndroidLifecycleWatch, nullptr);
        SDL_Quit();
        return 3;
    }

    int pxW = 0, pxH = 0;
    if (SDL_GetWindowSizeInPixels(g_window, &pxW, &pxH) && pxW > 0 && pxH > 0) {
        g_width = pxW;
        g_height = pxH;
    }
    const float initScale = SDL_GetWindowDisplayScale(g_window);
    g_dpi = initScale > 0.0f ? initScale : 1.0f;

    int exitCode = 0;

    if (!InitFilament()) {
        exitCode = 4;
    } else {
        g_accept_tasks.store(true, std::memory_order_release);
        BuildModuleOrders();
        InitModules();
        NotifyResize(g_width, g_height, g_dpi);

        const Uint64 perfFreq = SDL_GetPerformanceFrequency();
        const double invFreq = perfFreq > 0 ? (1.0 / static_cast<double>(perfFreq)) : 0.001;

        Uint64 lastUpdateCounter = SDL_GetPerformanceCounter();
        Uint64 lastPresentCounter = lastUpdateCounter;
        bool pendingRender = false;

        while (g_running.load(std::memory_order_acquire)) {
            if (g_paused.load(std::memory_order_acquire)) {
                DestroySwapChain();
                pendingRender = false;
                g_resume_reset = true;
                if (!g_pause_notified) {
                    g_pause_notified = true;
                    NotifyPause(true);
                }
                ProcessPendingLowMemory();

                SDL_Event ev{};
                if (SDL_WaitEvent(&ev)) {
                    HandleLifecycleEvent(ev);
                    if (ev.type == SDL_EVENT_QUIT || !g_running.load(std::memory_order_acquire)) {
                        g_running.store(false, std::memory_order_release);
                        break;
                    }
                    (void)DispatchEvent(ev);
                    ProcessPendingLowMemory();
                } else {
                    SDL_Delay(16);
                }
                continue;
            }

            // 1. Drain all pending input & lifecycle events
            SDL_Event ev{};
            while (SDL_PollEvent(&ev)) {
                HandleForegroundEvent(ev);
                if (!g_running.load(std::memory_order_acquire)) {
                    break;
                }
            }

            if (!g_running.load(std::memory_order_acquire)) {
                break;
            }

            ProcessPendingLowMemory();
            DrainTasks();
            PruneDeadListeners();

            if (!g_running.load(std::memory_order_acquire)) {
                break;
            }
            if (g_paused.load(std::memory_order_acquire)) {
                DestroySwapChain();
                pendingRender = false;
                g_resume_reset = true;
                continue;
            }

            // Guarantee fresh update and clean dt after any pause/surface reset
            if (g_resume_reset) {
                g_resume_reset = false;
                pendingRender = false;
                lastUpdateCounter = SDL_GetPerformanceCounter();
                lastPresentCounter = lastUpdateCounter;
            }

            // 2. Check window / DPI / display changes
            int newW = 0, newH = 0;
            bool metricsChanged = false;
            if (SDL_GetWindowSizeInPixels(g_window, &newW, &newH) &&
                newW > 0 && newH > 0 &&
                (newW != g_width || newH != g_height)) {
                g_width = newW;
                g_height = newH;
                metricsChanged = true;
            }
            const float newScale = SDL_GetWindowDisplayScale(g_window);
            if (newScale > 0.0f && newScale != g_dpi) {
                g_dpi = newScale;
                metricsChanged = true;
            }
            if (metricsChanged) {
                UpdateDisplayRefreshRate();
                NotifyResize(g_width, g_height, g_dpi);
                pendingRender = false;
            }

            // 3. Run module updates & UI prep strictly once per presented frame
            if (!pendingRender) {
                const Uint64 nowCounter = SDL_GetPerformanceCounter();
                const double rawDt = nowCounter >= lastUpdateCounter
                    ? static_cast<double>(nowCounter - lastUpdateCounter) * invFreq
                    : 0.0;
                lastUpdateCounter = nowCounter;

                const float dt = static_cast<float>(std::clamp(rawDt, 0.0, 0.05));
                UpdateModules(dt);
                pendingRender = true;
            }

            // 4. Submit synchronized frame to Filament (hardware VSync paced)
            if (!EnsureSwapChain()) {
                SDL_Event waitEv{};
                if (SDL_WaitEventTimeout(&waitEv, kNoSurfaceWaitMs)) {
                    HandleForegroundEvent(waitEv);
                }
            } else if (g_renderer->beginFrame(g_swap_chain)) {
                RenderModules();
                g_renderer->endFrame();
                pendingRender = false;

                const Uint64 presentCounter = SDL_GetPerformanceCounter();
                const double presentDt = presentCounter > lastPresentCounter
                    ? static_cast<double>(presentCounter - lastPresentCounter) * invFreq
                    : 0.0;
                lastPresentCounter = presentCounter;

                if (presentDt > 0.001 && presentDt < 0.5) {
                    const float instFps = std::clamp(
                        static_cast<float>(1.0 / presentDt), 1.0f, 240.0f);
                    g_fps = g_fps * 0.9f + instFps * 0.1f;
                }
            } else {
                // Display/GPU not ready yet: yield CPU with instant wake on touch/events
                SDL_Event waitEv{};
                if (SDL_WaitEventTimeout(&waitEv, kSkipRetryWaitMs)) {
                    HandleForegroundEvent(waitEv);
                }
            }
        }
    }

    // Strict Safe Teardown
    g_running.store(false, std::memory_order_release);
    g_accept_tasks.store(false, std::memory_order_release);
    ClearTasks();

    ShutdownModules();
    ClearAllListeners();
    g_rml = nullptr;

    {
        std::lock_guard lock(ServiceMutex());
        Services().clear();
    }

    ShutdownFilament();

    // Signal teardown completion BEFORE removing event watch (avoids UI-thread deadlock)
    {
        std::lock_guard lock(g_pause_mutex);
        g_teardown_complete.store(true, std::memory_order_release);
    }
    g_pause_cv.notify_all();

    SDL_RemoveEventWatch(AndroidLifecycleWatch, nullptr);
    if (g_window != nullptr) {
        SDL_DestroyWindow(g_window);
        g_window = nullptr;
    }

    SDL_Quit();
    return exitCode;
}
