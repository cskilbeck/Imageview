//////////////////////////////////////////////////////////////////////
// explorer page

#include "pch.h"

namespace
{
    using namespace imageview;

    // these have to be zero and one, in this order

    enum all_current_users_combo_id
    {
        current_user = 0,
        all_users = 1
    };

    //////////////////////////////////////////////////////////////////////

    void clear_message(HWND hwnd)
    {
        SetWindowTextW(GetDlgItem(hwnd, IDC_STATIC_EXPLORER_STATUS), L"");
        KillTimer(hwnd, 1);
    }

    //////////////////////////////////////////////////////////////////////

    void show_message(HWND hwnd, uint timeout, std::wstring const &msg)
    {
        SetWindowTextW(GetDlgItem(hwnd, IDC_STATIC_EXPLORER_STATUS), msg.c_str());
        if(timeout != 0) {
            SetTimer(hwnd, 1, timeout, null);
        }
    }

    //////////////////////////////////////////////////////////////////////

    bool is_all_users(HWND dlg)
    {
        return ComboBox_GetCurSel(GetDlgItem(dlg, IDC_COMBO_EXPLORER_ALL_USERS)) == all_users;
    }

    //////////////////////////////////////////////////////////////////////

    void update_controls(HWND dlg)
    {
        uint show_elevate_button = SW_HIDE;
        bool enable_add_remove = true;
        bool all_users_selected = is_all_users(dlg);

        // this will fail if we're trying to check all users and we're not elevated, but that's ok
        bool is_installed = true;
        check_filetype_handler(all_users_selected, is_installed);

        if(!app::is_elevated && all_users_selected) {

            show_elevate_button = SW_SHOW;
            enable_add_remove = false;
        }

        EnableWindow(GetDlgItem(dlg, IDC_BUTTON_EXPLORER_ADD_FILE_TYPES), !is_installed && enable_add_remove);
        EnableWindow(GetDlgItem(dlg, IDC_BUTTON_EXPLORER_REMOVE_FILE_TYPES), is_installed && enable_add_remove);
        EnableWindow(GetDlgItem(dlg, IDC_BUTTON_EXPLORER_PURGE_REGISTRY), enable_add_remove);

        ShowWindow(GetDlgItem(dlg, IDC_STATIC_EXPLORER_REQUIRES_ADMIN), show_elevate_button);
        ShowWindow(GetDlgItem(dlg, IDC_BUTTON_EXPLORER_RESTART_AS_ADMIN), show_elevate_button);
    }

    //////////////////////////////////////////////////////////////////////

    BOOL on_initdialog_explorer(HWND hwnd, HWND hwndFocus, LPARAM lParam)
    {
        HWND combo = GetDlgItem(hwnd, IDC_COMBO_EXPLORER_ALL_USERS);
        ComboBox_InsertString(combo, current_user, localize(IDS_CURRENT_USER).c_str());    // Current User is index 0
        ComboBox_InsertString(combo, all_users, localize(IDS_ALL_USERS).c_str());          // All Users is index 1
        ComboBox_SetCurSel(combo, app::is_elevated ? all_users : current_user);
        update_controls(hwnd);
        return false;
    }

    //////////////////////////////////////////////////////////////////////
    // EXPLORER page \ WM_COMMAND

    void on_command_explorer(HWND hwnd, int id, HWND hwndCtl, UINT codeNotify)
    {
        switch(id) {

        case IDC_COMBO_EXPLORER_ALL_USERS: {
            update_controls(hwnd);
        } break;

        case IDC_BUTTON_EXPLORER_ADD_FILE_TYPES: {
            install_filetype_handler(is_all_users(hwnd));
            update_controls(hwnd);
            show_message(hwnd, 2000, localize(IDS_ADDED_FILE_TYPES));
        } break;

        case IDC_BUTTON_EXPLORER_REMOVE_FILE_TYPES: {
            remove_filetype_handler(is_all_users(hwnd));
            update_controls(hwnd);
            show_message(hwnd, 2000, localize(IDS_REMOVED_FILE_TYPES));
        } break;

        case IDC_BUTTON_EXPLORER_RESTART_AS_ADMIN: {
            PostMessageW(app::window, app::WM_RELAUNCH_AS_ADMIN, 0, 0);
            SendMessageW(GetParent(hwnd), WM_COMMAND, MAKEWPARAM(IDCANCEL, 0), 0);
        } break;

        case IDC_BUTTON_EXPLORER_PURGE_REGISTRY: {
            if(MessageBox(hwnd,
                          localize(IDS_REALLY_PURGE).c_str(),
                          localize(IDS_AppName).c_str(),
                          MB_YESNO | MB_ICONQUESTION) == IDYES) {
                remove_filetype_handler(false);
                if(app::is_elevated) {
                    remove_filetype_handler(true);
                }
                delete_settings_from_registry();
                update_controls(hwnd);
                show_message(hwnd, 2000, localize(IDS_PURGED_EVERYTHING));
                settings_purged = true;
            }
        } break;
        }
    }

    //////////////////////////////////////////////////////////////////////
    // EXPLORER page \ WM_TIMER

    void on_timer_explorer(HWND hwnd, UINT id)
    {
        clear_message(hwnd);
    }
}

namespace imageview::settings_ui
{
    //////////////////////////////////////////////////////////////////////
    // EXPLORER page \ DLGPROC

    INT_PTR explorer_dlgproc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch(msg) {
            HANDLE_MSG(dlg, WM_INITDIALOG, on_initdialog_explorer);
            HANDLE_MSG(dlg, WM_COMMAND, on_command_explorer);
            HANDLE_MSG(dlg, WM_TIMER, on_timer_explorer);
        }
        return ctlcolor_base(dlg, msg, wParam, lParam);
    }
}
