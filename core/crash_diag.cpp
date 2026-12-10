#if !defined(__ANDROID__)
#error "core/crash_diag.cpp targets Android only."
#endif

#include "api.h"

#include <SDL3/SDL.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <exception>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <unwind.h>

namespace {

constexpr const char* kCrashFileName = "last_crash.txt";
char g_crash_path[512]{};
volatile sig_atomic_t g_in_crash = 0;

void WriteAll(int fd, const char* data, size_t len) {
    while (len > 0) {
        const ssize_t n = ::write(fd, data, len);
        if (n <= 0) {
            break;
        }
        data += n;
        len -= static_cast<size_t>(n);
    }
}

void WriteStr(int fd, const char* s) {
    if (s != nullptr) {
        WriteAll(fd, s, std::strlen(s));
    }
}

void WriteHex(int fd, uintptr_t v) {
    char buf[2 + sizeof(uintptr_t) * 2];
    buf[0] = '0';
    buf[1] = 'x';
    constexpr char kDigits[] = "0123456789abcdef";
    for (int i = static_cast<int>(sizeof(uintptr_t) * 2) - 1; i >= 0; --i) {
        buf[2 + i] = kDigits[v & 0xFu];
        v >>= 4;
    }
    WriteAll(fd, buf, sizeof(buf));
}

void WriteDec(int fd, int v) {
    char buf[16];
    int pos = 15;
    bool neg = v < 0;
    unsigned int uv = neg ? static_cast<unsigned int>(-v) : static_cast<unsigned int>(v);
    if (uv == 0) {
        buf[pos--] = '0';
    } else {
        while (uv > 0 && pos >= 1) {
            buf[pos--] = static_cast<char>('0' + (uv % 10u));
            uv /= 10u;
        }
    }
    if (neg && pos >= 0) {
        buf[pos--] = '-';
    }
    WriteAll(fd, buf + pos + 1, static_cast<size_t>(15 - pos));
}

const char* SignalName(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV (Null/Bad Memory)";
        case SIGABRT: return "SIGABRT (Abort/Assert)";
        case SIGBUS:  return "SIGBUS (Bus Error)";
        case SIGFPE:  return "SIGFPE (Math Error)";
        case SIGILL:  return "SIGILL (Illegal Instruction)";
        default:      return "UNKNOWN_SIGNAL";
    }
}

struct BacktraceState {
    uintptr_t frames[24]{};
    int count = 0;
};

_Unwind_Reason_Code UnwindStep(struct _Unwind_Context* ctx, void* arg) {
    auto* st = static_cast<BacktraceState*>(arg);
    const uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc != 0 && st->count < 24) {
        st->frames[st->count++] = pc;
    }
    return st->count >= 24 ? _URC_END_OF_STACK : _URC_NO_REASON;
}

void WriteBacktrace(int fd) {
    BacktraceState st{};
    _Unwind_Backtrace(&UnwindStep, &st);

    for (int i = 0; i < st.count; ++i) {
        WriteStr(fd, "#");
        WriteDec(fd, i);
        WriteStr(fd, " ");

        Dl_info info{};
        if (dladdr(reinterpret_cast<void*>(st.frames[i]), &info) != 0) {
            const char* lib = info.dli_fname != nullptr ? info.dli_fname : "?";
            const char* slash = std::strrchr(lib, '/');
            WriteStr(fd, slash != nullptr ? slash + 1 : lib);
            WriteStr(fd, " ");
            if (info.dli_sname != nullptr) {
                WriteStr(fd, info.dli_sname);
                WriteStr(fd, "+");
                WriteHex(fd, st.frames[i] - reinterpret_cast<uintptr_t>(info.dli_saddr));
            } else {
                WriteStr(fd, "off=");
                WriteHex(fd, st.frames[i] - reinterpret_cast<uintptr_t>(info.dli_fbase));
            }
        } else {
            WriteHex(fd, st.frames[i]);
        }
        WriteStr(fd, "\n");
    }
}

