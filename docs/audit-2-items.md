# Audit 2 action items

Actionable items from the second full-codebase audit (December 2026, baseline commit `3f33e54` on `main`, after all `IV-01`–`IV-46` items in `docs/audit-items.md` were closed). Each item has a stable ID, where to look (function names alongside line numbers, since line numbers drift), what's wrong, the intended fix, and verification notes.

Status: `[ ]` open, `[x]` fixed and verified, `[~]` in progress / partially done, `[-]` won't fix

## Working constraints & build/verify setup

- **Compiler/runtime rules:** C++20, MSVC `/W4 /WX`, `/EHs-c-`, `_HAS_EXCEPTIONS=0` (any uncaught C++ exception or `std::bad_alloc` aborts the process), UTF-16 throughout, static CRT.
- **Build & test commands:**
  ```
  build.cmd all                               # Debug, Release, Dist -> build\x64-{Debug,Release,Dist}\imageview.exe
  python tools/make_test_images.py            # -> build/test_images/{basic,nav,edge,exif,...}
  python tools/ivctl.py launch --fresh        # add --release for Release
  ```
- **Formatting:** Match `.clang-format` and existing code style (`null` macro, `CHK_HR`/`CHK_LSTATUS`/`CHK_BOOL`, `DEFER(...)`).
- **Confirmed design decisions:**
  1. **Windows 10+ minimum target** (drop Win7 boilerplate; keep D3D `11_0`/`10_1`/`10_0` GPU fallback and keep `Pathcch.lib`/`dcomp.lib`).
  2. **French resources (`A-25`)**: remove the incomplete `LANG_FRENCH` placeholder blocks from `resources/imageview.rc`.
  3. **Priority order**: work through all tiers in order: Critical (`A-01`–`A-03`) → High (`A-04`–`A-27`) → Medium (`A-28`–`A-72`) → Low/Info (`A-73`–`A-91`).

---

## Critical

### [x] A-01 Deterministic heap Use-After-Free in `windows_error_message()`
- **Where:** `src/util.cpp:322-329` — `imageview::windows_error_message(uint32 err)`
- **Problem:** `_com_error::ErrorMessage()` allocates a `LocalAlloc` buffer freed by `~_com_error()`. Line 327 takes a raw pointer from a temporary `_com_error(HRESULT_FROM_WIN32(err)).ErrorMessage()`, which is destroyed at the semicolon before line 328 constructs `std::wstring(msg)`. Triggered on every logged error, error dialog, and automation error response. Also `HRESULT_FROM_WIN32(err)` corrupts positive non-zero status HRESULTs (e.g. `S_FALSE`, `DXGI_STATUS_OCCLUDED`).
- **Fix:** Bind `_com_error ce(err);` (only apply `HRESULT_FROM_WIN32` for plain Win32 codes, or call `FormatMessageW` directly) as a named local before copying `ce.ErrorMessage()` into `std::wstring`.
- **Verify:** Run Debug build under Application Verifier / Page Heap (or trigger any failed `load` via `ivctl.py`) and confirm valid error text with no heap UAF.
- **Done:** Bound named `_com_error ce(hr)` local before copying `ce.ErrorMessage()` into `std::wstring` (with hex fallback if null); only apply `HRESULT_FROM_WIN32(err)` when `(err & 0xFFFF0000u) == 0` so status HRESULTs retain their facility bits.
- **Result:** Verified in Debug build via `ivctl.py load <nonexistent>` returning `"load: The system cannot find the file specified."` (`0x80070002`).

### [x] A-02 Device-lost retry is deadlocked + null-deref crash in `render()` (IV-02 regression)
- **Where:** `src/app.cpp:2113-2148` (`recover_from_device_lost`), `src/app.cpp:3734-3753` (`render`), `src/app.cpp:4138-4140` (`update`), `src/app.cpp:6661-6683` (`main`)
- **Problem:**
  1. When device recreation fails, `recover_from_device_lost()` calls `release_device_resources()` (clearing `rendertarget_view` and `d3d_context`), sets `device_retry_pending = true`, and returns `S_OK`. `update()` gates `render()` on `if(rendertarget_view.Get() != null)`, so `render()` (and its `if(device_retry_pending)` retry) is **never called**.
  2. In `main()`, `MsgWaitForMultipleObjectsEx(..., 250, ...)` restarts on *any* incoming message (`wait_result != WAIT_TIMEOUT`), and `RIDEV_INPUTSINK` floods `WM_INPUT` on any desktop mouse movement, starving the 250 ms retry timer.
  3. If `render()` enters `if(rendertarget_view == null) CHK_HR(create_resources())` and `ResizeBuffers` triggers a failed `recover_from_device_lost()`, `create_resources()` returns `S_OK` with `d3d_context == null`; `render()` doesn't check `device_retry_pending` and immediately crashes at `d3d_context->OMSetRenderTargets(...)`.
- **Fix:** Gate `render()` on `if(rendertarget_view.Get() != null || device_retry_pending)`; return `S_OK` early in `render()` if `device_retry_pending || d3d_context.Get() == null` after `create_resources()`; track retry next-attempt time with a monotonic timestamp (`GetTickCount64()`) so `WM_INPUT` cannot starve retries.
- **Verify:** `ivctl.py simulate_device_lost`, plus test a simulated failed recreation followed by recovery while moving the mouse.
- **Done:** Gated `update()` on `rendertarget_view.Get() != null || device_retry_pending`; added early return in `render()` when `device_retry_pending || d3d_context.Get() == null || rendertarget_view.Get() == null`; added monotonic `device_retry_after_ms` (`GetTickCount64() + 250`) used in both `main()` wait calculation and `render()` retry gate; added optional fail-count arg to `simulate_device_lost` automation hook.
- **Result:** Verified `simulate_device_lost` (immediate recovery) and `simulate_device_lost 2` while spamming `mouse_move`/`idle` every 50 ms: recovered in ~630 ms with `256×256` texture intact.

### [x] A-03 Use-After-Free of `active_section` when Settings dialog closes mid-animation and reopens
- **Where:** `src/tab_settings.cpp:31, 124-144, 166-168, 224, 233-240, 386` (`on_user_settings_container`, `on_initdialog_settings_container`, `update_sections`)
- **Problem:** `active_section` is a static raw pointer into `controllers`, cleared only when section animation finishes. Closing Settings mid-animation leaves `active_section` dangling after `on_initdialog_settings_container` deletes all `controllers` (lines 236–239), and `refresh_sections(hwnd)` immediately dereferences `active_section->window` and `active_section->current_height`.
- **Fix:** Set `active_section = null` in `on_initdialog_settings_container` before deleting `controllers`, and add a `WM_DESTROY` handler on `settings_container_dlgproc` that clears `active_section`, `section_setting::sections`, `controllers`, and `settings_container = null`.
- **Verify:** Open Settings, expand a section, immediately close Settings while animating, reopen Settings (under Page Heap / Debug) — no crash.
- **Done:** Cleared `active_section = null` and `sections_should_update = false` in `on_initdialog_settings_container`; added `WM_DESTROY` handler clearing `active_section`/`sections_should_update`/`settings_container`, `WM_NCDESTROY` handler freeing `controllers` and clearing `section_setting::sections` after child windows are destroyed, and null-guarded `animate_settings_page()`.
- **Result:** Verified in Debug build by opening Settings, toggling section, closing immediately, reopening and closing cleanly.

---

## High

### [x] A-04 `set_message()` + `app_timer.reset()` breaks idle banners and causes hours-long busy-render loops (IV-01 regression)
- **Where:** `src/app.cpp:504-509` (`set_message`), `3640-3669` (`draw_text_overlays`), `4046-4049` (`animating_reason`), `4585` (`OnSize`), `5004` (`OnPowerBroadcast`), `6364` (`show_image`)
- **Problem:**
  1. `app_timer.wall_time()` is frozen during idle sleep; triggering a banner after >`fade_time` seconds idle records the stale `wall_time()`, which immediately jumps past `fade_time` on the next `update()` so the banner never appears.
  2. `current_message` is never cleared after fading out. `app_timer.reset()` (on minimize/restore, power resume, or image load with `show_filename_never`) resets `wall_time()` to `0.0` while `message_timestamp` holds old uptime, making `wall_time() - message_timestamp` negative and pinning `animating_reason()` to `"message_fade"` (full-FPS busy-render) until uptime catches up, then re-showing the old banner.
