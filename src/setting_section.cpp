//////////////////////////////////////////////////////////////////////
// A separator controller which does nothing

#include "pch.h"

LOG_CONTEXT("SECTION");

namespace
{
    using namespace imageview::settings_ui;

    //////////////////////////////////////////////////////////////////////
    // SECTION setting \ WM_CTLCOLOR

    HBRUSH on_ctl_color_section(HWND hwnd, HDC hdc, HWND hwndChild, int type)
    {
        SetBkColor(hdc, GetSysColor(COLOR_3DFACE));
        return GetSysColorBrush(COLOR_3DFACE);
    }

    //////////////////////////////////////////////////////////////////////
    // expand or collapse a section

    void toggle_section(HWND hwnd)
    {
        section_setting &setting = get_controller<section_setting>(hwnd);

        setting.expanded = !setting.expanded;

        if(setting.expanded) {
            setting.target_height = setting.expanded_height;
        } else {
            setting.target_height = setting.banner_height;
        }

        HWND tab = GetParent(hwnd);

        // WM_USER posted to the settings page toggles section expand/collapse

        PostMessage(tab, WM_USER, 0, reinterpret_cast<LPARAM>(&setting));
        post_new_settings();
    }

    //////////////////////////////////////////////////////////////////////
    // SECTION setting \ WM_LBUTTONDOWN/DBLCLK (clicks just outside the header button)

    void on_lbuttondown_setting_section(HWND hwnd, BOOL fDoubleClick, int x, int y, UINT keyFlags)
    {
        toggle_section(hwnd);
    }

    //////////////////////////////////////////////////////////////////////
    // SECTION setting \ WM_COMMAND - the header is a button so it works with the keyboard too

    void on_command_setting_section(HWND hwnd, int id, HWND hwndCtl, UINT codeNotify)
    {
        if(id == IDC_STATIC_SETTING_NAME && (codeNotify == BN_CLICKED || codeNotify == BN_DOUBLECLICKED)) {
            toggle_section(hwnd);
        }
    }

    //////////////////////////////////////////////////////////////////////
    // SECTION setting \ WM_DRAWITEM - looks like a centered label, plus a focus rect

    void on_drawitem_setting_section(DRAWITEMSTRUCT const *dis)
    {
        if(dis->CtlID != IDC_STATIC_SETTING_NAME) {
            return;
        }
        RECT rc = dis->rcItem;
        FillRect(dis->hDC, &rc, GetSysColorBrush(COLOR_3DFACE));

        wchar text[256]{};
        GetWindowTextW(dis->hwndItem, text, _countof(text));

        HFONT font = reinterpret_cast<HFONT>(SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0));
        HGDIOBJ old_font = SelectObject(dis->hDC, font);
        SetBkMode(dis->hDC, TRANSPARENT);
        SetTextColor(dis->hDC, GetSysColor(COLOR_WINDOWTEXT));
        DrawTextW(dis->hDC, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dis->hDC, old_font);

        if((dis->itemState & ODS_FOCUS) != 0 && (dis->itemState & ODS_NOFOCUSRECT) == 0) {
            InflateRect(&rc, -1, -1);
            DrawFocusRect(dis->hDC, &rc);
        }
    }
}

namespace imageview::settings_ui
{
    std::list<section_setting *> section_setting::sections;

    //////////////////////////////////////////////////////////////////////

    void section_setting::setup_controls(HWND hwnd)
    {
        setting_controller::setup_controls(hwnd);

        sections.push_back(this);
    }

    //////////////////////////////////////////////////////////////////////
    // SECTION setting \ DLGPROC

    INT_PTR section_dlgproc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch(msg) {

            HANDLE_MSG(dlg, WM_CTLCOLORSTATIC, on_ctl_color_section);
            HANDLE_MSG(dlg, WM_INITDIALOG, on_initdialog_setting);
            HANDLE_MSG(dlg, WM_LBUTTONDOWN, on_lbuttondown_setting_section);
            HANDLE_MSG(dlg, WM_LBUTTONDBLCLK, on_lbuttondown_setting_section);
            HANDLE_MSG(dlg, WM_COMMAND, on_command_setting_section);

        case WM_DRAWITEM:
            on_drawitem_setting_section(reinterpret_cast<DRAWITEMSTRUCT const *>(lParam));
            return TRUE;
        }
        return setting_base_dlgproc(dlg, msg, wParam, lParam);
    }
}
