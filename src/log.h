//////////////////////////////////////////////////////////////////////
// logger
//
// debug logging

#pragma once

//////////////////////////////////////////////////////////////////////

#define LOG_LEVEL_NONE 0
#define LOG_LEVEL_ERROR 1
#define LOG_LEVEL_WARN 2
#define LOG_LEVEL_INFO 3
#define LOG_LEVEL_VERBOSE 4
#define LOG_LEVEL_DEBUG 5
#define LOG_LEVEL_ALL 5

// Compile-time logging limit:

#if !defined(LOG_LEVEL_MAX)
#define LOG_LEVEL_MAX LOG_LEVEL_ALL
#endif

#define LOG_NOP \
    do {        \
    } while(false)

#if !defined(DISABLE_LOGGING)

//////////////////////////////////////////////////////////////////////

namespace imageview::logger
{
    //////////////////////////////////////////////////////////////////////
    // This enum must match the #defines above

    enum class level
    {
        min = 0,

        none = 0,
        error = 1,
        warn = 2,
        info = 3,
        verbose = 4,
        debug = 5,

        max = 5
    };

    extern std::atomic<level> log_level;

    extern std::atomic<bool> log_to_stdout;

    extern std::mutex log_console_mutex;

    void set_level(level level);

    void ensure_console_exists();

    // optional observer for every emitted (plain text) log line, used by the
    // test automation server to capture recent log output. Called from any thread.
    using log_hook_fn = void (*)(wchar_t const *line);
    extern std::atomic<log_hook_fn> log_hook;

    void forward_to_log_hook(log_hook_fn hook, char const *line);
    void forward_to_log_hook(log_hook_fn hook, wchar_t const *line);

    struct log_context
    {
        char const *context_ansi;
        wchar_t const *context_wide;
    };

    template <typename T> struct log_util
    {
        static void debug_write(T const *s) = delete;
        static void console_write(T const *s) = delete;
        static void file_write(T const *filename, T const *s) = delete;
        static constexpr T const *log_format_string = nullptr;
        static constexpr T const *log_names_ansi[] = {};
        static constexpr T const *log_names[] = {};
    };

    //////////////////////////////////////////////////////////////////////

    template <> struct log_util<char>
    {
        static void debug_write(char const *s)
        {
            OutputDebugStringA(s);
        }

        static void console_write(char const *s)
        {
            std::lock_guard<std::mutex> lock(log_console_mutex);
            ensure_console_exists();
            HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
            if(hOut != null && hOut != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                DWORD len = static_cast<DWORD>(strlen(s));
                DWORD mode = 0;
                if(GetConsoleMode(hOut, &mode)) {
                    WriteConsoleA(hOut, s, len, &written, nullptr);
                } else {
                    WriteFile(hOut, s, len, &written, nullptr);
                }
            }
        }

        static void format_time_ansi(char *time_buffer, size_t const buffer_size, struct tm const &timeinfo)
        {
            if(strftime(time_buffer, buffer_size, "" ansi_blue "%d-%m-%Y,%H:%M:%S", &timeinfo) == 0 && buffer_size > 0) {
                time_buffer[0] = '\0';
            }
        }

        static void format_time(char *time_buffer, size_t const buffer_size, struct tm const &timeinfo)
        {
            if(strftime(time_buffer, buffer_size, "%d-%m-%Y,%H:%M:%S", &timeinfo) == 0 && buffer_size > 0) {
                time_buffer[0] = '\0';
            }
        }

        template <typename... types>
        static std::string format_line(
            char const *time_buffer, level level, log_context const &context, char const *msg, const types... args)
        {
            std::string message = std::vformat(msg, std::make_format_args(args...));
            char const *level_name = log_names[static_cast<int>(level)];
            static constexpr char const *log_format = "{:s} {:s} {: <12.12s} {:s}\n";
            return std::vformat(log_format,
                                std::make_format_args(time_buffer, level_name, context.context_ansi, message));
        }

        template <typename... types>
        static std::string format_line_ansi(
            char const *time_buffer, level level, log_context const &context, char const *msg, const types... args)
        {
            std::string message = std::vformat(msg, std::make_format_args(args...));
            char const *level_name = log_names_ansi[static_cast<int>(level)];
            static constexpr char const *log_format_ansi =
                ansi_off "{:s} {:s}" ansi_yellow " {: <12.12s}" ansi_off " {:s}\n";
            return std::vformat(log_format_ansi,
                                std::make_format_args(time_buffer, level_name, context.context_ansi, message));
        }

        // clang-format off
	    static constexpr char const *log_names_ansi[] = {
            ansi_bold    ansi_off "None   " ansi_off,
		    ansi_bold    ansi_red "Error  " ansi_off,
		    ansi_bold ansi_yellow "Warn   " ansi_off,
		    ansi_bold  ansi_white "Info   " ansi_off,
		    ansi_bold   ansi_cyan "Verbose" ansi_off,
            ansi_bold  ansi_green "Debug  " ansi_off
	    };

        static constexpr char const *log_names[] = {
            "None   ",
		    "Error  ",
		    "Warn   ",
		    "Info   ",
		    "Verbose",
            "Debug  "
	    };
        // clang-format on
    };

