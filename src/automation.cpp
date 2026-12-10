//////////////////////////////////////////////////////////////////////
// Test automation server - see automation.h

#include "pch.h"
#include <sddl.h>

//////////////////////////////////////////////////////////////////////
// JSON helpers (always compiled, they're tiny)

namespace imageview::automation
{
    //////////////////////////////////////////////////////////////////////

    std::string json_string(std::string const &utf8)
    {
        std::string r;
        r.reserve(utf8.size() + 2);
        r.push_back('"');
        for(char ch : utf8) {
            unsigned char c = static_cast<unsigned char>(ch);
            switch(c) {
            case '"':
                r.append("\\\"");
                break;
            case '\\':
                r.append("\\\\");
                break;
            case '\n':
                r.append("\\n");
                break;
            case '\r':
                r.append("\\r");
                break;
            case '\t':
                r.append("\\t");
                break;
            default:
                if(c < 0x20) {
                    r.append(std::format("\\u{:04x}", static_cast<uint>(c)));
                } else {
                    r.push_back(ch);
                }
                break;
            }
        }
        r.push_back('"');
        return r;
    }

    //////////////////////////////////////////////////////////////////////

    std::string json_string(std::wstring const &s)
    {
        return json_string(utf8(s));
    }

    //////////////////////////////////////////////////////////////////////

    std::string json_array(std::vector<std::string> const &raw_items)
    {
        std::string r{ "[" };
        for(size_t i = 0; i < raw_items.size(); ++i) {
            if(i != 0) {
                r.push_back(',');
            }
            r.append(raw_items[i]);
        }
        r.push_back(']');
        return r;
    }

    //////////////////////////////////////////////////////////////////////

    json_object &json_object::add_raw(char const *key, std::string const &raw_json)
    {
        if(!body.empty()) {
            body.push_back(',');
        }
        body.append(json_string(std::string(key)));
        body.push_back(':');
        body.append(raw_json);
        return *this;
    }

    json_object &json_object::add(char const *key, std::wstring const &value)
    {
        return add_raw(key, json_string(value));
    }

    json_object &json_object::add(char const *key, wchar_t const *value)
    {
        return add_raw(key, value == null ? std::string("null") : json_string(std::wstring(value)));
    }

    json_object &json_object::add(char const *key, std::string const &utf8_value)
    {
        return add_raw(key, json_string(utf8_value));
    }

    json_object &json_object::add(char const *key, char const *utf8_value)
    {
        return add_raw(key, utf8_value == null ? std::string("null") : json_string(std::string(utf8_value)));
    }

    json_object &json_object::add(char const *key, bool value)
    {
        return add_raw(key, value ? "true" : "false");
    }

    json_object &json_object::add(char const *key, int value)
    {
        return add_raw(key, std::format("{}", value));
    }

    json_object &json_object::add(char const *key, uint32 value)
    {
        return add_raw(key, std::format("{}", value));
    }

    json_object &json_object::add(char const *key, int64 value)
    {
        return add_raw(key, std::format("{}", value));
    }

    json_object &json_object::add(char const *key, uint64 value)
    {
        return add_raw(key, std::format("{}", value));
    }

    json_object &json_object::add(char const *key, long value)
    {
        return add_raw(key, std::format("{}", value));
    }

    json_object &json_object::add(char const *key, unsigned long value)
    {
        return add_raw(key, std::format("{}", value));
    }

    json_object &json_object::add(char const *key, double value)
    {
        if(!std::isfinite(value)) {
            return add_raw(key, "null");
        }
        return add_raw(key, std::format("{}", value));
    }

    json_object &json_object::add(char const *key, float value)
    {
        return add(key, static_cast<double>(value));
    }

    std::string json_object::str() const
    {
        return std::format("{{{}}}", body);
    }

    //////////////////////////////////////////////////////////////////////

    std::string ok_response(json_object const &o)
    {
        json_object r;
        r.add("ok", true);
        std::string body = o.str();
        // splice the caller's fields after "ok"
        if(body.size() > 2) {
            return std::format("{{\"ok\":true,{}", body.substr(1));
        }
        return r.str();
    }

    std::string error_response(std::string const &message)
    {
        return json_object{}.add("ok", false).add("error", message).str();
    }