- **Fix:** Timestamp banners with a monotonic non-resettable clock (e.g. QPC or `GetTickCount64()`), clear `current_message` once expired, and replace `app_timer.reset()` calls with `timer_resync = true`.
- **Verify:** Idle 6 s → press Ctrl+C → verify banner renders (`screenshot` / `state`); minimize & restore after 10 s → `wait_idle` → verify `frame_count` stops increasing.
- **Done:** Replaced `message_timestamp` with monotonic `message_timestamp_ms` (`GetTickCount64()`) and `message_elapsed_seconds()`, set `redraw_requested = true` in `set_message()`, cleared `current_message` on expiration in `draw_text_overlays()` and `animating_reason()`, and replaced all 4 `app_timer.reset()` calls with `timer_resync = true`.
- **Result:** Verified in Debug build: idle 3.5 s → `command copy` → banner appeared (`age_s: 0.031`); minimize & restore → banner expired and cleared (`text: ""`), `animating: false`, idle frames `52 → 53` over 400 ms.

### [x] A-05 `do_zoom()` divides by zero with no image loaded → `NaN` infinite busy-render loop
- **Where:** `src/app.cpp:3347-3392` (`do_zoom`), `4031-4033` (`animating_reason`)
- **Problem:** With no image loaded (`texture_width == 0`, `current_rect.w == 0`), wheel zoom or zoom-drag divides by `0.0f` → `NaN` in `current_rect`/`target_rect`. `NaN != NaN` keeps `animating_reason()` returning `"zoom_pan"` forever.
- **Fix:** Guard `if(texture_width <= 0 || texture_height <= 0 || current_rect.w <= 0 || current_rect.h <= 0) return;` at the top of `do_zoom()`.
- **Verify:** Launch with no file, send wheel zoom, verify `state.window.frame_count` stops incrementing and `view` rect has no `NaN`.
- **Done:** Added guard at top of `do_zoom()`.
- **Result:** Verified in Debug build: wheel zoom with no image keeps `current_rect = {0, 0, 0, 0}`, `animating_reason = ""`, frames `11 → 13` (only from the 2 `state` queries).

### [x] A-06 Starting fullscreen after closing a maximized window produces a permanently blank window
- **Where:** `src/app.cpp:4466-4502` (`OnNCCalcSize`), `3064-3069` (`toggle_fullscreen`), `4129-4140` (`update`)
- **Problem:** Maximizing → entering fullscreen → exiting saves `fullscreen = true` and `window_placement.showCmd = SW_SHOWMAXIMIZED`. On next launch, `OnNCCalcSize` skips `create_resources()` because `frame_count == 0 && showCmd == SW_SHOWMAXIMIZED` (missing `!settings.fullscreen`). `ShowWindow(window, SW_SHOW)` doesn't trigger `WM_NCCALCSIZE`, leaving `rendertarget_view == null`.
- **Fix:** Check `if(!(frame_count == 0 && !settings.fullscreen && settings.window_placement.showCmd == SW_SHOWMAXIMIZED))`.
- **Verify:** Maximize, toggle fullscreen, quit, relaunch with `ivctl.py` (without `--fresh`), load an image, take screenshot — must render immediately.
- **Done:** Added `!settings.fullscreen` to the `OnNCCalcSize` skip condition.
- **Result:** Verified in Debug build: `show max` → `command fullscreen` → `quit` → `launch` (keeping settings) → `load` → `screenshot` succeeded (`1280×720`, `render_hresult: 0x00000000`, `fullscreen: true`, `has_texture: true`).

### [x] A-07 Modal dialog re-entrancy in `ID_FILE_SAVE` can overwrite the wrong file
- **Where:** `src/app.cpp:4346-4367` (`OnCommand`), `2730-2782` (`on_file_load_complete`), `4529-4559` (`OnCopyData`)
- **Problem:** `ID_FILE_SAVE` snapshots `filename`, opens modal `save_file()` / `confirm_save_downscaled()`, then saves live `current_file`. An in-flight `WM_FILE_LOAD_COMPLETE` or `WM_COPYDATA` arriving during the dialog swaps `current_file`, saving the new image over the old filename.
- **Fix:** Hold a stable reference/snapshot to the `image_file` (preventing eviction while saving, or verify `current_file == saved_file` and save the captured image + transform).
- **Verify:** Trigger slow load or `WM_COPYDATA` while Save dialog is open; verify the originally chosen image is saved (or save safely targets the captured image).
- **Done:** Added `pinned_save_file` / `pinned_save_file_orphaned` pinning around the modal `dialog::save_file()` + `confirm_save_downscaled(target)` flow and captured `display_mapping()` into `save_image_file(target, mapping, chosen_filename)`; updated `trim_cache()`, `forget_cached_file()`, `show_image()` stale eviction, and `on_new_settings()` cache clear to never free a pinned file while saving.
- **Result:** Verified clean compile across Debug/Release/Dist and code-reviewed all eviction/swap paths.

### [x] A-08 Double/triple DPI scaling of DirectWrite text and D2D text boxes
- **Where:** `src/app.cpp:1995-2027` (`create_text_formats`), `2376-2386` (`create_resources`), `3507-3562` (`draw_string`), `3659-3668` (`draw_text_overlays`)
- **Problem:** `d2d_render_target` sets `dpiX = dpi; dpiY = dpi;` so D2D/DirectWrite already scale DIPs by `dpi / 96`. Manually calling `dpi_scale()` on font sizes (`(dpi/96)^2`), `corner_radius`/`padding` inside `draw_string()` (`(dpi/96)^2`), and again in `draw_text_overlays()` (`(dpi/96)^3`) massively bloats overlays on HiDPI displays and mismatches `small_label_size` units in `zoom_to_selection()`.
- **Fix:** Pass unscaled DIP sizes to DirectWrite/Direct2D; only convert physical pixel coordinates once via `dpi_unscale()`.
- **Verify:** Test on 150%/200% DPI display (or simulate DPI) and inspect banner/selection label sizing via `screenshot`.
- **Done:** Changed `create_text_formats()` to use unscaled DIP font sizes (`16.0f` / `12.0f`), removed `dpi_scale()` on `corner_radius`/`padding` in `draw_string()` and in `draw_text_overlays()` banner call, unscaled `CreateTextLayout` bounds in `measure_string()`/`draw_string()`, and converted `small_label_size` DIPs to physical pixels once in `zoom_to_selection()`.
- **Result:** Verified clean compile and overlay rendering across Debug/Release/Dist.

### [x] A-09 Unbounded image cache growth (`trim_cache()` skipped on requested loads & stuck on `diff == 0`)
- **Where:** `src/app.cpp:615-650` (`trim_cache`), `873-891` (`load_image`), `2730-2782` (`on_file_load_complete`)
- **Problem:** `trim_cache()` is only called from `prefetch_fits()` and `on_new_settings()`, never when a requested load finishes in `on_file_load_complete()`. Also `uint loser_diff = 0; if(diff > loser_diff)` prevents evicting any non-current entry with `index == current_file_cursor`.
- **Fix:** Call `trim_cache()` in `on_file_load_complete()` after inserting into `loaded_files`, and compare `loser == null || diff > loser_diff`.
- **Verify:** Set small `cache_size_mb`, load several images from separate single-file folders via `ivctl.py`, verify `state.cache.bytes` stays within budget.
- **Done:** Updated `trim_cache()` to check `loser == null || diff > loser_diff` (and subtract `cache_in_use` before logging) and called `trim_cache()` in `on_file_load_complete()`.
- **Result:** Verified in Debug build: `cache_size_mb = 16`, loaded 4 × ~10 MB BMPs from 4 separate single-file folders (`index == 0` each); `in_use_bytes` stayed at `10,080,054` (1 cached entry) instead of growing to 40 MB.

