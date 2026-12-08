#pragma once

#if !defined(__ANDROID__)
#error "This universal runtime targets Android only."
#endif

#include <SDL3/SDL.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Event.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

namespace filament {
    class Engine;
    class Renderer;
}

namespace api {

using EventFn = std::function<void(Rml::Event&)>;
using TaskFn  = std::function<void()>;
using Handle  = uint64_t;

// -----------------------------------------------------------------------------
// Plug-in Module Contract (Every Feature / App / 3D World Implements This)
//
// Thread Contract:
// - All lifecycle callbacks (onInit, onEvent, onUpdate, onRender, onResize,
//   onPause, onLowMemory, onShutdown) execute on the runtime main thread.
// - Background threads must marshal work to the main thread via api::post().
//
// Rendering Contract:
// - onRender() executes inside the runtime-managed Filament frame.
// - Modules must NOT call renderer->beginFrame() or renderer->endFrame().
// -----------------------------------------------------------------------------

struct Module {
    virtual ~Module() = default;
    virtual const char* name() const = 0;

    virtual void onInit() {}
    virtual bool onEvent(const SDL_Event&) { return false; } // true = consume event
    virtual void onUpdate(float /*dt*/) {}
    virtual void onRender(filament::Renderer*) {}
    virtual void onResize(int /*w*/, int /*h*/, float /*dpi*/) {}
    virtual void onPause(bool /*paused*/) {}
    virtual void onLowMemory() {}
    virtual void onShutdown() {}
};

struct ModuleEntry {
    Module* module = nullptr;
    int initPriority = 100; // Lower initializes first (e.g. UI=0, 3D=50, Apps=100)
    int renderLayer  = 100; // Higher draws on top & receives touch first (e.g. 3D=100, UI=1000)
    bool initialized = false;
};

// -----------------------------------------------------------------------------
// Static Startup Module Registry
//
// Registration Contract:
// - Modules must only register during single-threaded static startup (via
//   REGISTER_MODULE / REGISTER_MODULE_EX) before main() initializes the runtime.
// - The runtime sets frozen() to true before module execution begins; any
//   registration attempt while active is rejected.
// - Note: frozen() prevents post-startup mutation, NOT concurrent vector access.
//   Do not call Registry::add() or mutate Registry::all() from worker threads.
// -----------------------------------------------------------------------------

struct Registry {
    static std::vector<ModuleEntry>& all() {
        static std::vector<ModuleEntry> entries;
        return entries;
    }

    static std::atomic_bool& frozen() {
        static std::atomic_bool flag{false};
        return flag;
    }

    static bool add(Module* module, int initPriority, int renderLayer) {
        if (module == nullptr || frozen().load(std::memory_order_acquire)) {
            return false;
        }
        all().push_back({module, initPriority, renderLayer, false});
        return true;
    }
};

// -----------------------------------------------------------------------------
// Core Hardware & Runtime Handles (Main Thread Only unless noted)
// -----------------------------------------------------------------------------

SDL_Window* window();
filament::Engine* engine();
filament::Renderer* renderer();

// RmlUi module calls setRml(ctx) in onInit() and setRml(nullptr) BEFORE
// destroying its Rml::Context / documents in onShutdown().
Rml::Context* rml();
void setRml(Rml::Context* ctx);

int width();
int height();
float dpi();
float fps();
float refreshRate();
bool running();
void quit(); // Thread-safe

// -----------------------------------------------------------------------------
// Universal RmlUi Actions & Element Access (Main Thread Only)
// Supports buttons, sliders, tap, double-tap, input, drag, or any RmlUi event.
// -----------------------------------------------------------------------------

Rml::Element* el(const char* id);
Handle on(const char* id, const char* event, EventFn fn);
Handle on(Rml::Element* element, const char* event, EventFn fn);
void off(Handle handle);

// -----------------------------------------------------------------------------
// Module-to-Module Service Sharing (Thread-Safe Registry Lookup)
//
// Lifetime Contract:
// - Service pointers are strictly NON-OWNING; the provider owns the object.
// - Providers MUST call removeService(name) before destroying the object
//   (typically in onShutdown()).
// - Callers must NOT dereference a pointer after its provider removes or
//   destroys the object. Prefer looking up on demand on the main thread.
// -----------------------------------------------------------------------------

bool provideRaw(const char* name, void* ptr);
void* getRaw(const char* name);
void removeService(const char* name);

template <typename T>
inline bool provide(const char* name, T* ptr) {
    return provideRaw(name, static_cast<void*>(ptr));
}

template <typename T>
inline T* get(const char* name) {
    return static_cast<T*>(getRaw(name));
}

// -----------------------------------------------------------------------------
// Thread-Safe Background -> Main Thread Dispatch
// -----------------------------------------------------------------------------

bool post(TaskFn fn);

} // namespace api

// -----------------------------------------------------------------------------
// Auto-Registration Macros (Startup-Only, Zero Changes Needed in main.cpp)
// -----------------------------------------------------------------------------

#define REGISTER_MODULE_EX(ClassName, InitPriority, RenderLayer)                \
    namespace {                                                                 \
        struct ClassName##AutoReg {                                             \
            ClassName##AutoReg() {                                              \
                static ClassName instance;                                      \
                api::Registry::add(&instance, (InitPriority), (RenderLayer));   \
            }                                                                   \
        };                                                                      \
        [[maybe_unused]] static ClassName##AutoReg g_##ClassName##AutoReg;      \
    }

#define REGISTER_MODULE(ClassName) REGISTER_MODULE_EX(ClassName, 100, 100)