    std::string error_response(HRESULT hr, std::string const &context)
    {
        std::string msg = utf8(windows_error_message(static_cast<uint32>(hr)));
        while(!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ')) {
            msg.pop_back();
        }
        return json_object{}
            .add("ok", false)
            .add("error", std::format("{}: {}", context, msg))
            .add("hresult", std::format("0x{:08X}", static_cast<uint32>(hr)))
            .str();
    }
}

#if IMAGEVIEW_AUTOMATION

LOG_CONTEXT("automation");

//////////////////////////////////////////////////////////////////////

namespace
{
    using namespace imageview;
    using namespace imageview::automation;

    //////////////////////////////////////////////////////////////////////
    // environment, read once

    struct environment_t
    {
        bool enabled{ false };
        std::wstring pipe_name;
        std::wstring instance_name;
        std::wstring settings_key;
    };

    std::wstring get_env(wchar_t const *name)
    {
        DWORD len = GetEnvironmentVariableW(name, null, 0);
        if(len == 0) {
            return {};
        }
        std::wstring v(len, L'\0');
        len = GetEnvironmentVariableW(name, v.data(), len);
        v.resize(len);
        return v;
    }

    environment_t const &env()
    {
        static environment_t e = []() {
            environment_t r;
            std::wstring v = get_env(L"IMAGEVIEW_AUTOMATION");
            if(!v.empty() && v != L"0" && _wcsicmp(v.c_str(), L"false") != 0 && _wcsicmp(v.c_str(), L"no") != 0 &&
               _wcsicmp(v.c_str(), L"off") != 0) {
                r.enabled = true;
                r.pipe_name = L"\\\\.\\pipe\\imageview-automation";
                if(v != L"1" && _wcsicmp(v.c_str(), L"true") != 0 && _wcsicmp(v.c_str(), L"yes") != 0 &&
                   _wcsicmp(v.c_str(), L"on") != 0) {
                    r.instance_name = v;
                    r.pipe_name += L"-" + v;
                }
                r.settings_key = get_env(L"IMAGEVIEW_SETTINGS_KEY");
            }
            return r;
        }();
        return e;
    }

    //////////////////////////////////////////////////////////////////////
    // log capture ring buffer

    std::mutex log_mutex;
    std::vector<std::wstring> log_lines;
    uint64 log_total{ 0 };    // total lines ever captured (sequence number of next line)
    size_t constexpr max_log_lines = 2000;

    void capture_log_line(wchar_t const *line)
    {
        std::wstring s(line);
        while(!s.empty() && (s.back() == L'\n' || s.back() == L'\r')) {
            s.pop_back();
        }
        std::lock_guard lock(log_mutex);
        if(log_lines.size() >= max_log_lines) {
            log_lines.erase(log_lines.begin(), log_lines.begin() + (max_log_lines / 4));
        }
        log_lines.push_back(std::move(s));
        log_total += 1;
    }

    //////////////////////////////////////////////////////////////////////
    // server state

    std::atomic<HWND> target_window{ null };
    HANDLE stop_event{ null };
    std::thread server_thread;
    DWORD ui_timeout_ms{ 10000 };

    //////////////////////////////////////////////////////////////////////
    // validate non-negative integer automation arguments

    bool parse_uint64_arg(std::wstring const &s, uint64 &out, uint64 max_val)
    {
        if(s.empty() || s[0] < L'0' || s[0] > L'9') {
            return false;
        }
        wchar_t *end = null;
        errno = 0;
        unsigned long long v = wcstoull(s.c_str(), &end, 10);
        if(errno == ERANGE || end == s.c_str() || *end != L'\0' || v > max_val) {
            return false;
        }
        out = static_cast<uint64>(v);
        return true;
    }

    //////////////////////////////////////////////////////////////////////
    // create a protected DACL granting GENERIC_ALL only to the current user

