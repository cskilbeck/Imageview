//////////////////////////////////////////////////////////////////////

#include "pch.h"

//////////////////////////////////////////////////////////////////////

#if !defined(DISABLE_LOGGING)

namespace imageview::logger
{
#if defined(_DEBUG)
    std::atomic<level> log_level{ level::debug };
#else
    std::atomic<level> log_level{ level::info };
#endif
#if defined(_DEBUG)
    std::atomic<bool> log_to_stdout{ true };
#else
    std::atomic<bool> log_to_stdout{ false };
#endif
    std::mutex log_console_mutex;

    std::atomic<log_hook_fn> log_hook{ nullptr };

    //////////////////////////////////////////////////////////////////////

    void forward_to_log_hook(log_hook_fn hook, wchar_t const *line)
    {
        if(hook != nullptr) {
            hook(line);
        }
    }

    //////////////////////////////////////////////////////////////////////

    void forward_to_log_hook(log_hook_fn hook, char const *line)
    {
        if(hook != nullptr) {
            int len = MultiByteToWideChar(CP_UTF8, 0, line, -1, nullptr, 0);
            if(len > 0) {
                std::wstring wide(static_cast<size_t>(len), L'\0');
                MultiByteToWideChar(CP_UTF8, 0, line, -1, wide.data(), len);
                hook(wide.c_str());
            }
        }
    }

    //////////////////////////////////////////////////////////////////////

    void set_level(level const level)
    {
        log_level.store(std::clamp(level, level::min, level::max), std::memory_order_relaxed);
    }

    //////////////////////////////////////////////////////////////////////

    namespace
    {
        INIT_ONCE init_once = INIT_ONCE_STATIC_INIT;

        BOOL init_console(PINIT_ONCE, PVOID, PVOID *)
        {
            AllocConsole();
            FILE *fpstdin = stdin;
            FILE *fpstdout = stdout;
            FILE *fpstderr = stderr;
            (void)freopen_s(&fpstdin, "CONIN$", "r", stdin);
            (void)freopen_s(&fpstdout, "CONOUT$", "w", stdout);
            (void)freopen_s(&fpstderr, "CONOUT$", "w", stderr);
            HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
            DWORD mode = 0;
            if(GetConsoleMode(hOut, &mode)) {
                SetConsoleMode(hOut, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
            }
            return true;
        }
    }

    //////////////////////////////////////////////////////////////////////

    void ensure_console_exists()
    {
        InitOnceExecuteOnce(&init_once, init_console, nullptr, nullptr);
    }

    //////////////////////////////////////////////////////////////////////
}

#endif