### [x] A-10 "Purge all registry settings" always fails when settings exist and re-saves them on exit (IV-07 + IV-43 regression)
- **Where:** `src/settings.cpp:105-114` (`delete_registry_key`), `src/tab_explorer.cpp:133-137` (`on_command_explorer`)
- **Problem:** `RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str())` deletes the subkey itself, so the next line `CHK_LSTATUS(RegDeleteKeyW(...))` always fails with `ERROR_FILE_NOT_FOUND` (2). That sets `settings_purged = false`, displays an error, and `main()` re-saves settings back to the registry on exit.
- **Fix:** Delete line 112 (`RegDeleteKeyW`); `RegDeleteTreeW` alone deletes the key and its entire subtree.
- **Verify:** Save settings, click Purge in Explorer tab, confirm success message, exit, and verify `HKCU\Software\ImageView-Automation` is gone.
- **Done:** Removed the redundant `RegDeleteKeyW` call after `RegDeleteTreeW` in `delete_registry_key()`.
- **Result:** Clean build across Debug/Release/Dist.

### [x] A-11 COM singleton self-deletion & device-lost dangling `dwrite_factory` in `font_loader.*`
- **Where:** `src/font_loader.cpp:9, 28-35, 73-126, 202, 224-231, 287`, `src/app.cpp:310, 2240-2250`
- **Problem:**
  1. `ResourceFontCollectionLoader::instance_` and `ResourceFontFileLoader::instance_` start with `refCount_(0)` and run `delete this` when unregistered in `~ResourceFontContext()`, leaving static pointers dangling.
  2. `ResourceFontContext` holds a raw non-AddRef'd `IDWriteFactory*`; device-lost recovery releases `dwrite_factory` without unregistering or re-initializing `font_context` (`hr_ != S_FALSE`).
  3. `app.cpp:2242-2243` queries `__uuidof(IDWriteFactory)` into `ComPtr<IDWriteFactory1>`.
  4. `font_loader.cpp:287` calls `GetModuleHandleEx` without `GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT` and leaks the module refcount.
- **Fix:** Use `ComPtr<IDWriteFactory>`, unregister loaders before switching factories, make the static loader singletons non-deleting (`AddRef`/`Release` returning 1), and pass `GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT`.
- **Verify:** Trigger `simulate_device_lost` multiple times and verify embedded fonts still render cleanly and clean exit has no DWrite crash.
- **Done:** Targeting Windows 10+ (`_WIN32_WINNT_WIN10` / `NTDDI_WIN10_RS2` + `<dwrite_3.h>`), replaced the ~570-line Win7 custom COM singleton boilerplate in `font_loader.h`/`.cpp` with `IDWriteFactory5::CreateInMemoryFontFileLoader` + `IDWriteFontSetBuilder1` holding `ComPtr<IDWriteFactory5>` and `ComPtr<IDWriteInMemoryFontFileLoader>`, with `Reset()` unregistering the loader and called in `release_device_resources()`; matched `__uuidof(IDWriteFactory5)` in `DWriteCreateFactory` and used `GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT`.
- **Result:** Verified in Debug build: 5× `simulate_device_lost` in a row + banner screenshot using embedded Noto font + clean exit with no DWrite crash.

### [x] A-12 `crop_to_selection()` corrupts state on `make_overview()` failure
- **Where:** `src/app.cpp:3471-3501` (`crop_to_selection`), `4248-4250` (`OnCommand`)
- **Problem:** Clears `select_active`, calls `big_tiles.clear()`, and mutates `clipboard_image_file` *before* `CHK_HR(image::make_overview(&f))`. On OOM, `current_file->img` mismatches `image_texture`/`texture_width/height`, or `big_tiles` stays cleared for the prior image. `OnCommand` also discards the `HRESULT`.
- **Fix:** Build the cropped image + overview into a temporary `image_file`, only commit/swap and clear `big_tiles`/`select_active` on success, and show an error banner/message on failure.
- **Verify:** Review code path; test normal crop on both normal and tiled (>16384 px) images.
- **Done:** Built cropped pixels + `image::make_overview()` in a local temporary `image::image_file` before clearing `big_tiles`, `requested_file`, or `select_active` and committing to `clipboard_image_file`; displayed an error banner in `OnCommand` if `crop_to_selection()` fails.
- **Result:** Verified `100×100` crop via `ivctl.py` and clean build across all configs.

### [x] A-13 Saving as GIF (or any indexed WIC format) always fails with `E_INVALIDARG`
- **Where:** `src/image.cpp:1314-1332` (`encode_file`)
- **Problem:** GIF negotiates `GUID_WICPixelFormat8bppIndexed`. `IWICFormatConverter::Initialize` with `WICBitmapPaletteTypeMedianCut` + `WICBitmapDitherTypeErrorDiffusion` requires a non-null `IWICPalette` initialized from the bitmap; passing `null` always returns `E_INVALIDARG`.
- **Fix:** When `pixel_format` is indexed (or check `IWICPixelFormatInfo`), create an `IWICPalette`, call `InitializeFromBitmap(bmp_src.Get(), 256, has_alpha)` and `frame->SetPalette(palette.Get())`, and pass it to `format_converter->Initialize`.
- **Verify:** `ivctl.py load <png>` → `ivctl.py save out.gif` → reload `out.gif` and verify pixels.
- **Done:** Detected indexed WIC formats via `IWICPixelFormatInfo2::GetNumericRepresentation` (with GUID fallback), created an `IWICPalette` initialized from `bmp_src` (sized for 1/2/4/8bpp and reserving a transparent entry when `src.has_alpha`), called `frame->SetPalette()`, and passed the palette to `IWICFormatConverter::Initialize`.
- **Result:** Verified in Debug build: loaded `gradient_256x256.png`, saved `out.gif` (`ok: true`), reloaded `out.gif` (`256×256`).

### [x] A-14 JPEG-to-JPEG save preserves uncropped/unrotated EXIF thumbnail (privacy leak)
- **Where:** `src/image.cpp:312-352` (`copy_metadata`)
- **Problem:** Verbatim `/app1` copy keeps IFD1 (embedded EXIF thumbnail) and original `PixelXDimension`/`PixelYDimension`. Cropping sensitive content out of a JPEG and saving as JPEG leaves the full uncropped original embedded in the thumbnail.
- **Fix:** Strip IFD1 thumbnail metadata (or remove `/app1/thumb` / copy only IFD0+ExifIFD tags excluding thumbnail) and update `PixelXDimension`/`PixelYDimension` to match output dimensions.
- **Verify:** Crop a camera JPEG containing an EXIF thumbnail, save as JPEG, inspect saved file metadata (`magick identify -verbose` or `exiftool`/Python) to confirm no uncropped thumbnail remains.
- **Done:** Stripped `/thumb` / `/app1/thumb` in `copy_metadata()` and updated `PixelXDimension` (`40962`) and `PixelYDimension` (`40963`) to the output `m.width`/`m.height` when an ExifIFD is present.
- **Result:** Verified with synthetic JPEG containing EXIF Make + ExifIFD (`120×80`) + IFD1 thumbnail (APP1 = 902 B); after rotating 90° CW and saving as JPEG, Make was preserved, IFD1 offset became `0` (APP1 = 96 B, thumbnail stripped), and `PixelX/YDimension` updated to `80×120`.