    bool build_current_user_sd(PSECURITY_DESCRIPTOR &sd)
    {
        sd = null;
        HANDLE token = null;
        if(!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            return false;
        }
        DEFER(CloseHandle(token));

        DWORD needed = 0;
        GetTokenInformation(token, TokenUser, null, 0, &needed);
        if(needed == 0) {
            return false;
        }
        std::vector<byte> buf(needed);
        if(!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
            return false;
        }
        auto *user = reinterpret_cast<TOKEN_USER const *>(buf.data());

        LPWSTR sid_str = null;
        if(!ConvertSidToStringSidW(user->User.Sid, &sid_str)) {
            return false;
        }
        DEFER(LocalFree(sid_str));

        // D:P = protected DACL (blocks inherited ACEs); GA only for current user SID
        std::wstring sddl = std::format(L"D:P(A;;GA;;;{})", sid_str);
        return ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, null) != 0;
    }

    //////////////////////////////////////////////////////////////////////
    // run a request on the UI thread

    bool send_to_ui(std::vector<std::wstring> const &args, std::string &response, DWORD timeout_ms)
    {
        HWND hwnd = target_window.load(std::memory_order_acquire);
        if(hwnd == null || !IsWindow(hwnd)) {
            response = error_response("window closed");
            return false;
        }

        auto *req = new request_t();
        req->args = args;

        DWORD_PTR result = 0;
        LRESULT sent = SendMessageTimeoutW(
            hwnd, app::WM_AUTOMATION, 0, reinterpret_cast<LPARAM>(req), SMTO_NORMAL, timeout_ms, &result);

        if(sent != 0 && result == 1) {
            // UI thread handled it and released its reference
            response = req->response;
            req->release();
            return true;
        }
        DWORD err = GetLastError();
        if(sent == 0) {
            if(err == ERROR_TIMEOUT || err == 0) {
                // timed out: UI thread may still process it later and release its own reference
                response = error_response("ui_timeout: UI thread did not respond");
                req->release();
            } else {
                // message was not delivered (e.g. window destroyed): release both references
                response = error_response(std::format("SendMessageTimeout failed ({})", err));
                req->release();
                req->release();
            }
            return false;
        }
        // delivered but not handled, nobody else has a reference
        response = error_response("UI thread did not handle the request");
        req->release();
        req->release();
        return false;
    }

    //////////////////////////////////////////////////////////////////////
    // this process's threads grouped by the module their start address is in

    std::string threads_json()
    {
        using query_fn = LONG(WINAPI *)(HANDLE, int, PVOID, ULONG, PULONG);
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        auto query = ntdll == null ? null : reinterpret_cast<query_fn>(GetProcAddress(ntdll, "NtQueryInformationThread"));

        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if(snap == INVALID_HANDLE_VALUE) {
            return error_response(HRESULT_FROM_WIN32(GetLastError()), "CreateToolhelp32Snapshot");
        }
        DEFER(CloseHandle(snap));

        std::map<std::wstring, int> by_module;
        int total = 0;
        DWORD const pid = GetCurrentProcessId();

        THREADENTRY32 te{ sizeof(te) };
        for(BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if(te.th32OwnerProcessID != pid) {
                continue;
            }
            total += 1;
            std::wstring module = L"?";
            HANDLE t = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if(t != null) {
                void *start = null;
                // 9 = ThreadQuerySetWin32StartAddress
                if(query != null && query(t, 9, &start, sizeof(start), null) == 0 && start != null) {
                    HMODULE m = null;
                    if(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                          reinterpret_cast<LPCWSTR>(start),
                                          &m)) {
                        wchar_t name[MAX_PATH];
                        if(GetModuleFileNameW(m, name, MAX_PATH) != 0) {
                            module = name;
                            module = module.substr(module.find_last_of(L'\\') + 1);
                        }
                    }
                }
                CloseHandle(t);
            }
            by_module[module] += 1;
        }

        json_object modules;
        for(auto const &[name, count] : by_module) {
            modules.add(utf8(name).c_str(), count);
        }
        return ok_response(json_object{}.add("threads", total).add_raw("by_start_module", modules.str()));
    }

    //////////////////////////////////////////////////////////////////////
    // process stats

    std::string perf_json()
    {
        json_object o;

        FILETIME create_time, exit_time, kernel_time, user_time;
        if(GetProcessTimes(GetCurrentProcess(), &create_time, &exit_time, &kernel_time, &user_time)) {
            auto to_sec = [](FILETIME const &f) {
                ULARGE_INTEGER u;
                u.LowPart = f.dwLowDateTime;
                u.HighPart = f.dwHighDateTime;
                return static_cast<double>(u.QuadPart) / 1e7;
            };
            FILETIME now;
            GetSystemTimeAsFileTime(&now);
            o.add("cpu_user_s", to_sec(user_time));
            o.add("cpu_kernel_s", to_sec(kernel_time));
            o.add("uptime_s", to_sec(now) - to_sec(create_time));
        }

        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if(GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc), sizeof(pmc))) {
            o.add("working_set_mb", static_cast<double>(pmc.WorkingSetSize) / 1048576.0);
            o.add("private_mb", static_cast<double>(pmc.PrivateUsage) / 1048576.0);
            o.add("peak_working_set_mb", static_cast<double>(pmc.PeakWorkingSetSize) / 1048576.0);
        }

        DWORD handles = 0;
        if(GetProcessHandleCount(GetCurrentProcess(), &handles)) {
            o.add("handles", static_cast<uint32>(handles));
        }
        o.add("gdi_objects", static_cast<uint32>(GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS)));
        o.add("user_objects", static_cast<uint32>(GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS)));

        uint32 threads = 0;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if(snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            DWORD pid = GetCurrentProcessId();
            if(Thread32First(snap, &te)) {
                do {
                    if(te.th32OwnerProcessID == pid) {
                        threads += 1;
                    }
                } while(Thread32Next(snap, &te));
            }
            CloseHandle(snap);
        }
        o.add("threads", threads);
        return ok_response(o);
    }

    //////////////////////////////////////////////////////////////////////
    // dialogs / message boxes owned by this process (on any thread)

    struct dialog_info_t
    {
        HWND hwnd;
        std::wstring title;
        std::wstring text;
        std::vector<std::pair<int, std::wstring>> buttons;
    };

    bool get_window_text_timeout(HWND hwnd, std::wstring &out, DWORD timeout_ms = 500)
    {
        DWORD_PTR len = 0;
        if(!SendMessageTimeoutW(hwnd, WM_GETTEXTLENGTH, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, timeout_ms, &len)) {
            out.clear();
            return false;
        }
        if(len == 0) {
            out.clear();
            return true;
        }
        len = std::min<DWORD_PTR>(len, 65536);
        out.resize(static_cast<size_t>(len) + 1);
        DWORD_PTR copied = 0;
        if(!SendMessageTimeoutW(hwnd,
                                WM_GETTEXT,
                                static_cast<WPARAM>(out.size()),
                                reinterpret_cast<LPARAM>(out.data()),
                                SMTO_ABORTIFHUNG | SMTO_BLOCK,
                                timeout_ms,
                                &copied)) {
            out.clear();
            return false;
        }
        out.resize(std::min<size_t>(static_cast<size_t>(copied), static_cast<size_t>(len)));
        return true;
    }

    std::vector<dialog_info_t> find_dialogs()
    {
        std::vector<dialog_info_t> result;

        EnumWindows(
            [](HWND hwnd, LPARAM lp) -> BOOL {
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if(pid != GetCurrentProcessId() || !IsWindowVisible(hwnd)) {
                    return TRUE;
                }
                wchar_t cls[64]{};
                GetClassNameW(hwnd, cls, _countof(cls));
                if(wcscmp(cls, L"#32770") != 0) {
                    return TRUE;
                }
                auto *out = reinterpret_cast<std::vector<dialog_info_t> *>(lp);
                dialog_info_t d{};
                d.hwnd = hwnd;
                (void)get_window_text_timeout(hwnd, d.title);

                EnumChildWindows(
                    hwnd,
                    [](HWND child, LPARAM lp2) -> BOOL {
                        auto *di = reinterpret_cast<dialog_info_t *>(lp2);
                        wchar_t ccls[64]{};
                        GetClassNameW(child, ccls, _countof(ccls));
                        std::wstring text;
                        (void)get_window_text_timeout(child, text);
                        if(_wcsicmp(ccls, L"Button") == 0) {
                            di->buttons.emplace_back(GetDlgCtrlID(child), text);
                        } else if(_wcsicmp(ccls, L"Static") == 0 && !text.empty()) {
                            if(!di->text.empty()) {
                                di->text += L"\n";
                            }
                            di->text += text;
                        }
                        return TRUE;
                    },
                    reinterpret_cast<LPARAM>(&d));

                out->push_back(std::move(d));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&result));

        return result;
    }

    std::string dialogs_json()
    {
        std::vector<std::string> items;
        for(auto const &d : find_dialogs()) {
            std::vector<std::string> buttons;
            for(auto const &b : d.buttons) {
                buttons.push_back(json_object{}.add("id", b.first).add("text", b.second).str());
            }
            items.push_back(json_object{}
                                .add("hwnd", std::format("0x{:X}", reinterpret_cast<uintptr_t>(d.hwnd)))
                                .add("owner_is_main_window", GetWindow(d.hwnd, GW_OWNER) == target_window)
                                .add("title", d.title)
                                .add("text", d.text)
                                .add_raw("buttons", json_array(buttons))
                                .str());
        }
        // popup menus (TrackPopupMenu runs a modal loop on the UI thread)
        int menus = 0;
        EnumWindows(
            [](HWND hwnd, LPARAM lp) -> BOOL {
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                wchar_t cls[64]{};
                GetClassNameW(hwnd, cls, _countof(cls));
                if(pid == GetCurrentProcessId() && IsWindowVisible(hwnd) && wcscmp(cls, L"#32768") == 0) {
                    *reinterpret_cast<int *>(lp) += 1;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&menus));

        return ok_response(json_object{}.add_raw("dialogs", json_array(items)).add("popup_menus_open", menus));
    }

    std::string dialog_click(std::vector<std::wstring> const &args)
    {
        // dialog_click <button id or button text> [dialog index]
        if(args.size() < 2) {
            return error_response("usage: dialog_click <button id|text> [dialog index]");
        }
        auto dialogs = find_dialogs();
        uint64 index = 0;
        if(args.size() > 2 && !parse_uint64_arg(args[2], index, dialogs.size())) {
            return error_response("invalid dialog index");
        }
        if(index >= dialogs.size()) {
            return error_response(std::format("no dialog at index {} ({} open)", index, dialogs.size()));
        }
        auto const &d = dialogs[index];
        int id = 0;
        wchar_t *end = null;
        long n = wcstol(args[1].c_str(), &end, 10);
        if(end != args[1].c_str() && *end == 0) {
            id = static_cast<int>(n);
        } else {
            // ignore mnemonic '&'s on both sides ("Yes" and "&Yes" both match "&Yes")
            std::wstring wanted = args[1];
            wanted.erase(std::remove(wanted.begin(), wanted.end(), L'&'), wanted.end());
            for(auto const &b : d.buttons) {
                std::wstring t = b.second;
                t.erase(std::remove(t.begin(), t.end(), L'&'), t.end());
                if(_wcsicmp(t.c_str(), wanted.c_str()) == 0) {
                    id = b.first;
                    break;
                }
            }
        }
        if(id == 0) {
            return error_response("button not found");
        }
        PostMessageW(d.hwnd, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), reinterpret_cast<LPARAM>(GetDlgItem(d.hwnd, id)));
        return ok_response(json_object{}.add("clicked", id));
    }

    //////////////////////////////////////////////////////////////////////

    std::string log_json(std::vector<std::wstring> const &args)
    {
        // log [since_seq] [max_lines] [filter]
        uint64 since = 0;
        uint64 max_count = 200;
        std::wstring filter;
        if(args.size() > 1 && !args[1].empty() && !parse_uint64_arg(args[1], since, UINT64_MAX)) {
            return error_response("invalid since_seq");
        }
        if(args.size() > 2 && !args[2].empty() && !parse_uint64_arg(args[2], max_count, max_log_lines)) {
            return error_response("invalid max_lines");
        }
        if(args.size() > 3) {
            filter = args[3];
        }
        std::lock_guard lock(log_mutex);
        uint64 first_seq = log_total - log_lines.size();
        std::vector<std::string> lines;
        for(size_t i = 0; i < log_lines.size(); ++i) {
            uint64 seq = first_seq + i;
            if(seq < since) {
                continue;
            }
            if(!filter.empty() && log_lines[i].find(filter) == std::wstring::npos) {
                continue;
            }
            lines.push_back(json_string(log_lines[i]));
        }
        if(lines.size() > max_count) {
            lines.erase(lines.begin(), lines.end() - static_cast<ptrdiff_t>(max_count));
        }
        return ok_response(json_object{}.add("next_seq", log_total).add_raw("lines", json_array(lines)));
    }

    //////////////////////////////////////////////////////////////////////
    // wait until the UI reports idle (no loads/scans pending, animation settled)

    std::string wait_idle(std::vector<std::wstring> const &args)
    {
        uint64 timeout = 10000;
        if(args.size() > 1 && !parse_uint64_arg(args[1], timeout, 300000)) {
            return error_response("invalid wait_idle timeout (expected 0..300000 ms)");
        }
        ULONGLONG start = GetTickCount64();
        std::string last;
        while(true) {
            std::string response;
            if(!send_to_ui({ L"idle" }, response, ui_timeout_ms)) {
                return response;
            }
            last = response;
            if(response.find("\"idle\":true") != std::string::npos) {
                return response;
            }
            if(GetTickCount64() - start > timeout) {
                return std::format("{{\"ok\":false,\"error\":\"timeout waiting for idle\",\"last\":{}}}", last);
            }
            if(WaitForSingleObject(stop_event, 25) == WAIT_OBJECT_0) {
                return error_response("stopping");
            }
        }
    }

    //////////////////////////////////////////////////////////////////////

    std::string help_json()
    {
        static char const *commands[] = {
            "ping                                  pid, pipe name, version",
            "help                                  this list",
            "perf                                  cpu time, memory, handles, threads",
            "log [since_seq] [max] [filter]        captured log lines",
            "dialogs                               open dialogs/message boxes in the process",
            "dialog_click <id|text> [index]        click a button in a dialog",
            "cancel_mode                           dismiss an open popup menu (right click opens one)",
            "threads                               thread count by the module of their start address",
            "wait_idle [timeout_ms]                wait for loads/scans/animation to finish",
            "set_timeout <ms>                      UI thread response timeout (default 10000)",
            "quit                                  close the main window",
            "--- UI thread commands ---",
            "state                                 everything interesting about the app",
            "idle                                  is the app idle",
            "load <path>                           load an image (like command line/drop)",
            "paste                                 paste from clipboard",
            "save <path>                           save current image (with transform)",
            "command <name|id>                     run a WM_COMMAND synchronously",
            "post <name|id>                        post a WM_COMMAND (use for commands that open dialogs)",
            "commands                              list command names",
            "key <key> [ctrl] [shift] [alt]        press a key (accelerators + WM_KEYDOWN/UP)",
            "mouse_move <x> <y>                    client coords",
            "mouse_down <x> <y> <left|middle|right>",
            "mouse_up <x> <y> <left|middle|right>",
            "click <x> <y> [button]",
            "drag <x0> <y0> <x1> <y1> [button] [steps]",
            "wheel <x> <y> <delta>                 client coords, delta in WHEEL_DELTA units*120",
            "select <x0> <y0> <x1> <y1>            set selection in texels",
            "window <x> <y> <w> <h>                move/resize the main window",
            "show <normal|min|max|restore|hide>    ShowWindow",
            "screenshot <path.png>                 render a frame and save the back buffer",
            "simulate_device_lost                  make the next Present fail with DEVICE_REMOVED",
            "fail_next_texture                     make the next image shown fail as if create_texture had",
            "message_stats [reset]                 counts of messages received by the main window",
            "save_settings                         write settings to the registry now",
            "drop <path> | drop text:<string>      drag and drop onto the window (reports the drop effects)",
            "focus [settings]                      which control has the keyboard focus (activate settings dialog)",
            "focus_key <key> [shift] [ctrl]        key to the focused control via the main loop (dialog navigation)",
            "settings                              all settings (name -> value)",
            "setting <name> [value]                get or set a setting (applied like the dialog does)",
        };
        std::vector<std::string> items;
        for(auto c : commands) {
            items.push_back(json_string(std::string(c)));
        }
        return ok_response(json_object{}.add_raw("commands", json_array(items)));
    }

    //////////////////////////////////////////////////////////////////////
    // handle a request on the pipe thread, forwarding to the UI thread if necessary

    std::string handle_request(std::vector<std::wstring> const &args)
    {
        if(args.empty() || args[0].empty()) {
            return error_response("empty request");
        }
        std::wstring const &cmd = args[0];

        if(cmd == L"ping") {
            std::wstring version;
            (void)get_app_version(version);
            return ok_response(json_object{}
                                   .add("pid", static_cast<uint32>(GetCurrentProcessId()))
                                   .add("pipe", env().pipe_name)
                                   .add("settings_key", env().settings_key)
                                   .add("version", version)
#if defined(_DEBUG)
                                   .add("config", "Debug")
#else
                                   .add("config", "Release")
#endif
            );
        }
        if(cmd == L"help") {
            return help_json();
        }
        if(cmd == L"perf") {
            return perf_json();
        }
        if(cmd == L"threads") {
            return threads_json();
        }
        if(cmd == L"log") {
            return log_json(args);
        }
        if(cmd == L"dialogs") {
            return dialogs_json();
        }
        if(cmd == L"dialog_click") {
            return dialog_click(args);
        }
        if(cmd == L"wait_idle") {
            return wait_idle(args);
        }
        if(cmd == L"set_timeout") {
            if(args.size() > 1) {
                uint64 ms = 0;
                if(!parse_uint64_arg(args[1], ms, 300000) || ms == 0) {
                    return error_response("invalid timeout (expected 1..300000 ms)");
                }
                ui_timeout_ms = static_cast<DWORD>(ms);
            }
            return ok_response(json_object{}.add("timeout_ms", static_cast<uint32>(ui_timeout_ms)));
        }
        if(cmd == L"quit") {
            HWND hwnd = target_window.load(std::memory_order_acquire);
            if(hwnd != null) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
            return ok_response();
        }
        if(cmd == L"cancel_mode") {
            // dismisses an open popup menu (and releases capture) without needing the UI thread
            HWND hwnd = target_window.load(std::memory_order_acquire);
            if(hwnd != null) {
                PostMessageW(hwnd, WM_CANCELMODE, 0, 0);
            }
            return ok_response();
        }

        std::string response;
        send_to_ui(args, response, ui_timeout_ms);
        return response;
    }

    //////////////////////////////////////////////////////////////////////
    // overlapped io helpers which can be interrupted by stop_event

    enum class io_result
    {
        ok,
        stopped,
        failed
    };

    io_result wait_io(HANDLE pipe, OVERLAPPED &ov, DWORD &transferred)
    {
        HANDLE handles[2] = { ov.hEvent, stop_event };
        DWORD w = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if(w != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
            GetOverlappedResult(pipe, &ov, &transferred, TRUE);
            return (w == WAIT_OBJECT_0 + 1) ? io_result::stopped : io_result::failed;
        }
        if(!GetOverlappedResult(pipe, &ov, &transferred, FALSE)) {
            return io_result::failed;
        }
        return io_result::ok;
    }

    io_result write_all(HANDLE pipe, OVERLAPPED &ov, std::string const &data)
    {
        size_t offset = 0;
        while(offset < data.size()) {
            ResetEvent(ov.hEvent);
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - offset, 65536));
            DWORD written = 0;
            if(!WriteFile(pipe, data.data() + offset, chunk, null, &ov) && GetLastError() != ERROR_IO_PENDING) {
                return io_result::failed;
            }
            io_result r = wait_io(pipe, ov, written);
            if(r != io_result::ok) {
                return r;
            }
            offset += written;
        }
        return io_result::ok;
    }

    //////////////////////////////////////////////////////////////////////

    std::vector<std::wstring> parse_request(std::string const &line)
    {
        std::vector<std::wstring> args;
        std::wstring w = unicode(line);
        size_t start = 0;
        while(true) {
            size_t tab = w.find(L'\t', start);
            args.push_back(w.substr(start, tab == std::wstring::npos ? std::wstring::npos : tab - start));
            if(tab == std::wstring::npos) {
                break;
            }
            start = tab + 1;
        }
        return args;
    }

    //////////////////////////////////////////////////////////////////////

    void server_function()
    {
        LOG_INFO(L"Automation server listening on {}", env().pipe_name);

        HANDLE ov_event = CreateEventW(null, TRUE, FALSE, null);
        if(ov_event == null) {
            LOG_ERROR(L"Automation: CreateEvent failed");
            return;
        }
        DEFER(CloseHandle(ov_event));

        PSECURITY_DESCRIPTOR sd = null;
        if(!build_current_user_sd(sd)) {
            LOG_ERROR(L"Automation: failed to build pipe security descriptor");
            return;
        }
        DEFER(LocalFree(sd));

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;

        // Create the pipe once with FILE_FLAG_FIRST_PIPE_INSTANCE and reuse it across clients
        // so there is never a gap where another process can squat on the pipe name
        HANDLE pipe = CreateNamedPipeW(env().pipe_name.c_str(),
                                       PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                       1,
                                       65536,
                                       65536,
                                       0,
                                       &sa);
        if(pipe == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            LOG_ERROR(L"Automation: CreateNamedPipe({}) failed: {}", env().pipe_name, windows_error_message(err));
            return;
        }
        DEFER(CloseHandle(pipe));

        size_t constexpr max_pending_bytes = 1024 * 1024;

        while(WaitForSingleObject(stop_event, 0) != WAIT_OBJECT_0) {

            OVERLAPPED ov{};
            ov.hEvent = ov_event;
            ResetEvent(ov_event);

            // wait for a client
            bool connected = ConnectNamedPipe(pipe, &ov) != 0;
            if(!connected) {
                DWORD err = GetLastError();
                if(err == ERROR_PIPE_CONNECTED) {
                    connected = true;
                } else if(err == ERROR_IO_PENDING) {
                    DWORD dummy = 0;
                    io_result r = wait_io(pipe, ov, dummy);
                    if(r == io_result::stopped) {
                        break;
                    }
                    connected = r == io_result::ok;
                }
            }
            if(!connected) {
                continue;
            }

            // serve requests until the client disconnects
            std::string pending;
            size_t scan_pos = 0;
            char buffer[4096];
            bool client_alive = true;

            while(client_alive) {
                ResetEvent(ov_event);
                DWORD got = 0;
                if(!ReadFile(pipe, buffer, sizeof(buffer), null, &ov) && GetLastError() != ERROR_IO_PENDING) {
                    break;
                }
                io_result r = wait_io(pipe, ov, got);
                if(r == io_result::stopped) {
                    DisconnectNamedPipe(pipe);
                    return;
                }
                if(r != io_result::ok || got == 0) {
                    break;
                }
                if(pending.size() + got > max_pending_bytes) {
                    LOG_WARN(L"Automation: client exceeded {} byte line limit, disconnecting", max_pending_bytes);
                    break;
                }
                pending.append(buffer, got);

                size_t line_start = 0;
                size_t nl = 0;
                while((nl = pending.find('\n', scan_pos)) != std::string::npos) {
                    std::string line = pending.substr(line_start, nl - line_start);
                    line_start = nl + 1;
                    scan_pos = line_start;
                    if(!line.empty() && line.back() == '\r') {
                        line.pop_back();
                    }
                    if(line.empty()) {
                        continue;
                    }
                    std::string response = handle_request(parse_request(line));
                    response.push_back('\n');
                    io_result wr = write_all(pipe, ov, response);
                    if(wr == io_result::stopped) {
                        DisconnectNamedPipe(pipe);
                        return;
                    }
                    if(wr != io_result::ok) {
                        client_alive = false;
                        break;
                    }
                }
                if(line_start > 0) {
                    pending.erase(0, line_start);
                }
                scan_pos = pending.size();
            }
            FlushFileBuffers(pipe);
            DisconnectNamedPipe(pipe);
        }
        LOG_INFO(L"Automation server exit");
    }
}

