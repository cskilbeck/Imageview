#pragma once

namespace imageview
{
    HRESULT check_filetype_handler(bool all_users, bool &is_installed);
    HRESULT install_filetype_handler(bool all_users);
    HRESULT remove_filetype_handler(bool all_users);
}
