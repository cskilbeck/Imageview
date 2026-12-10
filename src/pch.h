//////////////////////////////////////////////////////////////////////
// ImageView is tiny so stuffing all the headers into a single precompiled header makes sense

#pragma once

//////////////////////////////////////////////////////////////////////
// Logging

#if defined(_DEBUG)
#define LOG_ENABLED 1
#else
#define LOG_ENABLED 0
#endif

//////////////////////////////////////////////////////////////////////
// ANSI not supported

#if !defined(UNICODE)
#error UNICODE only
#endif

//////////////////////////////////////////////////////////////////////
// 32 bit not supported

#if !defined(_WIN64)
#error 64 bit only
#endif

//////////////////////////////////////////////////////////////////////
// Set SLOW_THINGS_DOWN to 1 to add some pauses to load_file and scan_folder for testing thread stuff

#define SLOW_THINGS_DOWN 0

//////////////////////////////////////////////////////////////////////
// USE_DIRECTCOMPOSITION = 1 to use DirectComposition (cmake -DIMAGEVIEW_DIRECTCOMPOSITION=ON)
// This makes Windows 8 the required OS version
//
// We _could_ check OS version and load the DirectComposition stuff
// dynamically but nah

#if !defined(USE_DIRECTCOMPOSITION)
#define USE_DIRECTCOMPOSITION 0
#endif

//////////////////////////////////////////////////////////////////////

#if USE_DIRECTCOMPOSITION
#define _WIN32_WINNT _WIN32_WINNT_WIN8
#define NTDDI_VERSION NTDDI_WIN8
#else
#define _WIN32_WINNT _WIN32_WINNT_WIN7
#define NTDDI_VERSION NTDDI_WIN7
#endif

#include <winsdkver.h>

//////////////////////////////////////////////////////////////////////
// MediaFoundation guids are required for checking HEIF support

#define MF_INIT_GUIDS

//////////////////////////////////////////////////////////////////////
// All the Windows

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <Windows.h>
#include <windowsx.h>
#include <Uxtheme.h>
#include <CommCtrl.h>
#include <CommDlg.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <hidusage.h>
#include <wrl/client.h>
#include <comdef.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <DirectXMath.h>
#include <wincodec.h>
#include <Commctrl.h>
#include <Shlobj.h>
#include <mfapi.h>
#include <d2d1.h>
#include <dwrite_1.h>
#include <strsafe.h>
#include <shobjidl_core.h>
#include <wincodec.h>
#include <wincodecsdk.h>
#include <propkey.h>
#include <pathcch.h>
#include <psapi.h>
#include <tlhelp32.h>

using namespace DirectX;
using Microsoft::WRL::ComPtr;

//////////////////////////////////////////////////////////////////////
// Old std lib

#include <stdio.h>
#include <math.h>

//////////////////////////////////////////////////////////////////////
// New std lib

#include <string>
#include <format>
#include <functional>
#include <deque>
#include <condition_variable>
#include <unordered_set>
#include <algorithm>
#include <mutex>
#include <vector>
#include <set>
#include <map>
#include <unordered_map>
#include <stack>
#include <numbers>
#include <atomic>
#include <thread>
#include <cmath>

//////////////////////////////////////////////////////////////////////
// Resource IDs

#include "../resources/resource.h"

//////////////////////////////////////////////////////////////////////
// Local

#pragma warning(disable : 4100)

#include "types.h"
#include "ansi.h"
#include "log.h"
#include "util.h"
#include "defer.h"
#include "rect.h"
#include "file.h"
#include "dialogs.h"
#include "drag_drop.h"
#include "font_loader.h"
#include "timer.h"
#include "thread_pool.h"
#include "image.h"
#include "tiles.h"
#include "settings.h"
#include "hotkeys.h"
#include "scrollbar.h"
#include "app.h"
#include "tab_page.h"
#include "tab_explorer.h"
#include "tab_hotkeys.h"
#include "tab_about.h"
#include "tab_relaunch.h"
#include "tab_settings.h"
#include "settings_dialog.h"
#include "setting_controller.h"
#include "setting_section.h"
#include "setting_bool.h"
#include "setting_enum.h"
#include "setting_color.h"
#include "setting_ranged.h"
#include "d3d.h"
#include "recent_files.h"
#include "file_types_handler.h"
#include "automation.h"
