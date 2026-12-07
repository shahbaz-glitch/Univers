#if !defined(__ANDROID__)
#error "This universal runtime targets Android only."
#endif

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <filament/Engine.h>
#include <filament/Renderer.h>
#include <filament/SwapChain.h>

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/EventListener.h>

#include "api.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// -----------------------------------------------------------------------------
// Runtime State (Reset Cleanly on Every Android Activity Entry)
// -----------------------------------------------------------------------------

constexpr int kFallbackWidth  = 1280;
constexpr int kFallbackHeight = 720;

std::atomic_bool g_running{true};
std::atomic_bool g_paused{false};
std::atomic_bool g_low_memory{false};
std::atomic_bool g_accept_tasks{false};

SDL_Window* g_window = nullptr;
void* g_last_native_window = nullptr;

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
int g_dispatch_depth = 0;

std::vector<api::ModuleEntry*> g_init_order;
std::vector<api::ModuleEntry*> g_render_order;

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
// Thread-Safe Main-Thread Task Queue (Double-Buffered, Zero Deadlock)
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
            // Copy callback so calling api::off() or api::setRml(nullptr) inside fn is safe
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
    // Defer actual memory destruction if called from inside an active UI callback
    if (g_dispatch_depth == 0) {
        list.clear();
    }
}

// -----------------------------------------------------------------------------
// Android UI-Thread Event Watch (Lightweight, Atomics Only, Non-Blocking)
// -----------------------------------------------------------------------------

bool SDLCALL AndroidLifecycleWatch(void*, SDL_Event* event) {
    if (event == nullptr) {
        return true;
    }
    switch (event->type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
        case SDL_EVENT_WILL_ENTER_FOREGROUND:
            g_paused.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_DID_ENTER_FOREGROUND:
            g_paused.store(false, std::memory_order_release);
            break;

        case SDL_EVENT_LOW_MEMORY:
            g_low_memory.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_TERMINATING:
            g_running.store(false, std::memory_order_release);
            break;

        default:
            break;
    }
    return true;
}

// -----------------------------------------------------------------------------
// Android ANativeWindow, Display Refresh Rate & Filament SwapChain
// -----------------------------------------------------------------------------

