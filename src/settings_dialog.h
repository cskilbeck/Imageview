#pragma once

namespace imageview::settings_ui
{
    HRESULT show_settings_dialog(HWND app_hwnd, uint tab_id);

    bool handle_dialog_message(MSG *msg);

    void new_settings_update();

    void update();

    // true if update() needs calling again next frame
    bool is_animating();

    // null if it's not open
    HWND dialog_window();
}