//////////////////////////////////////////////////////////////////////

namespace imageview::automation
{
    //////////////////////////////////////////////////////////////////////

    void request_t::release()
    {
        if(--refs == 0) {
            delete this;
        }
    }

    //////////////////////////////////////////////////////////////////////

    bool enabled()
    {
        return env().enabled;
    }

    //////////////////////////////////////////////////////////////////////

    std::wstring const &settings_key_override()
    {
        return env().settings_key;
    }

    //////////////////////////////////////////////////////////////////////

    std::wstring window_class_suffix()
    {
        if(!enabled()) {
            return {};
        }
        return L"_automation" + (env().instance_name.empty() ? std::wstring{} : L"_" + env().instance_name);
    }

    //////////////////////////////////////////////////////////////////////

    void test_delay(wchar_t const *env_var)
    {
        if(!enabled()) {
            return;
        }
        wchar_t buf[32]{};
        if(GetEnvironmentVariableW(env_var, buf, _countof(buf)) == 0) {
            return;
        }
        int ms = _wtoi(buf);
        if(ms > 0) {
            Sleep(static_cast<DWORD>(ms));
        }
    }

    //////////////////////////////////////////////////////////////////////

    void capture_log()
    {
        if(enabled()) {
            logger::log_hook.store(capture_log_line, std::memory_order_release);

            // tests read the log, give them everything (release builds default to info)
            logger::set_level(logger::level::debug);
        }
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT start(HWND window)
    {
        if(!enabled()) {
            return S_FALSE;
        }
        if(server_thread.joinable()) {
            return S_FALSE;
        }
        logger::log_hook.store(capture_log_line, std::memory_order_release);
        target_window.store(window, std::memory_order_release);
        CHK_NULL(stop_event = CreateEventW(null, TRUE, FALSE, null));
        server_thread = std::thread(server_function);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    void on_window_destroyed()
    {
        target_window.store(null, std::memory_order_release);
    }

    //////////////////////////////////////////////////////////////////////

    void stop()
    {
        target_window.store(null, std::memory_order_release);
        if(server_thread.joinable()) {
            SetEvent(stop_event);
            server_thread.join();
            CloseHandle(stop_event);
            stop_event = null;
        }
        logger::log_hook.store(nullptr, std::memory_order_release);
    }
}

#endif