void* GetAndroidNativeWindow() {
    if (g_window == nullptr) {
        return nullptr;
    }
    const SDL_PropertiesID props = SDL_GetWindowProperties(g_window);
    if (props == 0) {
        return nullptr;
    }
    return SDL_GetPointerProperty(props, SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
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
    g_last_native_window = nullptr;
}

bool EnsureSwapChain() {
    if (g_engine == nullptr || g_paused.load(std::memory_order_acquire)) {
        return false;
    }

    void* native = GetAndroidNativeWindow();
    if (native == nullptr) {
        return false;
    }

    if (g_swap_chain != nullptr && native == g_last_native_window) {
        return true;
    }

    DestroySwapChain();

    g_swap_chain = g_engine->createSwapChain(native);
    if (g_swap_chain == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: Filament createSwapChain failed.");
        return false;
    }

    g_last_native_window = native;
    return true;
}

bool InitFilament() {
    g_engine = filament::Engine::create(filament::Engine::Backend::OPENGL);
    if (g_engine == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: Filament Engine::create failed.");
        return false;
    }

    if (!EnsureSwapChain()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: initial SwapChain failed.");
        return false;
    }

    g_renderer = g_engine->createRenderer();
    if (g_renderer == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: Filament createRenderer failed.");
        return false;
    }

    // Match actual hardware refresh rate (60Hz / 90Hz / 120Hz)
    UpdateDisplayRefreshRate(true);

    filament::Renderer::FrameRateOptions frameOpts{};
    frameOpts.interval = 1;
    frameOpts.headRoomRatio = 0.0f;
    frameOpts.history = 15;
    g_renderer->setFrameRateOptions(frameOpts);

    // Pure black default clear
    filament::Renderer::ClearOptions clearOpts{};
    clearOpts.clearColor = {0.0f, 0.0f, 0.0f, 1.0f};
    clearOpts.clear = true;
    clearOpts.discard = true;
    g_renderer->setClearOptions(clearOpts);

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

// Reverse order on pause (Apps -> Services), forward order on resume (Services -> Apps)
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

// Dispatches top-to-bottom by renderLayer (UI first -> 3D below).
// Release & window events always pass through so drags never get stuck.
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
            if (!g_pause_notified) {
                g_pause_notified = true;
                NotifyPause(true);
            }
            DestroySwapChain();
            break;

        case SDL_EVENT_DID_ENTER_FOREGROUND:
            g_paused.store(false, std::memory_order_release);
            UpdateDisplayRefreshRate();
            if (g_pause_notified) {
                g_pause_notified = false;
                NotifyPause(false);
            }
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

        case SDL_EVENT_RENDER_DEVICE_RESET:
        case SDL_EVENT_RENDER_DEVICE_LOST:
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: GLES device lost/reset.");
            g_running.store(false, std::memory_order_release);
            break;

        default:
            break;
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

SDL_Window* window()          { return g_window; }
filament::Engine* engine()    { return g_engine; }
filament::Renderer* renderer(){ return g_renderer; }
Rml::Context* rml()           { return g_rml; }

void setRml(Rml::Context* ctx) {
    if (ctx == nullptr) {
        ClearAllListeners();
    }
    g_rml = ctx;
}

int width()         { return g_width; }
int height()        { return g_height; }
float dpi()         { return g_dpi; }
float fps()         { return g_fps; }
float refreshRate() { return g_refresh_rate; }
bool running()      { return g_running.load(std::memory_order_acquire); }
void quit()         { g_running.store(false, std::memory_order_release); }

Rml::Element* el(const char* id) {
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

    // Clean reset for Android Activity re-entry within the same process
    g_running.store(true, std::memory_order_relaxed);
    g_paused.store(false, std::memory_order_relaxed);
    g_low_memory.store(false, std::memory_order_relaxed);
    g_accept_tasks.store(false, std::memory_order_relaxed);

    g_window = nullptr;
    g_last_native_window = nullptr;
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
    g_dispatch_depth = 0;
    g_next_handle = 1;

    SDL_SetLogPriority(SDL_LOG_CATEGORY_APPLICATION, SDL_LOG_PRIORITY_INFO);

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: SDL_Init failed: %s", SDL_GetError());
        return 1;
    }

    SDL_AddEventWatch(AndroidLifecycleWatch, nullptr);
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");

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

        const Uint64 perfFreq = SDL_GetPerformanceFrequency();
        const double invFreq = perfFreq > 0 ? (1.0 / static_cast<double>(perfFreq)) : 0.001;
        Uint64 lastCounter = SDL_GetPerformanceCounter();

        while (g_running.load(std::memory_order_acquire)) {
            // 0% CPU burn while backgrounded on Android
            if (g_paused.load(std::memory_order_acquire)) {
                ProcessPendingLowMemory();

                SDL_Event ev{};
                if (SDL_WaitEvent(&ev)) {
                    HandleLifecycleEvent(ev);
                    (void)DispatchEvent(ev);

                    if (ev.type == SDL_EVENT_QUIT) {
                        g_running.store(false, std::memory_order_release);
                        break;
                    }
                    if (!g_paused.load(std::memory_order_acquire)) {
                        lastCounter = SDL_GetPerformanceCounter();
                    }
                } else {
                    SDL_Delay(16);
                }
                continue;
            }

            SDL_Event ev{};
            while (SDL_PollEvent(&ev)) {
                HandleLifecycleEvent(ev);

                if (ev.type == SDL_EVENT_QUIT) {
                    g_running.store(false, std::memory_order_release);
                    break;
                }
                if (!g_running.load(std::memory_order_acquire)) {
                    break;
                }

                const bool consumed = DispatchEvent(ev);

                // Android hardware/gesture Back fallback if no module consumed it
                if (!consumed &&
                    ev.type == SDL_EVENT_KEY_DOWN &&
                    ev.key.key == SDLK_AC_BACK &&
                    !ev.key.repeat) {
                    if (!SDL_MinimizeWindow(g_window)) {
                        g_running.store(false, std::memory_order_release);
                    }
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
                continue;
            }

            // High-resolution sub-millisecond timing for 60Hz / 90Hz / 120Hz displays
            const Uint64 nowCounter = SDL_GetPerformanceCounter();
            const double rawDt = nowCounter >= lastCounter
                ? static_cast<double>(nowCounter - lastCounter) * invFreq
                : 0.0;
            lastCounter = nowCounter;

            const float dt = static_cast<float>(std::clamp(rawDt, 0.0, 0.05));
            if (rawDt > 0.0001 && rawDt < 0.5) {
                const float instFps = std::min(static_cast<float>(1.0 / rawDt), 240.0f);
                g_fps = g_fps * 0.9f + instFps * 0.1f;
            }

            // Orientation / pixel size / DPI / adaptive refresh-rate detection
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
            }

            UpdateModules(dt);

            if (EnsureSwapChain() && g_renderer->beginFrame(g_swap_chain)) {
                RenderModules();
                g_renderer->endFrame();
            } else {
                // Avoid tight CPU spin when surface is transitioning or frame is paced
                SDL_Delay(2);
            }
        }
    }

    // Strict Safe Teardown: Tasks -> Modules (Reverse) -> Listeners/Services -> Filament -> SDL3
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

    SDL_RemoveEventWatch(AndroidLifecycleWatch, nullptr);
    if (g_window != nullptr) {
        SDL_DestroyWindow(g_window);
        g_window = nullptr;
    }
    g_last_native_window = nullptr;

    SDL_Quit();
    return exitCode;
}
