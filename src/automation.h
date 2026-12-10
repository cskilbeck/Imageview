//////////////////////////////////////////////////////////////////////
// Test automation server
//
// When compiled in (CMake option IMAGEVIEW_AUTOMATION, on by default) AND the
// environment variable IMAGEVIEW_AUTOMATION is set when the app starts, the app
// listens on a named pipe for line based commands so a test driver
// (tools/ivctl.py) can drive the running app and inspect its state.
//
// Protocol: UTF-8, one request per line, arguments separated by TAB.
//           One response per line, always a JSON object with an "ok" field.
//
// Pipe name is \\.\pipe\imageview-automation, or
//              \\.\pipe\imageview-automation-<name> if IMAGEVIEW_AUTOMATION=<name>
//              (any value other than 1/true/yes/on is used as <name>)
//
// While automation is active:
//   - settings are stored under HKCU\<IMAGEVIEW_SETTINGS_KEY> if that env var is
//     set (tools/ivctl.py always sets it so tests never touch the real settings)
//   - the window class name is suffixed so a test instance never finds (or is
//     found by) a normal instance in reuse_window mode
//   - files viewed are not added to the shell's Recent Items

#pragma once

//////////////////////////////////////////////////////////////////////

namespace imageview::automation
{
    //////////////////////////////////////////////////////////////////////
    // tiny JSON builder for responses

    std::string json_string(std::wstring const &s);
    std::string json_string(std::string const &utf8);

    std::string json_array(std::vector<std::string> const &raw_items);

    struct json_object
    {
        json_object &add_raw(char const *key, std::string const &raw_json);

        json_object &add(char const *key, std::wstring const &value);
        json_object &add(char const *key, wchar_t const *value);
        json_object &add(char const *key, std::string const &utf8_value);
        json_object &add(char const *key, char const *utf8_value);
        json_object &add(char const *key, bool value);
        json_object &add(char const *key, int value);
        json_object &add(char const *key, uint32 value);
        json_object &add(char const *key, int64 value);
        json_object &add(char const *key, uint64 value);
        json_object &add(char const *key, long value);
        json_object &add(char const *key, unsigned long value);
        json_object &add(char const *key, double value);
        json_object &add(char const *key, float value);

        std::string str() const;

    private:
        std::string body;
    };

    std::string ok_response(json_object const &o = json_object{});
    std::string error_response(std::string const &message);
    std::string error_response(HRESULT hr, std::string const &context);

#if IMAGEVIEW_AUTOMATION

    //////////////////////////////////////////////////////////////////////
    // a request marshalled to the UI thread via app::WM_AUTOMATION (lparam)
    // the UI thread fills in `response`, calls release() and returns 1.
    // refcounted because if the UI thread doesn't respond in time the pipe
    // thread gives up but the message may still be delivered later

    struct request_t
    {
        std::vector<std::wstring> args;    // args[0] is the command name
        std::string response;

        void release();

    private:
        std::atomic<int> refs{ 2 };
    };

    // true if the IMAGEVIEW_AUTOMATION env var was set at startup
    bool enabled();

    // settings registry key override (empty if none)
    std::wstring const &settings_key_override();

    // suffix for the window class name (empty if automation not enabled)
    std::wstring window_class_suffix();

    // start capturing log lines for the 'log' command (call as early as possible)
    void capture_log();

    // test hook: if automation is enabled and environment variable `env_var` is set to a number,
    // sleep that many milliseconds (to simulate slow storage etc)
    void test_delay(wchar_t const *env_var);

    // start/stop the pipe server thread. `window` receives WM_AUTOMATION messages
    HRESULT start(HWND window);
    void on_window_destroyed();
    void stop();

#else

    inline bool enabled()
    {
        return false;
    }

    inline std::wstring const &settings_key_override()
    {
        static std::wstring const empty;
        return empty;
    }

    inline std::wstring window_class_suffix()
    {
        return {};
    }

    inline void capture_log()
    {
    }

    inline void test_delay(wchar_t const *)
    {
    }

    inline HRESULT start(HWND)
    {
        return S_FALSE;
    }

    inline void on_window_destroyed()
    {
    }

    inline void stop()
    {
    }

#endif
}
