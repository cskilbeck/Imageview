//////////////////////////////////////////////////////////////////////

#include "pch.h"

LOG_CONTEXT("settings");

namespace imageview
{
    settings_t settings;

    settings_t default_settings;

    bool settings_purged{ false };
}

//////////////////////////////////////////////////////////////////////

namespace
{
    using namespace imageview;

    //////////////////////////////////////////////////////////////////////
    // registry key for settings (HKCU), test automation can redirect it

    std::wstring const &registry_key()
    {
        static std::wstring const key = []() {
#if IMAGEVIEW_AUTOMATION
            if(automation::enabled() && !automation::settings_key_override().empty()) {
                return automation::settings_key_override();
            }
#endif
            return std::wstring(L"Software\\ImageView");
        }();
        return key;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT load_registry_string(HKEY hk, wchar_t const *name, std::wstring &result)
    {
        // returns S_FALSE if the value doesn't exist (so the default is kept)
        for(int attempt = 0; attempt < 3; ++attempt) {

            DWORD cbsize = 0;
            LSTATUS status = RegGetValueW(hk, null, name, RRF_RT_REG_SZ, null, null, &cbsize);
            if(status == ERROR_FILE_NOT_FOUND) {
                return S_FALSE;
            }
            CHK_LSTATUS(status);

            constexpr DWORD max_registry_string_bytes = 64 * 1024;
            if(cbsize > max_registry_string_bytes) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }

            result.resize(cbsize / sizeof(wchar) + 1);
            cbsize = static_cast<DWORD>(result.size() * sizeof(wchar));

            status = RegGetValueW(hk, null, name, RRF_RT_REG_SZ, null, result.data(), &cbsize);
            if(status == ERROR_MORE_DATA) {
                continue;    // it changed size between the two calls
            }
            CHK_LSTATUS(status);

            // cbsize includes the terminator
            result.resize(cbsize / sizeof(wchar));
            while(!result.empty() && result.back() == 0) {
                result.pop_back();
            }
            return S_OK;
        }
        return HRESULT_FROM_WIN32(ERROR_MORE_DATA);
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT save_registry_string(HKEY hk, wchar_t const *name, std::wstring const &s)
    {
        CHK_LSTATUS(RegSetValueExW(hk,
                                   name,
                                   0,
                                   REG_SZ,
                                   reinterpret_cast<byte const *>(s.c_str()),
                                   static_cast<DWORD>((s.size() + 1) * sizeof(wchar))));
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // closes an HKEY when it goes out of scope

    struct reg_key_t
    {
        HKEY hk{ null };

        reg_key_t() = default;
        reg_key_t(reg_key_t const &) = delete;
        reg_key_t &operator=(reg_key_t const &) = delete;

        ~reg_key_t()
        {
            if(hk != null) {
                RegCloseKey(hk);
            }
        }
    };

    //////////////////////////////////////////////////////////////////////

    HRESULT delete_registry_key(std::wstring const &path)
    {
        LSTATUS status = RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
        if(status == ERROR_FILE_NOT_FOUND) {
            return S_OK;
        }
        CHK_LSTATUS(status);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT parse_section(std::wstring const &value, settings_t::section_t &setting)
    {
        if(_wcsicmp(value.c_str(), L"expanded") == 0) {
            setting = true;
            return S_OK;
        } else if(_wcsicmp(value.c_str(), L"collapsed") == 0) {
            setting = false;
            return S_OK;
        }
        return E_INVALIDARG;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT parse_bool(std::wstring const &value, bool &setting)
    {
        if(_wcsicmp(value.c_str(), L"true") == 0) {
            setting = true;
            return S_OK;
        } else if(_wcsicmp(value.c_str(), L"false") == 0) {
            setting = false;
            return S_OK;
        }
        return E_INVALIDARG;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT parse_uint(std::wstring const &value, uint &setting)
    {
        wchar const *s = value.c_str();
        while(*s == L' ' || *s == L'\t' || *s == L'\r' || *s == L'\n') {
            ++s;
        }
        if(*s == 0 || *s == L'-') {
            return E_INVALIDARG;
        }
        errno = 0;
        wchar *ep = null;
        unsigned long x = std::wcstoul(s, &ep, 10);
        if(errno != ERANGE && ep != s && *ep == 0 && x <= UINT_MAX) {
            setting = static_cast<uint>(x);
            return S_OK;
        }
        return E_INVALIDARG;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT parse_int(std::wstring const &value, int &setting)
    {
        errno = 0;
        wchar *ep = null;
        long x = std::wcstol(value.c_str(), &ep, 10);
        if(errno != ERANGE && ep != value.c_str() && *ep == 0) {
            setting = static_cast<int>(x);
            return S_OK;
        }
        return E_INVALIDARG;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT parse_ranged(std::wstring const &value, settings_t::ranged_t &setting, uint min_value, uint max_value)
    {
        uint x;
        CHK_HR(parse_uint(value, x));
        if(x < min_value || x > max_value) {
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        setting = x;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT parse_color24(std::wstring const &value, settings_t::color_t &setting)
    {
        if(value.size() != 6) {
            return E_INVALIDARG;
        }
        CHK_HR(color_from_string(value.c_str(), setting));
        setting |= 0xff000000;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT parse_color32(std::wstring const &value, settings_t::color_t &setting)
    {
        CHK_HR(color_from_string(value.c_str(), setting));
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    template <typename T>
    HRESULT parse_enum(std::wstring const &value, T &setting, settings_ui::enum_id_map const &valid_values)
    {
        uint x;
        CHK_HR(parse_uint(value, x));
        if(!valid_values.contains(x)) {
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        setting = static_cast<T>(x);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    template <typename T> HRESULT parse_binary(std::wstring const &value, T &setting)
    {
        if(value.size() != sizeof(T) * 2) {
            return E_INVALIDARG;
        }
        byte *b = reinterpret_cast<byte *>(&setting);
        for(size_t i = 0; i < value.size(); i += 2) {
            int h;
            int l;
            CHK_HR(nibble_from_char(value[i], h));
            CHK_HR(nibble_from_char(value[i + 1], l));
            *b++ = static_cast<byte>((h << 4) | l);
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    template <> HRESULT parse_binary(std::wstring const &value, std::wstring &setting)
    {
        setting = value;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    template <> HRESULT parse_binary(std::wstring const &value, RECT &setting)
    {
        std::vector<std::wstring> tokens;
        tokenize(value, tokens, L",", tokenize_option::discard_empty);
        if(tokens.size() != 4) {
            return E_INVALIDARG;
        }
        int *l = reinterpret_cast<int *>(&setting);
        for(size_t i = 0; i < 4; ++i) {
            CHK_HR(parse_int(tokens[i], *l));
            l += 1;
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT to_string_section(settings_t::section_t const &setting, std::wstring &result)
    {
        if(setting) {
            result = std::wstring{ L"expanded" };
        } else {
            result = std::wstring{ L"collapsed" };
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT to_string_bool(bool const &setting, std::wstring &result)
    {
        if(setting) {
            result = std::wstring{ L"true" };
        } else {
            result = std::wstring{ L"false" };
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT to_string_uint(uint const &setting, std::wstring &result)
    {
        result = std::format(L"{:d}", setting);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT to_string_ranged(settings_t::ranged_t const &setting, std::wstring &result)
    {
        return to_string_uint(static_cast<uint const &>(setting), result);
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT to_string_color24(settings_t::color_t const &setting, std::wstring &result)
    {
        result = color24_to_string(setting);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT to_string_color32(settings_t::color_t const &setting, std::wstring &result)
    {
        result = color32_to_string(setting);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT to_string_enum(uint const &setting, std::wstring &result)
    {
        return to_string_uint(static_cast<uint const &>(setting), result);
    }

    //////////////////////////////////////////////////////////////////////

    template <typename T> HRESULT to_string_binary(T const &setting, std::wstring &result)
    {
        size_t size = sizeof(T);
        result.resize(size * 2);
        byte const *b = reinterpret_cast<byte const *>(&setting);
        auto it = result.begin();
        for(size_t i = 0; i < size; ++i) {
            std::format_to_n(it, 2, L"{:02X}", b[i]);
            it += 2;
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    template <> HRESULT to_string_binary(std::wstring const &setting, std::wstring &result)
    {
        result = setting;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    template <> HRESULT to_string_binary(RECT const &setting, std::wstring &result)
    {
        result = std::format(L"{:d},{:d},{:d},{:d}", setting.left, setting.top, setting.right, setting.bottom);
        return S_OK;
    }
}

namespace imageview
{
    //////////////////////////////////////////////////////////////////////

    HRESULT delete_settings_from_registry()
    {
        CHK_HR(delete_registry_key(registry_key()));
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // load the settings

    HRESULT settings_t::load()
    {
        *this = default_settings;

        reg_key_t key;
        LSTATUS status = RegOpenKeyExW(HKEY_CURRENT_USER, registry_key().c_str(), 0, KEY_READ, &key.hk);
        if(status == ERROR_FILE_NOT_FOUND) {
            return S_OK;    // nothing saved yet, keep the defaults
        }
        CHK_LSTATUS(status);

#include "settings_reset_decls.h"

// a missing value keeps the default, an unreadable or invalid one is logged and keeps the default
// parse into a temp so a partial parse can't leave a half-written value
#define LOAD_SETTING_PARSE(name, parse_expr)                                                            \
    {                                                                                                   \
        std::wstring s;                                                                                 \
        HRESULT load_hr = load_registry_string(key.hk, L#name, s);                                      \
        if(FAILED(load_hr)) {                                                                           \
            LOG_ERROR(L"Can't read setting {}: {}", L#name, windows_error_message(load_hr));            \
        } else if(load_hr == S_OK) {                                                                    \
            auto tmp = name;                                                                            \
            if(SUCCEEDED(parse_expr)) {                                                                 \
                name = tmp;                                                                             \
            } else {                                                                                    \
                LOG_ERROR(L"Ignoring invalid setting {} = '{}'", L#name, s);                            \
            }                                                                                           \
        }                                                                                               \
    }

#define LOAD_SETTING(name, type) LOAD_SETTING_PARSE(name, parse_##type(s, tmp))

#define DECL_SETTING_SECTION(name, string_id) LOAD_SETTING(name, section)

#define DECL_SETTING_BOOL(name, string_id, value) LOAD_SETTING(name, bool)

#define DECL_SETTING_UINT(name, string_id, value) LOAD_SETTING(name, uint)

#define DECL_SETTING_COLOR24(name, string_id, rgba) LOAD_SETTING(name, color24)

#define DECL_SETTING_COLOR32(name, string_id, rgba) LOAD_SETTING(name, color32)

#define DECL_SETTING_ENUM(name, string_id, type, enum_names, value) \
    LOAD_SETTING_PARSE(name, parse_enum(s, tmp, settings_ui::enum_names))

#define DECL_SETTING_RANGED(name, string_id, value, min, max) LOAD_SETTING_PARSE(name, parse_ranged(s, tmp, min, max))

#define DECL_SETTING_BINARY(name, string_id, type, ...) LOAD_SETTING(name, binary)

#include "settings_fields.h"

#undef LOAD_SETTING
#undef LOAD_SETTING_PARSE

        sanitize();

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // fix up values which parse ok but aren't usable

    void settings_t::sanitize(bool check_window_placement)
    {
        // checkerboard size is shifted by this, UI cycles it through 0..7
        if(grid_multiplier > 7) {
            grid_multiplier = 1;
        }

        // window placement comes from the registry as raw bytes
        if(check_window_placement) {
            window_placement.length = sizeof(WINDOWPLACEMENT);
            RECT const &r = window_placement.rcNormalPosition;
            int64 w = static_cast<int64>(r.right) - static_cast<int64>(r.left);
            int64 h = static_cast<int64>(r.bottom) - static_cast<int64>(r.top);
            if(w <= 0 || h <= 0 || w > 32768 || h > 32768) {
                window_placement.rcNormalPosition = {};
                first_run = true;    // so the default size and position are used
            }
        }
    }

    //////////////////////////////////////////////////////////////////////
    // save the settings

    HRESULT settings_t::save()
    {
        reg_key_t key;
        CHK_LSTATUS(
            RegCreateKeyExW(HKEY_CURRENT_USER, registry_key().c_str(), 0, null, 0, KEY_WRITE, null, &key.hk, null));

#include "settings_reset_decls.h"

#define SAVE_SETTING(name, type)                         \
    {                                                    \
        std::wstring s;                                  \
        CHK_HR(to_string_##type(name, s));               \
        CHK_HR(save_registry_string(key.hk, L#name, s)); \
    }

#define DECL_SETTING_SECTION(name, string_id) SAVE_SETTING(name, section)

#define DECL_SETTING_BOOL(name, string_id, value) SAVE_SETTING(name, bool)

#define DECL_SETTING_UINT(name, string_id, value) SAVE_SETTING(name, uint)

#define DECL_SETTING_COLOR24(name, string_id, bgr) SAVE_SETTING(name, color24)

#define DECL_SETTING_COLOR32(name, string_id, abgr) SAVE_SETTING(name, color32)

#define DECL_SETTING_ENUM(name, string_id, type, enum_names, value) SAVE_SETTING(name, enum)

#define DECL_SETTING_RANGED(name, string_id, value, min, max) SAVE_SETTING(name, ranged)

#define DECL_SETTING_BINARY(name, string_id, type, ...) SAVE_SETTING(name, binary)

#include "settings_fields.h"

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // get all settings as name, string value pairs (same format as the registry)

    HRESULT settings_t::get_all(std::vector<std::pair<std::wstring, std::wstring>> &values) const
    {
        values.clear();

#include "settings_reset_decls.h"

#define GET_SETTING(name, type)                \
    {                                          \
        std::wstring s;                        \
        CHK_HR(to_string_##type(name, s));     \
        values.emplace_back(L#name, s);        \
    }

#define DECL_SETTING_SECTION(name, string_id) GET_SETTING(name, section)

#define DECL_SETTING_BOOL(name, string_id, value) GET_SETTING(name, bool)

#define DECL_SETTING_UINT(name, string_id, value) GET_SETTING(name, uint)

#define DECL_SETTING_COLOR24(name, string_id, bgr) GET_SETTING(name, color24)

#define DECL_SETTING_COLOR32(name, string_id, abgr) GET_SETTING(name, color32)

#define DECL_SETTING_ENUM(name, string_id, type, enum_names, value) GET_SETTING(name, enum)

#define DECL_SETTING_RANGED(name, string_id, value, min, max) GET_SETTING(name, ranged)

#define DECL_SETTING_BINARY(name, string_id, type, ...) GET_SETTING(name, binary)

#include "settings_fields.h"

#undef GET_SETTING

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // set a setting by name from a string value (same format as the registry)

    HRESULT settings_t::set_value(std::wstring const &setting_name, std::wstring const &new_value)
    {
#include "settings_reset_decls.h"

#define SET_SETTING_PARSE(name, parse_expr)                                          \
    if(_wcsicmp(setting_name.c_str(), L#name) == 0) {                                \
        auto tmp = name;                                                             \
        CHK_HR(parse_expr);                                                          \
        name = tmp;                                                                  \
        sanitize(_wcsicmp(setting_name.c_str(), L"window_placement") == 0);          \
        return S_OK;                                                                 \
    }

#define SET_SETTING(name, type) SET_SETTING_PARSE(name, parse_##type(new_value, tmp))

#define DECL_SETTING_SECTION(name, string_id) SET_SETTING(name, section)

#define DECL_SETTING_BOOL(name, string_id, value) SET_SETTING(name, bool)

#define DECL_SETTING_UINT(name, string_id, value) SET_SETTING(name, uint)

#define DECL_SETTING_COLOR24(name, string_id, bgr) SET_SETTING(name, color24)

#define DECL_SETTING_COLOR32(name, string_id, abgr) SET_SETTING(name, color32)

#define DECL_SETTING_ENUM(name, string_id, type, enum_names, value) \
    SET_SETTING_PARSE(name, parse_enum(new_value, tmp, settings_ui::enum_names))

#define DECL_SETTING_RANGED(name, string_id, value, min, max) \
    SET_SETTING_PARSE(name, parse_ranged(new_value, tmp, min, max))

#define DECL_SETTING_BINARY(name, string_id, type, ...) SET_SETTING(name, binary)

#include "settings_fields.h"

#undef SET_SETTING
#undef SET_SETTING_PARSE

        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }
}
