//////////////////////////////////////////////////////////////////////

#include "pch.h"

namespace
{
    //////////////////////////////////////////////////////////////////////

    std::string convert_wide_text_to_utf8_string(wchar const *text, size_t len)
    {
        std::string result;
        if(text == null || len == 0 || len > static_cast<size_t>(INT_MAX)) {
            return result;
        }
        int size = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(len), null, 0, null, null);
        if(size > 0) {
            result.resize(static_cast<size_t>(size));
            WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(len), result.data(), size, null, null);
        }
        return result;
    }

    //////////////////////////////////////////////////////////////////////

    std::wstring convert_utf8_text_to_wide_string(char const *text, size_t len)
    {
        std::wstring result;
        if(text == null || len == 0 || len > static_cast<size_t>(INT_MAX)) {
            return result;
        }
        int size = MultiByteToWideChar(CP_UTF8, 0, text, static_cast<int>(len), null, 0);
        if(size > 0) {
            result.resize(static_cast<size_t>(size));
            MultiByteToWideChar(CP_UTF8, 0, text, static_cast<int>(len), result.data(), size);
        }
        return result;
    }

    //////////////////////////////////////////////////////////////////////

    std::string convert_wide_text_to_ascii_string(wchar const *text, size_t len)
    {
        std::string result;
        if(text == null || len == 0 || len > static_cast<size_t>(INT_MAX)) {
            return result;
        }
        int size = WideCharToMultiByte(CP_ACP, 0, text, static_cast<int>(len), null, 0, null, null);
        if(size > 0) {
            result.resize(static_cast<size_t>(size));
            WideCharToMultiByte(CP_ACP, 0, text, static_cast<int>(len), result.data(), size, null, null);
        }
        return result;
    }
}

namespace imageview
{
    //////////////////////////////////////////////////////////////////////