void CrashSignalHandler(int sig, siginfo_t* info, void*) {
    if (g_in_crash != 0) {
        _exit(128 + sig);
    }
    g_in_crash = 1;

    if (g_crash_path[0] != '\0') {
        const int fd = ::open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            WriteStr(fd, "CRASH: ");
            WriteStr(fd, SignalName(sig));
            WriteStr(fd, " (sig=");
            WriteDec(fd, sig);
            WriteStr(fd, ")\n");
            if (info != nullptr) {
                WriteStr(fd, "ADDR: ");
                WriteHex(fd, reinterpret_cast<uintptr_t>(info->si_addr));
                WriteStr(fd, " code=");
                WriteDec(fd, info->si_code);
                WriteStr(fd, "\n");
            }
            WriteStr(fd, "--- STACK ---\n");
            WriteBacktrace(fd);
            ::fsync(fd);
            ::close(fd);
        }
    }

    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);
    raise(sig);
}

void TerminateHandler() {
    if (g_in_crash == 0 && g_crash_path[0] != '\0') {
        g_in_crash = 1;
        const int fd = ::open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            WriteStr(fd, "CRASH: std::terminate\n");
            if (const std::exception_ptr ep = std::current_exception()) {
                try {
                    std::rethrow_exception(ep);
                } catch (const std::exception& e) {
                    WriteStr(fd, "WHAT: ");
                    WriteStr(fd, e.what());
                    WriteStr(fd, "\n");
                } catch (...) {
                    WriteStr(fd, "WHAT: unknown exception\n");
                }
            }
            WriteStr(fd, "--- STACK ---\n");
            WriteBacktrace(fd);
            ::fsync(fd);
            ::close(fd);
        }
    }
    std::abort();
}

void InstallHandlers() {
    if (char* pref = SDL_GetPrefPath("Ultron", "Diag")) {
        std::snprintf(g_crash_path, sizeof(g_crash_path), "%s%s", pref, kCrashFileName);
        SDL_free(pref);
    }

    std::set_terminate(&TerminateHandler);

    struct sigaction sa{};
    sa.sa_sigaction = &CrashSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;

    constexpr int kSignals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL};
    for (int sig : kSignals) {
        sigaction(sig, &sa, nullptr);
    }
}

std::string ReadAndClearCrashReport() {
    if (g_crash_path[0] == '\0') {
        return {};
    }
    SDL_IOStream* io = SDL_IOFromFile(g_crash_path, "rb");
    if (io == nullptr) {
        SDL_ClearError();
        return {};
    }
    const Sint64 size = SDL_GetIOSize(io);
    std::string text;
    if (size > 0 && size < 65536) {
        text.resize(static_cast<size_t>(size));
        const size_t n = SDL_ReadIO(io, text.data(), text.size());
        text.resize(n);
    }
    SDL_CloseIO(io);
    std::remove(g_crash_path);
    return text;
}

constexpr const char* kOverlayRml = R"RML(
<rml>
<head>
<style>
body {
    position: fixed;
    left: 0; top: 0; width: 100%; height: 100%;
    background-color: rgba(0, 0, 0, 220);
    z-index: 20000;
    font-family: Roboto Flex;
    color: #e6f7ff;
}
#diag-box {
    position: fixed;
    left: 5%; top: 8%; width: 90%; height: 82%;
    background-color: #0e1419;
    border: 2dp #52d1ff;
    border-radius: 12dp;
    padding: 14dp;
    box-sizing: border-box;
    display: flex;
    flex-direction: column;
}
#diag-title {
    font-size: 16dp;
    color: #ff6b6b;
    margin-bottom: 8dp;
}
#diag-log {
    flex: 1;
    overflow: auto;
    font-size: 11dp;
    line-height: 15dp;
    white-space: pre-wrap;
    word-break: break-all;
    color: #dff6ff;
    background-color: #070a0d;
    padding: 8dp;
    border-radius: 6dp;
}
#diag-actions {
    display: flex;
    flex-direction: row;
    margin-top: 10dp;
    height: 40dp;
}
.diag-btn {
    flex: 1;
    height: 40dp;
    line-height: 40dp;
    text-align: center;
    font-size: 14dp;
    border-radius: 8dp;
    background-color: #1c3a47;
    color: #ffffff;
    margin-right: 8dp;
}
#diag-close {
    margin-right: 0;
    background-color: #3a1f24;
}
</style>
</head>
<body>
<div id="diag-box">
    <div id="diag-title">Last Crash Report</div>
    <div id="diag-log"></div>
    <div id="diag-actions">
        <div id="diag-copy" class="diag-btn">COPY</div>
        <div id="diag-close" class="diag-btn">CLOSE</div>
    </div>
