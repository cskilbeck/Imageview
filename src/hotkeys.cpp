#include "pch.h"

//////////////////////////////////////////////////////////////////////

namespace
{
    HKL keyboard_layout;

    HRESULT get_key_text(WORD key, BYTE modifiers, std::wstring &text)
    {
        using imageview::localize;

        std::wstring key_name;

        wchar key_name_buffer[256]{};

        if((modifiers & FVIRTKEY) == 0) {
            // character accelerator (not a virtual key code)
            switch(key) {
            case L',':
                key_name = localize(IDS_KEYNAME_COMMA);
                break;
            case L'.':
                key_name = localize(IDS_KEYNAME_PERIOD);
                break;
            default:
                if(key >= 0x20 && key < 0x7f) {
                    key_name.assign(1, static_cast<wchar>(key));
                } else {
                    key_name = std::format(L"0x{:02X}", key);
                }
                break;
            }
        } else {
            switch(key) {

            case VK_LEFT:
                key_name = localize(IDS_KEYNAME_LEFT);
                break;
            case VK_RIGHT:
                key_name = localize(IDS_KEYNAME_RIGHT);
                break;
            case VK_UP:
                key_name = localize(IDS_KEYNAME_UP);
                break;
            case VK_DOWN:
                key_name = localize(IDS_KEYNAME_DOWN);
                break;
            case VK_PRIOR:
                key_name = localize(IDS_KEYNAME_PAGEUP);
                break;
            case VK_NEXT:
                key_name = localize(IDS_KEYNAME_PAGEDOWN);
                break;
            case VK_OEM_COMMA:
                key_name = localize(IDS_KEYNAME_COMMA);
                break;
            case VK_OEM_PERIOD:
                key_name = localize(IDS_KEYNAME_PERIOD);
                break;

            default:
                // _EX gives 0xE0xx for extended keys: without bit 24 GetKeyNameText names the numpad
                // key which shares the scan code (Left arrow comes out as "Num 4")
                uint scan_code = MapVirtualKeyExW(key, MAPVK_VK_TO_VSC_EX, keyboard_layout);
                LONG lparam = static_cast<LONG>((scan_code & 0xff) << 16);
                if((scan_code & 0xff00) == 0xe000) {
                    lparam |= 1 << 24;
                }
                int len = GetKeyNameTextW(lparam, key_name_buffer, _countof(key_name_buffer));
                if(len > 0) {
                    key_name.assign(key_name_buffer, static_cast<size_t>(len));
                } else {
                    key_name = std::format(L"0x{:02X}", key);
                }
                break;
            }
        }

        std::wstring key_label;

        auto append = [&](std::wstring &a, std::wstring const &b) {
            if(!a.empty()) {
                a.append(L"-");
            }
            a.append(b);
        };

        if(modifiers & FCONTROL) {
            append(key_label, localize(IDS_KEYNAME_CTRL));
        }

        if(modifiers & FSHIFT) {
            append(key_label, localize(IDS_KEYNAME_SHIFT));
        }

        if(modifiers & FALT) {
            append(key_label, localize(IDS_KEYNAME_ALT));
        }

        append(key_label, key_name);

        text = key_label;
        return S_OK;
    }
}

//////////////////////////////////////////////////////////////////////

namespace imageview::hotkeys
{
    HACCEL accelerators{ null };
    std::vector<ACCEL> accelerator_table;
    std::map<uint, std::wstring> hotkey_text;

    // load the accelerator table from the resource
    // load any modifications from the registry

    HRESULT load()
    {
        // load the accelerator table and get all the ACCEL structures

        CHK_NULL(accelerators = LoadAcceleratorsW(imageview::app::instance, MAKEINTRESOURCE(IDR_ACCELERATORS_EN_UK)));

        UINT num_accelerators = CopyAcceleratorTableW(accelerators, null, 0);

        if(num_accelerators == 0) {
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }
        accelerator_table.resize(num_accelerators);

        UINT num_accelerators_got = CopyAcceleratorTableW(accelerators, accelerator_table.data(), num_accelerators);

        if(num_accelerators_got != num_accelerators) {
            accelerator_table.clear();
            return HRESULT_FROM_WIN32(ERROR_NOT_ALL_ASSIGNED);
        }

        // make a string for each hotkey (e.g. "Ctrl-N")

        hotkey_text.clear();
        keyboard_layout = GetKeyboardLayout(GetCurrentThreadId());

        for(auto const &a : accelerator_table) {

            wchar const *separator = L"";

            std::wstring text = hotkey_text[a.cmd];

            if(!text.empty()) {
                separator = L",";
            }
            std::wstring key_name;
            CHK_HR(get_key_text(a.key, a.fVirt, key_name));

            hotkey_text[a.cmd] = std::format(L"{}{}{}", text, separator, key_name);
        }
        LOG_CONTEXT("hotkeys");
        for(auto const &a : accelerator_table) {
            LOG_DEBUG(L"{}:{}", a.cmd, hotkey_text[a.cmd]);
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_hotkey_text(uint id, std::wstring &text)
    {
        auto found = hotkey_text.find(id);

        if(found != hotkey_text.end()) {

            text = found->second;
            return S_OK;
        }

        return S_FALSE;
    }
}