    //////////////////////////////////////////////////////////////////////

    template <> struct log_util<wchar_t>
    {
        static void debug_write(wchar_t const *s)
        {
            OutputDebugStringW(s);
        }

        static void console_write(wchar_t const *s)
        {
            std::lock_guard lock(log_console_mutex);
            ensure_console_exists();
            HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
            if(hOut != null && hOut != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                DWORD len = static_cast<DWORD>(wcslen(s));
                DWORD mode = 0;
                if(GetConsoleMode(hOut, &mode)) {
                    WriteConsoleW(hOut, s, len, &written, nullptr);
                } else {
                    int utf8_len = WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
                    if(utf8_len > 0) {
                        std::string utf8_buf(static_cast<size_t>(utf8_len), '\0');
                        WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), utf8_buf.data(), utf8_len, nullptr, nullptr);
                        WriteFile(hOut, utf8_buf.data(), static_cast<DWORD>(utf8_len), &written, nullptr);
                    }
                }
            }
        }

        static void format_time_ansi(wchar_t *time_buffer, size_t const buffer_size, struct tm const &timeinfo)
        {
            if(wcsftime(time_buffer, buffer_size, "" ansi_blueW L"%d-%m-%Y,%H:%M:%S", &timeinfo) == 0 && buffer_size > 0) {
                time_buffer[0] = L'\0';
            }
        }

        static void format_time(wchar_t *time_buffer, size_t const buffer_size, struct tm const &timeinfo)
        {
            if(wcsftime(time_buffer, buffer_size, L"%d-%m-%Y,%H:%M:%S", &timeinfo) == 0 && buffer_size > 0) {
                time_buffer[0] = L'\0';
            }
        }

        template <typename... types>
        static std::wstring format_line_ansi(wchar_t const *time_buffer,
                                             level level,
                                             log_context const &context,
                                             wchar_t const *msg,
                                             const types... args)
        {
            std::wstring message = std::vformat(msg, std::make_wformat_args(args...));
            wchar_t const *level_name = log_names_ansi[static_cast<int>(level)];
            static constexpr wchar_t const *log_format_ansi =
                ansi_offW L"{:s} {:s}" ansi_yellowW L" {:s}" ansi_offW L" {:s}\n";
            return std::vformat(log_format_ansi,
                                std::make_wformat_args(time_buffer, level_name, context.context_wide, message));
        }

        template <typename... types>
        static std::wstring format_line(wchar_t const *time_buffer,
                                        level level,
                                        log_context const &context,
                                        wchar_t const *msg,
                                        const types... args)
        {
            std::wstring message = std::vformat(msg, std::make_wformat_args(args...));
            wchar_t const *level_name = LOG_Names[static_cast<int>(level)];
            static constexpr wchar_t const *log_format = L"{:s} {:s} {:s} {:s}\n";
            return std::vformat(log_format,
                                std::make_wformat_args(time_buffer, level_name, context.context_wide, message));
        }

        // clang-format off
	    static constexpr wchar_t const *log_names_ansi[] = {
            ansi_bold    ansi_offW L"None   " ansi_offW,
		    ansi_bold    ansi_redW L"Error  " ansi_offW,
		    ansi_bold ansi_yellowW L"Warn   " ansi_offW,
		    ansi_bold  ansi_whiteW L"Info   " ansi_offW,
		    ansi_bold   ansi_cyanW L"Verbose" ansi_offW,
            ansi_bold  ansi_greenW L"Debug  " ansi_offW
        };

        static constexpr wchar_t const *LOG_Names[] = {
            L"None   ",
		    L"Error  ",
		    L"Warn   ",
		    L"Info   ",
		    L"Verbose",
            L"Debug  "
        };
        // clang-format on
    };

    //////////////////////////////////////////////////////////////////////

    template <auto context, typename T, class... types>
    __declspec(noinline) void emit_log_message(level level, T const *msg, const types... args)
    {
        using L = log_util<T>;

        if(level > log_level.load(std::memory_order_relaxed)) {
            return;
        }

        level = std::clamp(level, level::min, level::max);

        T time_buffer[80]{};
        time_t t;
        time(&t);
        struct tm timeinfo{};
        bool have_time = gmtime_s(&timeinfo, &t) == 0;

        log_hook_fn hook = log_hook.load(std::memory_order_acquire);
        if(hook != nullptr) {
            T plain_time_buffer[80]{};
            if(have_time) {
                L::format_time(plain_time_buffer, _countof(plain_time_buffer), timeinfo);
            }
            forward_to_log_hook(hook, L::format_line(plain_time_buffer, level, context, msg, args...).c_str());
        }

        if(log_to_stdout.load(std::memory_order_relaxed)) {
            if(have_time) {
                L::format_time_ansi(time_buffer, _countof(time_buffer), timeinfo);
            }
            L::console_write(L::format_line_ansi(time_buffer, level, context, msg, args...).c_str());
        } else {
            if(have_time) {
                L::format_time(time_buffer, _countof(time_buffer), timeinfo);
            }
            L::debug_write(L::format_line(time_buffer, level, context, msg, args...).c_str());
        }
    }
}