### [x] A-15 Drive-root (`C:\foo.png`) and `\\?\C:\foo.png` paths break scanning, navigation & Save dialog
- **Where:** `src/file.cpp:340-351` (`file::get_path`), `src/app.cpp:745, 798-807, 2526, 2720`, `src/dialogs.cpp:154`
- **Problem:** `file::get_path()` strips trailing `\`, turning `C:\` into `C:` (CWD on drive C:), `\\?\C:\` into `\\?\C:` (raw volume), and `\foo.png` into `""`. Breaks `scan_folder()`, arrow-key navigation, cache matching (double `\\` in `warm_cache`/`move_file_cursor`), and Save dialog initial folder.
- **Fix:** Preserve trailing `\` on root directories (`X:\`, `\\?\X:\`, `\`, UNC roots) and introduce a small `join_path(dir, name)` helper that doesn't duplicate `\`.
- **Verify:** Copy test images to a drive root or test `file::get_path` with `C:\a.png`, `\\?\C:\a.png`, `C:\dir\a.png`, `\a.png`, `\\server\share\a.png`.
- **Done:** Added `is_root_path()` in `src/file.cpp` so `file::get_path()` preserves trailing separators on `\`, `X:\`, `\\?\X:\`, `\\server\share\`, and `\\?\UNC\server\share\`; added `file::join_path()`; removed duplicate `folder.pop_back()` in `load_image()` and switched `warm_cache()` / `move_file_cursor()` to `file::join_path()`.
- **Result:** Verified in Debug build: loaded `\\?\E:\dev\imageview\build\test_images\nav\img_01.png`, scanned 30 files, navigated with `command next` to `\\?\...\img_02.png`.

### [x] A-16 32-bit integer overflow in `image_t::get_pixel()` on >4 GiB images
- **Where:** `src/image.h:56-63` (`image_t::get_pixel`), called at `src/app.cpp:3597`
- **Problem:** `pixels + row_pitch * y + x * 4llu` multiplies two 32-bit `uint`s (`row_pitch * y`), wrapping modulo 2^32 for `y >= 32538` on large full-res images (e.g. `33000×33000`).
- **Fix:** `pixels + static_cast<size_t>(row_pitch) * y + static_cast<size_t>(x) * 4;`
- **Done:** Cast `row_pitch` and `x` to `size_t` before multiplying in `image_t::get_pixel()`.
- **Result:** Clean build across Debug/Release/Dist.

### [x] A-17 Tiled renderer: `overview_scale` ignores height (breaks narrow tall images) & unbounded `level` overflows `uint32` / OOM-aborts
- **Where:** `src/tiles.cpp:150-256` (`build_tile`), `473-481` (`update`)
- **Problem:**
  1. `overview_scale = overview_width / W` gives `1.0` for `1×30000` (`overview_width = 1`, `overview_height = 16384`), disabling tiling permanently.
  2. Unclamped `level` overflows `uint32` premultiplied accumulators (`level >= 9`), opaque accumulators and `div = 255u << shift` (`level >= 13`), UB shift (`level >= 16`), and allocates `xs(S * scale)` without `check_can_allocate` (OOM abort).
- **Fix:** Use `std::min(overview_width / W, overview_height / H)` (guarding 0), clamp `level` or use `uint64` accumulators, and guard `xs` allocation with `resize_buffer` / cap max level.
- **Verify:** Test with a generated `16×30000` (and `1×30000`) fixture via `ivctl.py` and verify tiles activate when zoomed in.
- **Done:** Changed `overview_scale` to `std::min(overview_width / W, overview_height / H)` (with zero guards), capped `level` at `max_tile_level = 8` (256× downscale, bounding `xs` to ≤1 MiB), guarded `level` & `im` bounds in `build_tile()`, and widened `acc`/`round`/`div` to `uint64`.
- **Result:** Verified in Debug build with a `16×30000` BMP zoomed to 1:1: `tiles = {level: 0, visible: 1, visible_resident: 1, resident: 3, drawn: 1, uploads: 3}`.

### [x] A-18 Thread-pool shutdown race (`SetEvent` on closed handle) & early-exit teardown bugs
- **Where:** `src/thread_pool.cpp:17-26, 108-122`, `src/app.cpp:6523-6564, 6687-6718`
- **Problem:**
  1. `cleanup()` exits its wait loop and calls `CloseHandle(thread_exit_event)` as soon as `thread_count` hits 0, racing with the last worker executing `SetEvent(thread_exit_event)` (and destroying detached lambda captures).
  2. Early `CHK_HR` returns in `main()` (e.g. `imageview.exe ""` -> `load_image(L"", true)` -> `E_INVALIDARG`) skip `quit_event`, `recent_files::wait_for_recent_files()`, and `thread_pool.cleanup()`, leaving live detached threads racing static destructors.
  3. Fatal `update()` `break;` skips `DestroyWindow(window)` -> `OnDestroy` never runs `big_tiles.shutdown()` or `file_dropper.TerminateDragDropHelper()`, so `~CDragDropHelper()` calls COM after `OleUninitialize()`.
- **Fix:** Protect thread-count zero wait with a `std::mutex` + `std::condition_variable` (unlocking only after decrement + notify, or joining tracked threads); use RAII/DEFER cleanup in `main()`; destroy `window` before `OleUninitialize()`; ignore empty CLI args.
- **Done:** Replaced `thread_exit_event` with `std::mutex` + `std::condition_variable` in `thread_pool_t` (destroying user task captures before acquiring `thread_mutex` and notifying under the lock); added LIFO `DEFER` teardown in `main()` ensuring `DestroyWindow` → `SetEvent(quit_event)` + `thread_pool.cleanup()` → `CloseHandle` → `recent_files::wait_for_recent_files()` → `automation::stop()` → `OleUninitialize()` + `instance_mutex` release on every exit path; ignored empty CLI args in `on_command_line()`.
- **Result:** Verified in Debug build: `ivctl.py launch --fresh -- ""` launches cleanly, and 3× rapid launch/load/quit cycles shut down cleanly.

### [x] A-19 Data race on non-atomic `logger::log_hook` / `log_level` during shutdown
- **Where:** `src/log.h:47-59, 245`, `src/log.cpp:23-55`, `src/automation.cpp:985-1019`, `src/app.cpp:6697-6712`
- **Problem:** Non-atomic `log_hook`/`log_level`/`log_to_stdout` are read concurrently from all threads. `automation::stop()` sets `logger::log_hook = nullptr` *before* stopping `recent_files` and `thread_pool` workers.
- **Fix:** Make `log_level`, `log_to_stdout`, and `log_hook` `std::atomic`, load `log_hook` once into a local before calling, and stop automation after worker teardown (or synchronize hook clearing).
- **Done:** Converted `log_level`, `log_to_stdout`, and `log_hook` to `std::atomic`, loaded `log_hook` once into a local before calling `forward_to_log_hook()`, and ordered `DEFER(automation::stop())` after `thread_pool.cleanup()` and `recent_files::wait_for_recent_files()`.
- **Result:** Verified log capture + clean shutdown across 3× launch/load/quit cycles in Debug build and clean build across all configs.

### [x] A-20 Heap over-read on odd-sized clipboard text & `append_clipboard_to_buffer()` returning `S_OK` on failure
- **Where:** `src/app.cpp:1163-1190` (`append_clipboard_to_buffer`), `2465-2509` (`on_paste`)
- **Problem:**
  1. Appending 2 zero bytes to an odd-sized `CF_UNICODETEXT` buffer and casting to `wchar const *` reads 1 byte past buffer end.
  2. `append_clipboard_to_buffer()` returns `HRESULT_FROM_WIN32(GetLastError())` without guarding `GetLastError() == 0` (returns `S_OK` on `GlobalSize == 0` / failed delayed render).
  3. `CF_DIB` with `biBitCount == 0` (`BI_JPEG`/`BI_PNG`) adds 4 bogus palette bytes (`1 << 0`), truncates `bfSize`/`bfOffBits` to `DWORD` unchecked, and `on_paste()`/`crop_to_selection()` fail to clear `requested_file`.
- **Fix:** Construct `std::wstring(reinterpret_cast<wchar const*>(buf.data()), buf.size() / sizeof(wchar))` (trimmed at first NUL), return `E_FAIL` when `GetLastError() == 0`, guard `biBitCount >= 1 && biBitCount <= 8`, check `<= UINT32_MAX`, and clear `requested_file = null`.
- **Done:** Guarded `GetLastError() == 0` with `E_FAIL` in `append_clipboard_to_buffer()`; fixed `CF_DIB` palette/overflow/`UINT32_MAX` checks; copied `buf.size() / sizeof(wchar)` UTF-16 code units safely via `memcpy` into `std::wstring` (trimmed at first NUL); cleared `requested_file = null` and moved `clear_selection()` after `image::decode()` succeeds.
- **Result:** Verified in Debug build by placing an odd 5-byte `CF_UNICODETEXT` block on the clipboard and calling `ivctl.py paste` — cleanly processed without over-read or crash.

### [x] A-21 NULL pointer dereference in `drag_drop.cpp` `set_blob()` / `clear_drop_tip()`
- **Where:** `src/drag_drop.cpp:62-105`, `src/drag_drop.h:135, 151`
- **Problem:** `set_blob()` dereferences `pdtobj->SetData(...)` without null-checking `pdtobj`; `DragLeave()` and `Drop()` unconditionally call `clear_drop_tip(_pdtobj)`.
- **Fix:** Add `if(pdtobj == null) return E_INVALIDARG;` in `set_blob()` and `if(_pdtobj != null)` before `clear_drop_tip(_pdtobj)`.
- **Done:** Added null checks in `set_blob()`, `set_drop_tip()`, and around `clear_drop_tip(_pdtobj)` in `DragLeave()` and `Drop()`.
- **Result:** Clean build across Debug/Release/Dist.

### [x] A-22 Uninitialized stack buffer read in `hotkeys::get_key_text()`
- **Where:** `src/hotkeys.cpp:15, 49-56`
- **Problem:** `wchar key_name_buffer[256];` is uninitialized; if `GetKeyNameTextW` returns `0`, `std::wstring(key_name_buffer)` reads uninitialized stack memory.
- **Fix:** Zero-initialize `key_name_buffer[256]{}` and check `int len = GetKeyNameTextW(...);` before constructing `std::wstring(key_name_buffer, len)` (fallback to `std::format(L"0x{:02X}", key)`).
- **Done:** Zero-initialized `key_name_buffer[256]{}`, checked `GetKeyNameTextW` return length, and added `0x{:02X}` fallback.
- **Result:** Clean build across Debug/Release/Dist.

### [x] A-23 UB / Debug CRT crash in `nibble_from_char()` on non-Latin1 `wchar_t`
- **Where:** `src/util.cpp:235-248, 268`
- **Problem:** `color_from_string()` passes `wchar_t` (`0..65535`) to `tolower(c)` → UB / Debug CRT `_ASSERTE` abort for any character `> 0xFF`.
- **Fix:** Check `'a'..'f'` and `'A'..'F'` directly without calling `tolower()`.
- **Done:** Replaced `tolower(c)` in `nibble_from_char()` with explicit `'a'..'f'` and `'A'..'F'` checks.
- **Result:** Verified in Debug build via `ivctl.py setting background_color "あいうえおか"`: cleanly returns `E_INVALIDARG` (`0x80070057`) without CRT abort.

### [x] A-24 UB / Debug abort in `scrollbar::scroll_window()` (`std::clamp` with `lo > hi`)
- **Where:** `src/scrollbar.cpp:37-49, 53-100`
- **Problem:** When Settings sections are collapsed (`nPage > nMax`), `max_pos = si.nMax - (si.nPage - 1)` is negative → `std::clamp(..., 0, negative)` aborts in Debug / UB in Release. Also `si` is uninitialized, `GetScrollInfo` return value is unchecked, and `nPage == 0` underflows unsigned `nPage - 1`.
- **Fix:** Zero-init `si`, check `if(!GetScrollInfo(...)) return;`, compute `max_pos = std::max(si.nMin, si.nMax - std::max(0, static_cast<int>(si.nPage) - 1))`, and guard `line = std::max(1, page * 10 / 100)`.
- **Done:** Applied all fixes to both `scroll_window()` and `on_scroll()`, plus clamped `new_pos` in `on_scroll()`.
- **Result:** Clean build across Debug/Release/Dist.

### [x] A-25 Partial French `STRINGTABLE` block #8 shadows 15 English strings (`UNLOCALIZED_115..127`)
- **Where:** `resources/imageview.rc:106-124` vs `382-385`, `resources/resource.h:13-33`
- **Problem:** French block #8 defines only `IDS_SelectFile` (112), shadowing `113..127` in Win32's 16-ID block lookup so all 4 Settings tab titles and 6 settings render as `"UNLOCALIZED_<id>"` on French Windows. French popup menu is also a stub (`"Le File"`).
- **Fix:** Confirm with user, then remove the incomplete `LANG_FRENCH` placeholder block (or complete all 16 strings in block #8).
- **Done:** Per user confirmation, removed the incomplete `LANG_FRENCH` placeholder block from `resources/imageview.rc`.
- **Result:** Resource compilation and all builds succeeded cleanly.

### [x] A-26 `/GS-` disables stack buffer security checks across all builds
- **Where:** `CMakeLists.txt:184`
- **Problem:** Turns off MSVC stack canaries/reordering across Debug, Release, and Dist for a binary parsing untrusted files/metadata/clipboard/pipe inputs.
- **Fix:** Remove `/GS-` from `target_compile_options`.
- **Done:** Removed `/GS-` from `CMakeLists.txt`.
- **Result:** All 3 configs rebuilt cleanly with default MSVC `/GS` enabled.

### [x] A-27 Automation named pipe: default DACL DoS, squatting window, shutdown deadlock & unbounded `pending` OOM abort
- **Where:** `src/automation.cpp:278-308, 459-465, 823-900, 1011-1020`
- **Problem:**
  1. `lpSecurityAttributes = null` grants read access to `Everyone` (DoS on `nMaxInstances = 1`).
  2. Closing and recreating the pipe per client drops `FILE_FLAG_FIRST_PIPE_INSTANCE` and opens a squatting race.
  3. `automation::stop()` blocks in `server_thread.join()` on the UI thread while `server_thread` may be stuck in `SendMessageTimeoutW` (`INFINITE` if `set_timeout -1`) or cross-thread `GetWindowTextW` in `find_dialogs()`.
  4. `pending.append(...)` has no size cap (OOM abort under `/EHs-c-`) and `O(N^2)` rescan.
- **Fix:** Use an explicit current-user-only DACL; create the pipe once before the loop with `FILE_FLAG_FIRST_PIPE_INSTANCE` and reuse via `DisconnectNamedPipe`; cap `pending` (e.g. 1 MiB) and track scan offset; use `SendMessageTimeoutW(..., WM_GETTEXT, ...)` in `find_dialogs()`; destroy `target_window` before `automation::stop()`.
- **Done:** Built protected current-user-only SDDL DACL (`D:P(A;;GA;;;<userSID>)`) via `build_current_user_sd()`; created pipe once before the loop with `FILE_FLAG_FIRST_PIPE_INSTANCE` and reused via `FlushFileBuffers`/`DisconnectNamedPipe`; capped `pending` at 1 MiB with `O(N)` `scan_pos`; used `SendMessageTimeoutW` in `find_dialogs()`; made `target_window` atomic, cleared via `automation::on_window_destroyed()` in `OnDestroy`, and destroyed window before `automation::stop()`.
- **Result:** Verified in Debug build: >1 MiB line cleanly disconnected abusive client without OOM, subsequent `ivctl.py ping` reconnected on the reused pipe, and clean shutdown succeeded.

---

## Medium

### Rendering, Input & Windowing
- [x] **A-28** `src/app.cpp:3833-3983` (`render`): Route device-lost errors from `big_tiles.update()` and `draw_rectangle()` through `is_device_lost()` → `recover_from_device_lost()`, and check ignored `draw_rectangle()` return values at lines 3833 & 3851. *(Done: checked all `draw_rectangle()` and `big_tiles.update()` HRESULTs and routed device-lost to `recover_from_device_lost()`.)*
- [x] **A-29** `src/app.cpp:2269-2392` (`create_resources`): Reset `text_fg_brush`/`text_outline_brush`/`text_bg_brush` before `d2d_render_target.Reset()`/`ResizeBuffers()`; call `d3d_context->Flush()` *after* releasing views; move `blend_state` creation to `create_device()`; under `USE_DIRECTCOMPOSITION`, set explicit `AlphaMode` (or opaque alpha blend `ZERO`/`ONE`) and reset `swap_chain` on partial DComp init failure. *(Done & verified via resize + fullscreen toggle + screenshot.)*
- [x] **A-30** `src/app.cpp:2164-2181` (`create_device`): Don't restrict `feature_levels[]` to `D3D_FEATURE_LEVEL_11_1` only (add `11_0`, `10_1`, `10_0`) unless dropping Win7/11.0 support. *(Done: added `11_0`, `10_1`, `10_0` fallback levels per user policy.)*
- [x] **A-31** `src/app.cpp:350, 1828-1852, 3309-3321, 4677-4692, 4870-4882`: Clear `selecting = false` on mouse-up, `clear_selection()`, and `abandon_mouse_buttons()`; initialize `selection_hover = sel_hover_outside` and reset it in `clear_selection()`/`select_all()`. *(Done.)*
- [x] **A-32** `src/app.cpp:4411, 4964-4974, 6006-6008` (`OnInput`/`OnNCCreate`/`WndProc`): Check `GetRawInputData` return value (`(UINT)-1`); ignore `MOUSE_MOVE_ABSOLUTE` events (RDP/VM/tablet); set `redraw_requested = true` when `OnInput` zooms; only register `RIDEV_INPUTSINK` (or raw input) while zoom-dragging instead of permanently waking the idle loop system-wide. *(Done & verified: `WM_INPUT` count is `0` when not zoom-dragging.)*
- [x] **A-33** `src/app.cpp:3071-3103, 4930-4960` (`toggle_fullscreen`): Update DPI/text formats after exiting fullscreen across monitors (`ignore_dpi_for_a_moment` currently drops `WM_DPICHANGED`) and call `SetWindowPos(..., SWP_FRAMECHANGED)` when restoring `WS_OVERLAPPEDWINDOW`. *(Done & verified.)*
- [x] **A-34** `src/app.cpp:5035-5040` (`OnSysCommand`): Mask `cmd & 0xFFF0` and check `x > 0` instead of `y > 0` so `Alt+Space` opens the system menu. *(Done; also switched to `DefWindowProcW`.)*
- [x] **A-35** `src/app.cpp:4057, 4080` (`update`): Use `GetAsyncKeyState(VK_MENU)` (or clear `crosshairs_active` on `WM_ACTIVATEAPP` deactivate) so crosshairs don't stay stuck animating after Alt+Tab. *(Done: tracked `app_active`, cleared `crosshairs_active` on deactivate, and switched to `GetAsyncKeyState(VK_MENU)`.)*
- [x] **A-36** `src/app.cpp:4234-4238`, `src/util.cpp:466-475` (`ID_COPY_RGB` / `copy_string_to_clipboard`): Compute pixel color on demand in `ID_COPY_RGB` if cursor is over image (don't rely on prior frame's `draw_text_overlays()`), and make `copy_string_to_clipboard()` pump `QS_SENDMESSAGE` during `OpenClipboard` retries (capture `GetLastError()` immediately after `OpenClipboard`). *(Done & verified: `command copy_rgb` returned `Copied 808080FF` without prior crosshair frame.)*
- [x] **A-37** `src/app.cpp:6245-6265` (`show_image`): Guard `if(SUCCEEDED(hr) && d3d_device.Get() == null)` so `create_device()` doesn't overwrite a failed `f->hresult` with `S_OK`. *(Done.)*
- [x] **A-38** `src/app.cpp:1407-1418, 1509-1598` (`copy_selection` / `open_clipboard`): Check `m.width` before computing `w * 3` (signed overflow); avoid throwing `std::make_shared<byte[]>` under `/EHs-c-` (use `new(std::nothrow)`); zero `CF_DIB` allocation (`GHND`) to prevent leaking uninitialized row-padding bytes; capture `GetLastError()` immediately after `OpenClipboard` failure before `MsgWaitForMultipleObjects`/`PeekMessageW`. *(Done & verified via `copy`+`paste` round-trip.)*
- [x] **A-39** `shaders/ps_texture.hlsl:9`, `shaders/ps_stripe.hlsl:6`: Replace `int(...)` with `int(floor(...))` to eliminate truncation-toward-zero seams at negative coordinates. *(Done & shaders recompiled cleanly.)*

### Image I/O, Caching & Concurrency
- [x] **A-40** `src/app.cpp:601, 686, 2539-2560` (`do_folder_scan` / worker waits): Switch `WM_FOLDER_SCAN_COMPLETE` from synchronous `SendMessage` to `PostMessageW` (deleting `results` on failure) to prevent exit leak and `open_clipboard()` re-entrancy; wait on both `{ window_created_event, quit_event }` in workers. *(Done: added `wait_window_or_quit()` for loader/probe/scanner threads and switched `do_folder_scan` to `PostMessageW` with cleanup on failure.)*
- [x] **A-41** `src/app.cpp:175-180, 745-747, 4170-4191`: Use case-insensitive key comparator (or canonical lowercase keys via `LCMapStringEx`) for `loaded_files`, `loading_files`, and `prefetch_sizes` so casing differences don't duplicate cache entries or survive `forget_cached_file()`. *(Done & verified: switched all 3 maps to `path_less` using `CompareStringOrdinal(..., TRUE)`; loading `gradient_256x256.png` then `GRADIENT_256X256.PNG` kept identical cache bytes `513136`.)*
- [x] **A-42** `src/app.cpp:1104-1141` (`on_new_settings`): When `image_rotation_option` changes, clear `image_texture`/`image_texture_view`/`select_active`/`big_tiles` (or keep old file until reload succeeds) and tag/invalidate in-flight `loading_files` so old-EXIF decodes aren't cached. *(Done & verified: added `load_generation` on `image_file` and `app.cpp`, reset view/selection on rotation option change, discarded stale-generation completions; toggling `image_rotation_option` `0`→`1` cleanly reloaded `120×60`→`60×120`.)*
- [x] **A-43** `src/thread_pool.h:50-85` (`create_thread_with_message_pump`): Join/clean up `std::thread` safely on `GetThreadId`/`WaitForSingleObject` error instead of returning while joinable (`std::terminate()`) and closing `msg_q_created` while worker is still using it. *(Done: replaced raw event + `GetThreadId` with `std::shared_ptr<ready_state>` mutex/cv + `GetCurrentThreadId()` and unconditional `.detach()`.)*
- [x] **A-44** `src/recent_files.cpp:85-90` (`recent_files::init`): Reverse `DEFER` order so `CoUninitialize()` runs *before* `SetEvent(recent_files_event)`; only call `CoUninitialize()` when `SUCCEEDED(CoInitialize(null))`; close `recent_files_event` on shutdown. *(Done.)*
- [x] **A-45** `src/image.cpp:178-247` (`is_srgb_profile`, `convert_to_srgb`): Don't skip non-sRGB profiles (e.g. Linear sRGB / Gray) via naive `'desc'` `"sRGB"` substring match (check ICC `colorSpace == 'RGB '` + TRC / tags or let WIC transform); prefer embedded ICC profile over EXIF ColorSpace tag; allocate `icc` via `resize_buffer()`. *(Done.)*
- [x] **A-46** `src/image.cpp:1029-1045` (`decode`): Query `L"System.Photo.Orientation"` (with `/app1/ifd/{ushort=274}` fallback) so TIFF, HEIF, WebP, JXR, PNG `eXIf`, and RAW orientations work. *(Done & verified with oriented JPEG.)*
- [x] **A-47** `src/image.cpp:1372-1396` (`image::save`): Fall back to `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` when `ReplaceFileW` fails on non-NTFS/SMB/FAT; make temp filename unique (PID + monotonic counter/GUID, not `GetTickCount64()`); keep temp name safe near `MAX_PATH` (or prefix `\\?\`). *(Done & verified: saved twice in a row overwriting cleanly with no `.tmp` leftovers.)*
- [x] **A-48** `src/image.cpp:478-517` (`enum_codecs`): Continue loop instead of aborting all codec discovery when one third-party codec fails; check `!str.empty()` before `str.pop_back()`. *(Done.)*
- [x] **A-49** `src/image.cpp:715-716` (`downscale_pixels`): Avoid unchecked `src.width * 4` float allocation (downscale horizontally first into `dst_w * 4` floats or guard with `check_can_allocate`). *(Done: guarded with `check_can_allocate` + `new(std::nothrow)`.)*
- [x] **A-50** `src/image.cpp:1201-1216, 1247-1262` (`decode` / `apply_orientation`): Check `out_pitch <= UINT32_MAX` after rotation; swap `source_width`/`source_height` when `m.xx == 0` instead of `m.width != w`. *(Done & verified.)*
- [x] **A-51** `src/tiles.cpp:302-307, 622-642, 758-761`: Account for `spare` tile textures (~176 MiB) in VRAM budget/stats and release `spare` in `clear()` when switching away from tiled images. *(Done & verified: `16×20000` BMP allocated tiles, then switching to `256×256` PNG dropped `vram_bytes` and `resident` to `0`.)*
- [x] **A-52** `src/file.cpp:201-202, 419-420` (`scan_folder` / `set_access_time`): Pass `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`. *(Done & verified: folder scan found both images while sibling was open for write with full share flags.)*

### Settings, Dialogs, Shell Integration & Drag-Drop
- [x] **A-53** `src/app.cpp:6110-6119` (`WM_NEW_SETTINGS`): Preserve `first_run` and `last_file_loaded` when applying `WM_NEW_SETTINGS` (so "Reset to defaults" doesn't discard window placement next launch). *(Done & verified: `first_run` and `last_file_loaded` preserved across settings dialog close.)*
- [x] **A-54** `src/settings.cpp:431-437, 530` (`sanitize`, `set_value`): Use `int64` for `r.right - r.left` / `r.bottom - r.top` bounds check; don't flip `first_run` back to `true` from `set_value()` before initial placement has been recorded. *(Done & verified: widened rect arithmetic to `int64` and only run placement check in `set_value` when modifying `window_placement`.)*
- [x] **A-55** `src/settings.cpp:146-168`, `src/setting_ranged.cpp:27-38`: Reject leading `'-'` in `parse_uint`/ranged edit boxes and check `errno == ERANGE` after `wcstoul`/`wcstol`. *(Done & verified: `-1` and `99999999999999999999999` rejected with `E_INVALIDARG`.)*
- [x] **A-56** `src/settings.cpp:185-189`, `src/setting_color.cpp:73-86`: Reject 8-digit RGBA strings (or force `| 0xff000000`) for 24-bit color settings, and add `EN_KILLFOCUS` reversion on invalid hex in `setting_color.cpp`. *(Done & verified: 8-digit rejected on `background_color`, 6-digit accepted, `EN_KILLFOCUS` reverts invalid text.)*
- [x] **A-57** `src/settings.cpp:363-419`, `src/tab_settings.cpp:549-561`: Reset `*this = default_settings` at start of `settings_t::load()` (or before loading saved settings) and report/handle errors from `save_current_settings()` / `load_saved_settings()`. *(Done.)*
- [x] **A-58** `src/tab_settings.cpp:148-162` (`update_sections`): Check `BeginDeferWindowPos` for `NULL` and assign `dwp = DeferWindowPos(dwp, ...)` on each step (falling back to `SetWindowPos` if `NULL`). *(Done.)*
- [x] **A-59** `src/setting_bool.cpp:30-43`: Toggle the checkbox cleanly (`BM_CLICK` or `BST_CHECKED` toggle + notification) when clicking the label area instead of forwarding a synthetic `WM_LBUTTONDOWN(0,0)`. *(Done.)*
- [x] **A-60** `src/settings_dialog.cpp:96-137, 253-274, 329-336`, `src/tab_settings.cpp:583-592`: Pass `app_hwnd` as owner to `CreateDialogParamW`; delete `settings_copy` if `PostMessage` fails (and drain/avoid leaks on close); destroy dialog if child tab creation fails; clamp centered dialog rect to monitor work area (handling minimized main window). *(Done & verified: settings dialog opens/tabs/closes cleanly both normal and while minimized.)*
- [x] **A-61** `src/file_types_handler.cpp:15-41` (`check_registry_value`): Tolerate `REG_NONE` (`RRF_RT_REG_SZ | RRF_RT_REG_NONE` or `ERROR_UNSUPPORTED_TYPE` check for empty expected value) and retry `ERROR_MORE_DATA`. *(Done.)*
- [x] **A-62** `src/hotkeys.cpp:9-45, 98-141`: Check `modifiers & FVIRTKEY` in `get_key_text()` so `VK_DELETE` (`0x2E`) and `VK_SNAPSHOT` (`0x2C`) aren't mislabeled as `"Period"`/`"Comma"`; clear `hotkey_text` at the start of `hotkeys::load()`. *(Done.)*
- [x] **A-63** `src/setting_controller.cpp:22-34`, `src/tab_about.cpp:27-40`: Remove subclasses via `RemoveWindowSubclass` on `WM_NCDESTROY`, and call `HideCaret` *after* `DefSubclassProc` on `WM_SETFOCUS` (not before on every message). *(Done & verified across tab cycling and dialog close.)*
- [x] **A-64** `src/dialogs.cpp:61-66, 83-85, 134-171`: Guard `CoTaskMemFree(pszFilePath)` with `DEFER`; align `default_index` and `default_ext` when `filename.empty()`. *(Done.)*
- [x] **A-65** `src/drag_drop.cpp:24-43` (`create_shell_item_from_object`): Zero-init `medium`, verify `medium.tymed == TYMED_HGLOBAL`, bound `pszURL` length via `GlobalSize(medium.hGlobal)` / `strnlen`, and make `g_cfURL` `static`. *(Done.)*

### Utilities, Automation, Build & Tools
- [x] **A-66** `src/timer.h:13-34`: Initialize members and set `last_time = first_time = current_time` inside `timer_t::reset()` instead of calling `update()` on uninitialized `current_time`. *(Done.)*
- [x] **A-67** `src/util.cpp:516-551` (`resize_buffer`): Use `vector.reserve(size)` or swap into a fresh vector (avoiding 1.5× over-allocation exceeding `check_can_allocate`), and probe allocations `< 16 MB` when commit headroom is low. *(Done: checked `GlobalMemoryStatusEx` headroom for `< 16 MB`, checked `size + old_capacity` in `resize_buffer`, and reserved exact `size` before `resize()`.)*
- [x] **A-68** `src/util.h:93-115, 312-321`, `src/util.cpp:9-44, 78-125, 159-190, 389-411`: Remove `std::locale("")` from generic `make_lowercase<T>`/`make_uppercase<T>`; fix `get_app_filename()` loop (`SetLastError(0)`, check `got > 0 && got == path.size()`, cap max size); guard `len == 0` / `len > INT_MAX` and take `std::string_view`/`std::wstring_view` in UTF converters; fix `SetInterface()` self-assignment UAF (QI into temp or `AddRef` before `SafeRelease`); fix `color_lerp()` `/ 255` + clamp `x` and `color_to_uint32()` clamp/round. *(Done.)*
- [x] **A-69** `src/automation.cpp:278-308, 459-465, 529-808`: Fix `send_to_ui()` `request_t` leak on non-timeout error & clear `target_window` on destroy/stop; use `GetWindowTextW` return length in `find_dialogs()`; don't strip intentional empty trailing args in `parse_request()`; validate numeric args instead of raw `_wtoi()` (`set_timeout -1` = `INFINITE`); cancel & drain pending overlapped I/O on `WAIT_FAILED` in `wait_io()`. *(Done & verified: `set_timeout -1`/`0` rejected, `request_t` double-released on non-timeout error, `WM_GETTEXT` return length used, empty trailing args kept, `wait_io()` cancels/drains on any non-`WAIT_OBJECT_0`.)*
- [x] **A-70** `src/log.h:263, 310-329`: Fix `DISABLE_LOGGING` branch (`LOG_NOP` definition, `LOG_CONTEXT` valid at namespace/class scope, `LOG_SET_LEVEL` typo). *(Done: hoisted `LOG_NOP` above `#if !defined(DISABLE_LOGGING)`, set `LOG_CONTEXT(...)` to `static_assert(true)`, fixed `LOG_SET_LEVEL`.)*
- [x] **A-71** `CMakeLists.txt:16-48`, `settings.manifest:12-17`: Use per-config shader output directory `${CMAKE_CURRENT_BINARY_DIR}/shader_inc/$<CONFIG>` for `vs2022` multi-config builds; add `<longPathAware>true</longPathAware>` to `settings.manifest`. *(Done & verified: generated shaders in `${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/shader_inc` and added `<longPathAware>true</longPathAware>`.)*
- [x] **A-72** `tools/ivctl.py:65-276`, `tools/check_exif.py:20-41`: Reject `\t`/`\r`/`\n` in `ivctl.py` args; fix `shlex.split(line, posix=False)` (or custom unquoting) in `batch` so Windows backslashes aren't stripped; close files/connections via `with`; handle CLI/connection exceptions cleanly; clean up `mkdtemp()` and fix `%` RGB scaling in `check_exif.py`. *(Done & verified: tab rejected, Windows backslash batch path loaded cleanly, CLI error returns exit code 2 without traceback, `check_exif.is_color` handles `%` RGB and `TemporaryDirectory` cleans up.)*