</div>
</body>
</rml>
)RML";

bool HitElement(Rml::Element* el, float x, float y) {
    if (el == nullptr || !el->IsVisible()) {
        return false;
    }
    const Rml::Vector2f pos = el->GetAbsoluteOffset(Rml::BoxArea::Border);
    const Rml::Vector2f sz  = el->GetBox().GetSize(Rml::BoxArea::Border);
    return x >= pos.x && x <= pos.x + sz.x && y >= pos.y && y <= pos.y + sz.y;
}

class CrashDiagModule final : public api::Module {
public:
    const char* name() const override { return "crash_diag"; }

    void onInit() override {
        InstallHandlers();

        m_report = ReadAndClearCrashReport();
        if (m_report.empty()) {
            return;
        }

        Rml::Context* ctx = api::rml();
        if (ctx == nullptr) {
            return;
        }

        m_doc = ctx->LoadDocumentFromMemory(kOverlayRml, "crash_diag.rml");
        if (m_doc == nullptr) {
            return;
        }

        m_copy_btn  = m_doc->GetElementById("diag-copy");
        m_close_btn = m_doc->GetElementById("diag-close");
        if (Rml::Element* log_el = m_doc->GetElementById("diag-log")) {
            if (Rml::ElementPtr tn = m_doc->CreateTextNode(m_report.c_str())) {
                log_el->AppendChild(std::move(tn));
            }
        }
        m_doc->Show();
        m_doc->PullToFront();
    }

    bool onEvent(const SDL_Event& event) override {
        if (m_doc == nullptr || !m_doc->IsVisible()) {
            return false;
        }

        if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_AC_BACK && !event.key.repeat) {
            CloseOverlay();
            return true;
        }

        if (event.type == SDL_EVENT_FINGER_DOWN || event.type == SDL_EVENT_FINGER_UP) {
            Rml::Context* ctx = api::rml();
            if (ctx == nullptr) {
                return true;
            }
            const Rml::Vector2i dims = ctx->GetDimensions();
            const float x = event.tfinger.x * static_cast<float>(dims.x);
            const float y = event.tfinger.y * static_cast<float>(dims.y);

            if (event.type == SDL_EVENT_FINGER_UP) {
                if (HitElement(m_copy_btn, x, y)) {
                    SDL_SetClipboardText(m_report.c_str());
                    if (m_copy_btn != nullptr) {
                        m_copy_btn->SetInnerRML("COPIED!");
                    }
                } else if (HitElement(m_close_btn, x, y)) {
                    CloseOverlay();
                }
            }
            return true;
        }

        return false;
    }

    void onShutdown() override {
        CloseOverlay();
    }

private:
    void CloseOverlay() {
        if (m_doc != nullptr) {
            m_doc->Close();
            m_doc = nullptr;
        }
        m_copy_btn = nullptr;
        m_close_btn = nullptr;
    }

    std::string m_report;
    Rml::ElementDocument* m_doc = nullptr;
    Rml::Element* m_copy_btn = nullptr;
    Rml::Element* m_close_btn = nullptr;
};

} // namespace

REGISTER_MODULE_EX(CrashDiagModule, 200, 1010)