//////////////////////////////////////////////////////////////////////

#define LOG_EMIT_MESSAGE(_level, _msg, ...)                                                                          \
    do {                                                                                                             \
        if(imageview::logger::log_level.load(std::memory_order_relaxed) >= imageview::logger::level::_level) {       \
            imageview::logger::emit_log_message<__log_context>(imageview::logger::level::_level, _msg, __VA_ARGS__); \
        }                                                                                                            \
    } while(false)


#if LOG_LEVEL_MAX >= LOG_LEVEL_DEBUG
#define LOG_DEBUG(msg, ...) LOG_EMIT_MESSAGE(debug, msg, __VA_ARGS__)
#else
#define LOG_DEBUG(msg, ...) LOG_NOP
#endif

#if LOG_LEVEL_MAX >= LOG_LEVEL_VERBOSE
#define LOG_VERBOSE(msg, ...) LOG_EMIT_MESSAGE(verbose, msg, __VA_ARGS__)
#else
#define LOG_VERBOSE(msg, ...) LOG_NOP
#endif

#if LOG_LEVEL_MAX >= LOG_LEVEL_INFO
#define LOG_INFO(msg, ...) LOG_EMIT_MESSAGE(info, msg, __VA_ARGS__)
#else
#define LOG_INFO(msg, ...) LOG_NOP
#endif

#if LOG_LEVEL_MAX >= LOG_LEVEL_WARN
#define LOG_WARN(msg, ...) LOG_EMIT_MESSAGE(warn, msg, __VA_ARGS__)
#else
#define LOG_WARN(msg, ...) LOG_NOP
#endif

#if LOG_LEVEL_MAX >= LOG_LEVEL_ERROR
#define LOG_ERROR(msg, ...) LOG_EMIT_MESSAGE(error, msg, __VA_ARGS__)
#else
#define LOG_ERROR(msg, ...) LOG_NOP
#endif

//////////////////////////////////////////////////////////////////////

#define LOG_JOIN2(x, y) x##y
#define LOG_JOIN(x, y) LOG_JOIN2(x, y)

#define LOG_CONTEXT(ctx) static constexpr imageview::logger::log_context __log_context{ ctx, LOG_JOIN(L, ctx) };

#define LOG_SET_LEVEL(l) imageview::logger::set_level(imageview::logger::level::l)

//////////////////////////////////////////////////////////////////////

#else    // DISABLE_LOGGING

#define LOG_CONTEXT(...) static_assert(true)
#define LOG_SET_LEVEL(...) LOG_NOP
#define LOG_DEBUG(...) LOG_NOP
#define LOG_VERBOSE(...) LOG_NOP
#define LOG_INFO(...) LOG_NOP
#define LOG_WARN(...) LOG_NOP
#define LOG_ERROR(...) LOG_NOP

//////////////////////////////////////////////////////////////////////

#endif
