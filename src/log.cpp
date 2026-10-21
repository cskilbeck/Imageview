//////////////////////////////////////////////////////////////////////

#include "pch.h"

//////////////////////////////////////////////////////////////////////

#if !defined(DISABLE_LOGGING)

namespace imageview::logger
{
    level log_level = level::debug;
#if defined(_DEBUG)
    bool log_to_stdout{ true };
#else
    bool log_to_stdout{ false };
#endif
    std::mutex log_console_mutex;

    //////////////////////////////////////////////////////////////////////

    void set_level(level const level)
    {
        log_level = std::clamp(level, level::min, level::max);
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