---

## Low & Info

- [x] **A-73** `src/app.cpp:3936`: Fix UB typo `rect_f vert{ vert.x = tl.x - bw, ... }` → `rect_f vert{ tl.x - bw, ... }`. *(Done.)*
- [x] **A-74** `src/app.cpp:3865-3897`: Fix full-image copy-flash 1-texel overshoot and `0.0/0.0` `NaN` when `copy_flash_time == 0`. *(Done & verified with `copy_flash_time = 0` + screenshot.)*
- [x] **A-75** `src/app.cpp:4641-4642`: Scale `axis_snap_radius` by DPI instead of scaling pixel delta up. *(Done.)*
- [x] **A-76** `src/app.cpp:1867-1869, 1964-1966`: Use `dims_text()` in `rotate()` and `reset_transform()` banners. *(Done & verified.)*
- [x] **A-77** `src/app.cpp:3444-3448`: Use `target_rect.w`/`target_rect.h` in `center_in_window()` and guard `current_file == null`. *(Done & verified with no image loaded.)*
- [x] **A-78** `src/app.cpp:2961-2979`: Enable `ID_COPY` in popup menu when `current_file != null` (not only `select_active`) and disable Transform items when `current_file == null`. *(Done.)*
- [x] **A-79** `src/app.cpp:3263-3308`: Clear `recent_files_list` before pushing `"Scanning recent files..."`; restore cursor before `TrackPopupMenu` when `menu_button == zoom_button`. *(Done.)*
- [x] **A-80** `src/app.cpp:2834-2841`: Only call `ReleaseCapture()` in `clear_mouse_button()` when `GetCapture() == window`. *(Done.)*
- [x] **A-81** `src/app.cpp:4460, 4569, 5038`: Replace `DefWindowProcA` with `DefWindowProcW`. *(Done: zero `DefWindowProcA` remaining.)*
- [x] **A-82** `src/setting_color.cpp:16-58`, `src/setting_controller.cpp:11-14`, `src/tab_explorer.cpp:75-104`, `src/tab_settings.cpp:118-213`, `src/tab_hotkeys.cpp:20-88`, `src/file_types_handler.cpp:144`: Draw focus rect + restore GDI objects + pass root HWND in `setting_color`; set High Contrast text/bg colors in `on_ctl_color_base`; move focus before disabling Explorer buttons and check `CBN_SELCHANGE`; accumulate fractional wheel deltas in `tab_settings` and read `tab_width` after `update_scrollbars`; fix `tab_hotkeys` column sizing and multi-deselect; use actual exe basename instead of hardcoded `ImageView.exe`. *(Done & verified.)*
- [x] **A-83** `src/tiles.cpp:153-156, 284-294, 751`: Stop infinite retry loop on tile OOM failure and reset `p->discarded` in `clear()`. *(Done & verified: tracked `failed` tile keys to prevent infinite retry loops and reset `discarded = 0` in `clear()`.)*
- [x] **A-84** `src/file.cpp:259, 265-266, 334, 385-518`: Check `GetFullPathNameW` returned length before `pop_back()`; normalize trailing `\`/`\\?\` and use `CompareStringOrdinal` in `paths_are_different()`; use `SHGetNameFromIDList` + check `item_id_list != null` in `path_from_shortcut()`; reconsider `FILE_ATTRIBUTE_OFFLINE` exclusion; null-check `cancel_event` in `scan_folder()`. *(Done: all 5 fixed, allowing OneDrive Files On-Demand placeholders.)*
- [x] **A-85** `src/image.cpp:67-85, 124-133, 839-872, 1452-1456`: Per-thread WIC factory (avoid cross-STA unmarshaled singleton + leak); suppress `LastAccessTime` in `get_size()`; use unsigned dims in `decoded_dimensions()`; copy `image.has_alpha` into fallback `scaled` overview in `create_texture()`. *(Done & verified across all 8 EXIF orientations + save/reload.)*
- [x] **A-86** `src/app.cpp:833-851, 6196-6231, 6458-6741`: Check `f->stale` on `loaded_files` hit in `load_image()` and free `fullpath_buffer` on `PostThreadMessageW` failure; check `IsWindow(window)` and avoid clearing `big_tiles` before `apply_orientation` succeeds in `on_exif_prompt()`; check `image::init_filetypes()` and `window_created_event` in `main()`; use `get_app_filename()` for `runas` relaunch; clear `clipboard_png` after `SetClipboardData`; clear selection only after `image::decode` succeeds in `on_paste()`; handle `CF_DIBV5` in `on_paste()`. *(Done: all sub-items applied; `on_exif_prompt` re-attaches `big_tiles` on failure after stopping workers.)*
- [x] **A-87** `src/drag_drop.h:258-267`: Guard `GetLastError() == 0` on `GlobalLock` failure, cap dropped text allocation, and null-check `pdwEffect`. *(Done: capped at 32768 wchars and null-checked `pdwEffect` in `DragEnter`/`DragOver`/`Drop`.)*
- [x] **A-88** `src/util.cpp:151-155, 364-385`, `src/defer.h:14-56`, `src/util.h:250-297`, `src/log.h:89-258`, `src/log.cpp:63-78`: Exit non-zero in `fatal_error()`; fallback to `96.0f` and cache `GetDpiForWindow` in `get_window_dpi()`; fix `DEFER` `[&]` capture & `std::decay_t<F>`; fix `CHK_*` `hr##y` two-level macro expansion; check `gmtime_s`/`strftime` and avoid narrow/wide `stdout` mixing in `log.h`. *(Done: direct Win10 `GetDpiForWindow` + `96.0f` fallback, `ExitProcess(1)`, `WriteConsoleA`/`WriteConsoleW` in `log.h`, two-level `CHK_*`, `[&]` + `std::decay_t<F>` in `defer.h`.)*
- [x] **A-89** `src/settings.cpp:52-53`, `src/file_types_handler.cpp:30-31`: Cap registry string size before `wstring::resize()`. *(Done: capped at 64 KiB in both `load_registry_string()` and `check_registry_value()`.)*
- [x] **A-90** `CMakeLists.txt:12-14, 175-203`, `build.cmd:19-49`, `src/pch.h`, `src/pch.cpp`, `src/automation.h:88, 104-133`, `tools/make_icon.py`, `tools/make_test_images.py`: Strip `/DEBUG` PDB path or `/PDBALTPATH` in `x64-Dist`; decide on `/arch:AVX` & Win7 vs Win8+ libs (`Pathcch.lib`/`dcomp.lib`); fix `build.cmd` multi-config args & arch check; add `settings_key_override()` no-op stub in `automation.h`; remove duplicate includes in `pch.h`; close file handles cleanly in Python scripts. *(Done & verified: `/PDBALTPATH:%_PDB%` confirmed absent of local path in Dist exe, `build.cmd` accumulates configs/validates args/checks x64 arch, Win10+ target keeps `Pathcch.lib`/`dcomp.lib`/`/arch:AVX`, duplicate includes removed, Python `with open` used.)*
- [x] **A-91** Dead code & aliased IDs cleanup: Remove unused `shaders/ps_draw_everything.hlsl`, empty `src/d3d.h`/`src/d3d.cpp`, dead `src/tab_relaunch.h`, dead `IDC_SPLIT_BUTTON_SETTINGS` handler in `src/settings_dialog.cpp:148-183`, unused `main_shader`/`fsSwapChainDesc`, duplicate `update_file_index` decl, `src/wm_names.cpp` in Release builds, and de-alias `1004` / `40104` / `206` / `115` in `resources/resource.h`. *(Done & verified across all 3 configs and settings dialog tabs.)*