    HRESULT load_resource(DWORD id, wchar const *type, void **buffer, size_t *size)
    {
        if(buffer == null || size == null || type == null || id == 0) {
            return E_INVALIDARG;
        }


        HRSRC rsrc;
        CHK_NULL(rsrc = FindResourceW(app::instance, MAKEINTRESOURCEW(id), type));

        size_t len;
        CHK_ZERO(len = SizeofResource(app::instance, rsrc));

        HGLOBAL mem;
        CHK_NULL(mem = LoadResource(app::instance, rsrc));

        void *data;
        CHK_NULL(data = LockResource(mem));

        *buffer = data;
        *size = len;

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    std::wstring unicode(std::string_view s)
    {
        return convert_utf8_text_to_wide_string(s.data(), s.size());
    }

    std::wstring unicode(char const *s, size_t len)
    {
        return convert_utf8_text_to_wide_string(s, len);
    }

    //////////////////////////////////////////////////////////////////////

    std::string utf8(std::wstring_view s)
    {
        return convert_wide_text_to_utf8_string(s.data(), s.size());
    }

    std::string utf8(wchar const *s, size_t len)
    {
        return convert_wide_text_to_utf8_string(s, len);
    }

    //////////////////////////////////////////////////////////////////////

    std::string ascii(std::wstring_view s)
    {
        return convert_wide_text_to_ascii_string(s.data(), s.size());
    }

    std::string ascii(wchar const *s, size_t len)
    {
        return convert_wide_text_to_ascii_string(s, len);
    }

    //////////////////////////////////////////////////////////////////////

    int message_box(HWND hwnd, std::wstring const &text, uint buttons)
    {
        std::wstring title = localize(IDS_AppName);
        return MessageBoxW(hwnd, text.c_str(), title.c_str(), buttons);
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT display_error(std::wstring const &message, HRESULT hr)
    {
        if(hr == 0) {
            DWORD gle = GetLastError();
            hr = (gle == 0) ? E_FAIL : HRESULT_FROM_WIN32(gle);
        }
        std::wstring err = std::format(L"{}\r\n{}\r\n{}", localize(IDS_ERROR), message, windows_error_message(hr));
        message_box(null, err, MB_ICONEXCLAMATION);
        log_win32_error(err.c_str(), hr);
        return hr;
    }

    //////////////////////////////////////////////////////////////////////

    void fatal_error(std::wstring const &message)
    {
        message_box(null, message, MB_ICONEXCLAMATION);
        ExitProcess(1);
    }

    //////////////////////////////////////////////////////////////////////

    uint32 color_lerp(uint32 ca, uint32 cb, int x)
    {
        x = std::clamp(x, 0, 255);

        uint a1 = (ca >> 24) & 0xff;
        uint b1 = (ca >> 16) & 0xff;
        uint g1 = (ca >> 8) & 0xff;
        uint r1 = (ca >> 0) & 0xff;

        uint a2 = (cb >> 24) & 0xff;
        uint b2 = (cb >> 16) & 0xff;
        uint g2 = (cb >> 8) & 0xff;
        uint r2 = (cb >> 0) & 0xff;

        uint ux = static_cast<uint>(x);
        uint uy = 255u - ux;

        uint a3 = (a1 * uy + a2 * ux + 127u) / 255u;
        uint b3 = (b1 * uy + b2 * ux + 127u) / 255u;
        uint g3 = (g1 * uy + g2 * ux + 127u) / 255u;
        uint r3 = (r1 * uy + r2 * ux + 127u) / 255u;

        return (a3 << 24) | (b3 << 16) | (g3 << 8) | r3;
    }

    //////////////////////////////////////////////////////////////////////

    uint32 color_to_uint32(vec4 color)
    {
        auto to_byte = [](float v) -> uint {
            return static_cast<uint>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
        };
        uint r = to_byte(XMVectorGetX(color));
        uint g = to_byte(XMVectorGetY(color));
        uint b = to_byte(XMVectorGetZ(color));
        uint a = to_byte(XMVectorGetW(color));
        return (a << 24) | (b << 16) | (g << 8) | r;
    }

    //////////////////////////////////////////////////////////////////////

    vec4 color_from_uint32(uint32 color)
    {
        uint a = (color >> 24) & 0xff;
        uint b = (color >> 16) & 0xff;
        uint g = (color >> 8) & 0xff;
        uint r = (color >> 0) & 0xff;
        return { r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f };
    }

    //////////////////////////////////////////////////////////////////////

    static constexpr wchar const *hex_digits = L"0123456789ABCDEF";

    std::wstring color32_to_string(uint32 color)
    {
        std::wstring c;
        c.reserve(8);
        for(uint i = 0; i < 4; ++i) {
            c.push_back(hex_digits[(color >> 4) & 0x0f]);
            c.push_back(hex_digits[color & 0x0f]);
            color >>= 8;
        }
        return c;
    }

    //////////////////////////////////////////////////////////////////////

    std::wstring color24_to_string(uint32 color)
    {
        std::wstring c;
        c.reserve(6);
        for(uint i = 0; i < 3; ++i) {
            c.push_back(hex_digits[(color >> 4) & 0x0f]);
            c.push_back(hex_digits[color & 0x0f]);
            color >>= 8;
        }
        return c;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT nibble_from_char(int c, int &x)
    {
        if(c >= '0' && c <= '9') {
            x = c - '0';
        } else if(c >= 'a' && c <= 'f') {
            x = (c - 'a') + 10;
        } else if(c >= 'A' && c <= 'F') {
            x = (c - 'A') + 10;
        } else {
            return E_INVALIDARG;
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT color_from_string(std::wstring const &text, uint32 &color)
    {
        uint32 new_color = 0;
        uint32 alpha = 0;

        if(text.size() == 6) {
            alpha = 0xff000000;

        } else if(text.size() != 8) {
            return E_INVALIDARG;
        }

        uint shift[8] = { 4, 0, 12, 8, 20, 16, 28, 24 };

        for(size_t i = 0; i < text.size(); ++i) {
            int x;
            CHK_HR(nibble_from_char(text[i], x));
            new_color |= x << shift[i];
        }
        color = new_color | alpha;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    std::wstring hex_string_from_bytes(byte const *data, size_t len)
    {
        std::wstring result;
        result.resize(len * 2);
        for(size_t i = 0; i < len; ++i) {
            std::format_to_n(result.begin() + i * 2, 2, L"{:02x}", data[i]);
        }
        return result;
    }

    //////////////////////////////////////////////////////////////////////
    // get a localized string by id
    // thread safe: with a zero length LoadStringW returns a pointer to the (read only)
    // string resource, there's no need to cache anything

    std::wstring localize(uint id)
    {
        wchar const *str{ null };
        int len = LoadStringW(app::instance, id, reinterpret_cast<wchar *>(&str), 0);

        if(len <= 0 || str == null) {
            return std::format(L"UNLOCALIZED_{}", id);
        }
        return std::wstring(str, len);
    }

    //////////////////////////////////////////////////////////////////////
    // TODO (chs): quotes are not always quotes in other languages....

    std::wstring strip_quotes(std::wstring const &s)
    {
        size_t start = s.find_first_not_of(L" \t\r\n");
        if(start == std::wstring::npos) {
            return L"";
        }
        size_t end = s.find_last_not_of(L" \t\r\n");
        std::wstring trimmed = s.substr(start, end - start + 1);
        if(trimmed.size() < 2 || trimmed.front() != L'"' || trimmed.back() != L'"') {
            return trimmed;
        }
        return trimmed.substr(1, trimmed.size() - 2);
    }

    //////////////////////////////////////////////////////////////////////

    std::wstring windows_error_message(uint32 err)
    {
        if(err == 0) {
            err = GetLastError();
        }
        HRESULT hr = (err & 0xFFFF0000u) == 0 ? HRESULT_FROM_WIN32(err) : static_cast<HRESULT>(err);
        _com_error ce(hr);
        wchar const *msg = ce.ErrorMessage();
        return msg != null ? std::wstring(msg) : std::format(L"0x{:08X}", static_cast<uint32>(hr));
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT log_win32_error(wchar const *message, DWORD err)
    {
        LOG_CONTEXT("win32");

        if(err == 0) {
            err = GetLastError();
        }
        // something failed but didn't set the last error: don't turn that into S_OK
        HRESULT hr = (err == 0) ? E_FAIL : HRESULT_FROM_WIN32(err);
        std::wstring err_str = windows_error_message(hr);
        LOG_ERROR(L"ERROR {:08x} ({}) {}", static_cast<uint32>(hr), message, err_str);
        return hr;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_is_process_elevated(bool &is_elevated)
    {
        HANDLE hToken = NULL;
        TOKEN_ELEVATION elevation;
        DWORD dwSize;
        CHK_BOOL(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken));
        DEFER(CloseHandle(hToken));
        CHK_BOOL(GetTokenInformation(hToken, TokenElevation, &elevation, sizeof(elevation), &dwSize));
        is_elevated = elevation.TokenIsElevated;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // for dpi, win8 and newer have a better way, use it if available

    float get_window_dpi(HWND w)
    {
        UINT dpi = (w != null) ? GetDpiForWindow(w) : 0;

        if(dpi == 0) {
            HDC dc = GetDC(null);
            if(dc != null) {
                dpi = static_cast<UINT>(GetDeviceCaps(dc, LOGPIXELSX));
                ReleaseDC(null, dc);
            }
        }
        return dpi != 0 ? static_cast<float>(dpi) : 96.0f;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_app_filename(std::wstring &filename)
    {
        std::wstring path(MAX_PATH, L'\0');
        constexpr size_t max_path_len = 32768;

        while(true) {
            SetLastError(0);
            DWORD got = GetModuleFileNameW(NULL, path.data(), static_cast<DWORD>(path.size()));
            DWORD err = GetLastError();
            if(got == 0) {
                return HRESULT_FROM_WIN32(err != 0 ? err : ERROR_GEN_FAILURE);
            }
            if(got < path.size() && err != ERROR_INSUFFICIENT_BUFFER) {
                filename.assign(path.data(), got);
                return S_OK;
            }
            if(path.size() >= max_path_len) {
                return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
            }
            path.resize(std::min(path.size() * 2, max_path_len));
        }
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_app_version(std::wstring &version)
    {
        std::wstring app_filename;
        CHK_HR(get_app_filename(app_filename));

        DWORD dummy;
        uint32 len = GetFileVersionInfoSizeW(app_filename.c_str(), &dummy);

        if(len == 0) {
            return HRESULT_FROM_WIN32(GetLastError());
        }

        std::vector<byte> buffer;
        buffer.resize(len);

        CHK_BOOL(GetFileVersionInfoW(app_filename.c_str(), 0, len, buffer.data()));

        VS_FIXEDFILEINFO *version_info;
        uint version_size;
        CHK_BOOL(VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void **>(&version_info), &version_size));

        uint32 vh = version_info->dwFileVersionMS;
        uint32 vl = version_info->dwFileVersionLS;

        version = std::format(L"{}.{}.{}.{}", (vh >> 16) & 0xffff, vh & 0xffff, (vl >> 16) & 0xffff, vl & 0xffff);

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT copy_string_to_clipboard(std::wstring const &string)
    {
        size_t bytes = (string.size() + 1) * sizeof(wchar);

        HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if(handle == null) {
            return E_OUTOFMEMORY;
        }

        // owned by us until SetClipboardData succeeds
        auto free_handle = defer::deferred([&]() { GlobalFree(handle); });

        wchar *buffer = reinterpret_cast<wchar *>(GlobalLock(handle));
        if(buffer == null) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        memcpy(buffer, string.c_str(), bytes);
        GlobalUnlock(handle);

        // someone else may have it open briefly; pump sent messages so WM_RENDERFORMAT doesn't deadlock
        bool opened = false;
        DWORD last_err = 0;
        for(int retry = 0; retry < 50 && !opened; ++retry) {
            opened = OpenClipboard(null) != FALSE;
            if(!opened) {
                last_err = GetLastError();
                MsgWaitForMultipleObjects(0, null, FALSE, retry < 10 ? 5 : 20, QS_SENDMESSAGE);
                MSG msg;
                PeekMessageW(&msg, null, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
            }
        }
        if(!opened) {
            return log_win32_error(L"OpenClipboard", last_err);
        }
        DEFER(CloseClipboard());

        CHK_BOOL(EmptyClipboard());
        CHK_NULL(SetClipboardData(CF_UNICODETEXT, handle));

        free_handle.cancel();
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_window_text(HWND hwnd, std::wstring &text)
    {
        // empty text isn't an error (0 with no last error)
        SetLastError(0);
        int len = GetWindowTextLengthW(hwnd);
        if(len == 0) {
            DWORD err = GetLastError();
            if(err != 0) {
                return HRESULT_FROM_WIN32(err);
            }
            text.clear();
            return S_OK;
        }

        std::wstring t(static_cast<size_t>(len) + 1, 0);

        SetLastError(0);
        int got = GetWindowTextW(hwnd, t.data(), len + 1);
        if(got == 0 && GetLastError() != 0) {
            return HRESULT_FROM_WIN32(GetLastError());
        }

        // the text can change between the two calls
        t.resize(static_cast<size_t>(got));
        text = std::move(t);
        return S_OK;
    }
    //////////////////////////////////////////////////////////////////////

    HRESULT check_can_allocate(uint64 bytes)
    {
        LOG_CONTEXT("memory");

        uint64 const headroom = 64llu << 20;
        if(bytes > static_cast<uint64>(PTRDIFF_MAX) - headroom) {
            return E_OUTOFMEMORY;
        }

        // small allocations skip the VirtualAlloc probe when commit headroom is plentiful
        if(bytes < (16llu << 20)) {
            MEMORYSTATUSEX ms{ sizeof(ms) };
            if(GlobalMemoryStatusEx(&ms) && ms.ullAvailPageFile >= bytes + headroom) {
                return S_OK;
            }
        }

        // see if it can be committed right now (respects job limits, pagefile size etc), with
        // some room to spare for everything else - commit without touching is cheap
        void *probe = VirtualAlloc(null, static_cast<size_t>(bytes + headroom), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if(probe == null) {
            LOG_WARN(L"Can't allocate {} MB: {}", bytes >> 20, windows_error_message(GetLastError()));
            return E_OUTOFMEMORY;
        }
        VirtualFree(probe, 0, MEM_RELEASE);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT resize_buffer(std::vector<byte> &buffer, uint64 size)
    {
        // growing needs old + new momentarily if already populated; reserve exact size to avoid 1.5x over-allocation
        if(size > buffer.capacity()) {
            uint64 needed = size + (buffer.empty() ? 0 : static_cast<uint64>(buffer.capacity()));
            CHK_HR(check_can_allocate(needed));
            buffer.reserve(static_cast<size_t>(size));
        }
        buffer.resize(static_cast<size_t>(size));
        return S_OK;
    }
}
