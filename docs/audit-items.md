# Audit action items

Actionable items from the code audit (December 2026). Each item has a stable ID,
where to look, what's wrong, the intended fix, and how to verify it with the
test automation hooks (`tools/ivctl.py`, see readme). Function names are given
alongside line numbers because line numbers drift.

Status: `[ ]` open, `[x]` fixed and verified, `[~]` in progress / partially done, `[-]` won't fix

Verification setup used below:

```
build.cmd all
python tools/make_test_images.py           # -> build/test_images/{basic,nav,edge,exif}
python tools/ivctl.py launch --fresh       # add --release to test the Release build
```

`T` below means `build/test_images`.

---

## P1 - high impact

### [x] IV-01 Busy-spins a core when minimized; renders continuously when idle
- **Where:** `main()` message loop (`PeekMessage` / `update()`), `render()` → `Present(1,0)`; `s_in_suspend`/`s_minimized` tracked but unused.
- **Problem:** `update()`/`render()` run whenever the queue is empty. Minimized, `Present` returns `DXGI_STATUS_OCCLUDED` immediately, so it's a pure spin. Visible, it renders at the monitor's refresh rate forever, even with a static image.
- **Measured:** minimized for 3 s = 4.6 s CPU. Visible idle = about 0.17 s per 3 s, and `frame_count` climbs at about 144/s.
- **Fix:** render only when dirty or animating (lerp in progress, message fading, selection marching ants, copy flash, crosshairs). Otherwise block in `MsgWaitForMultipleObjects`/`GetMessage`. When occluded or minimized, wait for a message instead of presenting. The "marching ants" and crosshair animations need a timer-driven redraw while they're active.
- **Verify:** `perf` CPU delta over 3 s minimized (`show min`) should be ≈ 0. When visible and idle, `state.window.frame_count` should stop increasing after `wait_idle`. Animations still work (`select`, then `screenshot` twice, and the ants move).

- **Done:**
  - The main loop draws a frame only if a message reached the window (`redraw_requested`, set in `WndProc` so sent messages count too) or `is_animating()` says something is moving: zoom/pan lerp, banner fade, copy flash, marching ants, crosshairs, settings sections, or the initial show. Otherwise it blocks in `MsgWaitForMultipleObjectsEx`.
  - When `Present` reports occluded, animation frames are throttled to 10/s.
  - `WM_INPUT` no longer requests a redraw. With `RIDEV_INPUTSINK` it arrives for every mouse movement system-wide, about 470/s observed. It is now also passed to `DefWindowProc`.
  - The first frame after idle uses a nominal dt, and the lerp factor is clamped so it can't overshoot.
- **Result:**
  - minimized: 4.6 s → 0.06 s CPU per 3 s;
  - visible and idle: 357 → 1 frames per 3 s, and that 1 is the automation query itself;
  - zoom, ants and banner fade verified still animating.

### [x] IV-02 Device-lost recovery returns the error, so the app quits
- **Where:** `render()`, the tail after `Present`.
- **Problem:** after recreating the device and resources it does `return hr;` with the original `DXGI_ERROR_DEVICE_REMOVED`, `update()` fails, and the main loop shows "fatal error" and exits. Also `create_resources()` ignores `create_device()` failure, `ResizeBuffers` errors other than removed/reset are ignored, and `EndDraw` `D2DERR_RECREATE_TARGET` is ignored.
- **Fix:** return S_OK after a successful recovery. Release `swap_chain` before recreating. Recreate the image texture from `current_file` without bumping `view_count`/`files_loaded`. Check the other HRESULTs.
- **Verify:** hard to trigger for real. Add an automation command `simulate_device_lost` that forces the recovery path (e.g. `ID3D11Device5`/`dxgidebug` isn't available on all systems, so simplest is a test flag that makes `render()` treat the next `Present` as `DEVICE_REMOVED`). Then `state` shows the same image and the app is still running.

- **Done:**
  - `recover_from_device_lost()` releases every device object, recreates device, resources and the image texture without `show_image` side effects, and returns S_OK.
  - Triggered by device-lost from `Present`, `ResizeBuffers` or `EndDraw` (`D2DERR_RECREATE_TARGET`).
  - If recreation fails, it retries every 250 ms instead of exiting.
  - `create_resources` now checks `create_device` and other `ResizeBuffers` errors.
  - New automation command: `simulate_device_lost`.
- **Result:** 3× simulated loss on Release and Debug (debug layer, break-on-error): image, rotation and selection preserved; `view_count`/`files_loaded` unchanged; copy still works. 80× repeated: memory flat after driver warm-up.

### [x] IV-03 Loader/scanner threads strand messages (stuck "loading…", dead next/prev)
- **Where:** `file_loader_function()`, `scanner_function()`.
- **Problem:** `MsgWaitForMultipleObjects(..., QS_POSTMESSAGE)` only wakes for *new* input. Each wake handles one message, so if two are queued, the second sits there until another message arrives.
- **Fix:** pass `MWMO_INPUTAVAILABLE` (via `MsgWaitForMultipleObjectsEx`) and drain with a `PeekMessage` loop. Better still, replace both with a proper work queue (condition variable or IOCP) plus a bounded worker pool. That also fixes IV-24.
- **Verify:** `load T/nav/img_01.png`, `wait_idle`, `setting cache_size_mb 16` (so neighbours aren't cached), then `batch` with `key right` ×5 back to back, then `wait_idle 5000`. `state.current_file` must be `img_06.png` and `cache.loading` empty. Today this can hang on an earlier image.

- **Done:**
  - Shared `get_thread_messages()` uses `MWMO_INPUTAVAILABLE` and drains the queue.
  - The scanner only scans the newest request (the UI ignores stale results anyway) and frees unprocessed requests at exit.
  - Checked `CoInitializeEx` in the scanner.
  - The pool/worker restructure is left for IV-24.
- **Result:** fixture `bigfolder/` (20k files). `load bigfolder/…`, `load nav/…`, `load exif/…` back to back: before, 3/3 runs stuck with `scan_pending` forever; after, 3/3 correct and next/prev works.

### [x] IV-04 WIC frame decoder leaked on every decode
- **Where:** `image::decode()`: `ComPtr<IWICBitmapSource> bmp_src = frame.Detach();`
- **Problem:** constructing a `ComPtr` from a raw pointer AddRefs, and `Detach` already transferred the reference, so the frame, decoder and stream leak.
- **Fix:** `bmp_src.Attach(frame.Detach())` or `CHK_HR(frame.As(&bmp_src))`.
- **Verify:** `load T/nav/img_01.png`, then `key right` ×29 then `key left` ×29 several times with `setting cache_size_mb 16`. `perf.private_mb` and `handles` should plateau instead of growing.

- **Done:** `CHK_HR(frame.As(&bmp_src))`.
- **Result:** A/B with the same build otherwise, 8 rounds of 58 decodes (`cache_size_mb 1`):
  - before: +7.6 MB private;
  - after: +1.8 MB and flattening (log ring buffer and heap warm-up).

### [x] IV-05 Background clipboard PNG thread races / adds stale data
- **Where:** `copy_selection()` (the detached `std::thread`) and `image::copy_pixels_as_png()`.
- **Problem:** the PNG is added later without `EmptyClipboard` or any ownership check:
  - two quick copies can leave the older PNG next to the newer DIB;
  - a copy made in another app during encoding gets the stale PNG added to it;
  - a failed `OpenClipboard` silently drops the PNG and leaks the `HGLOBAL`;
  - the thread isn't tracked at shutdown.
- **Fix:** render all formats on the UI thread from a delayed-rendering owner window (`SetClipboardData(fmt, NULL)` plus `WM_RENDERFORMAT`), or encode first and then set all formats in one Open/Empty/Set/Close. Alternatively, record `GetClipboardSequenceNumber()` after setting the DIB and only add the PNG if it hasn't changed. Retry `OpenClipboard` briefly, free the `HGLOBAL` on failure, and track the thread.
- **Verify:** `load T/basic/gradient_256x256.png`, `select 0 0 10 10`, `command copy`, `select 0 0 200 200`, `command copy`, wait 2 s, then `paste`. `state.current_file` must be 201×201, not 11×11. Add an automation `clipboard` command that lists formats and sizes to make this easier.

- **Done:**
  - The window owns the clipboard. The DIBs and a delayed-render PNG placeholder are set in one Open/Empty/Set/Close.
  - The PNG is still encoded on a (now tracked) thread-pool thread.
  - `WM_RENDERFORMAT` waits for the encode and hands it over. `WM_DESTROYCLIPBOARD` drops it. `WM_RENDERALLFORMATS` renders it at exit.
  - `OpenClipboard` is retried.
  - The copy path's `HGLOBAL`s use RAII (part of IV-29).
  - `image::copy_pixels_as_png` became `encode_png_to_hglobal`.
- **Result:**
  - Two quick copies (11×11 then 201×201): before, the clipboard PNG was 11×11; after, 201×201.
  - In-app paste is 201×201. The PNG survives app exit.
  - The "other app grabs clipboard mid-encode" race didn't reproduce before the fix, but it is now impossible by construction.

### [x] IV-06 Recent-files scan holds a mutex the UI thread needs
- **Where:** `recent_files::init()` (lock held for the whole Recent-folder walk), `recent_files::add()` (called from `show_image` on the UI thread).
- **Problem:** the first image shown can freeze the UI until all `.lnk` files are resolved, and `file::exists` on dead network targets can take seconds each.
- **Fix:** build the list in a local container without the lock, then swap it in under the lock. Have `add()` never block on the scan (queue additions and merge them).
- **Verify:** add a temporary slow-down (or a `.lnk` in `%APPDATA%\Microsoft\Windows\Recent` pointing at `\\nonexistent\share\x.png`), `launch` with a file argument, then `wait_idle`. The `log` timestamps for "Loading" vs "RECENT FILE" lines and `idle` responsiveness show whether the UI blocked. `state` should answer in < 100 ms during the scan.

- **Done:**
  - The scan builds a local set and merges it under a brief lock at the end. Files added meanwhile keep their newer times.
  - The scan is cancellable, and the exit wait is bounded by one shortcut resolution.
  - Checked `SHGetKnownFolderPath`.
  - Test hook (automation only): env `IMAGEVIEW_TEST_SLOW_RECENT_SCAN=<ms>`.
- **Result:** with a 4 s simulated scan:
  - before: showing the first image froze the UI for 3.8 s;
  - after: 80 ms;
  - quit mid-scan: 0.2 s.

---

## P2 - medium

### [x] IV-07 Registry LSTATUS checked with CHK_HR (errors ignored, uninitialized HKEY)
- **Where:** `settings.cpp` `load_registry_string`, `save_registry_string` (`RegCreateKeyExW`, `RegQueryValueExW`, `RegGetValueW`, `RegSetValueExW`).
- **Fix:** use `CHK_LSTATUS`. Treat `ERROR_FILE_NOT_FOUND` for a value as "use the default", not an error. Initialise `hk`. Also don't create the key when only reading.
- **Verify:** `launch --fresh`, then `settings` gives defaults and no error lines in `log 0 500 "Can't load setting"`. Make the key read-only (regedit permissions) and quit; the save failure should now be logged or reported.

- **Done:**
  - `load_registry_string` uses `RegGetValueW` + `CHK_LSTATUS`. A missing value is `S_FALSE` (use the default), and `ERROR_MORE_DATA` is retried.
  - `save_registry_string` and `reg_key_t` (RAII) checked properly. `delete_registry_key` tolerates not-found.
  - `load()` opens with `KEY_READ` and doesn't create the key. Each value is parsed into a temporary and validated (see IV-32); bad or unreadable values are logged and the default kept.
  - `main()` logs a `settings.save()` failure and carries on cleaning up.
- **Result:** `launch --fresh` gives defaults, no error lines, and no key is created until save. The save-failure path was code-reviewed only (making the key read-only needs an ACL change that was blocked in this environment).

### [x] IV-08 EXIF "prompt" mode: message box on worker thread; prefetched images never prompted/rotated
- **Where:** `image::decode()`, the EXIF block.
- **Fix:** decode without the transform and record the orientation on `image_file`. Ask on the UI thread when the image is *displayed*, then apply the rotation there: either reuse the existing rotate/flip view transform, or decode/transform on demand. Support orientations 5 and 7 (transpose/transverse) too; they're currently ignored.
- **Verify:** `setting image_rotation_option 2` (prompt). `load T/exif/orientation_1.jpg`, then `key right` through all 8 files. Each non-1 file should produce exactly one dialog (`dialogs`), owned by the main window and on the UI thread. After `dialog_click Yes`, `screenshot` shows red top-left. With option 1 (apply), all 8 screenshots show red top-left and `state.view` is 120×80. This covers 5 and 7.

- **Done:**
  - `decode` records `exif_orientation` and applies it itself only in "apply" mode. It no longer reads `settings` (the option travels on `image_file`) and never shows UI.
  - In "prompt" mode the file is flagged `orientation_pending`. `show_image` posts `WM_EXIF_PROMPT`, and the UI thread asks once (guarded against re-entry), re-finds the file by name after the modal (a nested load could have freed it), and applies `image::apply_orientation`.
  - TRANSPOSE (5) and TRANSVERSE (7) added. WIC flips before rotating, checked empirically.
- **Result:**
  - `tools/check_exif.py`: 8/8 correct in apply mode, and 8/8 in prompt mode answering Yes.
  - Revisiting cached files doesn't prompt again. "No" leaves the image raw with one prompt per file.
  - A use-after-free crash from prompting inside `show_image` was found and fixed along the way.

### [x] IV-09 Bogus colour context: whole file passed as an ICC profile
- **Where:** `image::decode()`, the `CreateColorContext` / `InitializeFromMemory(bytes, file_size)` lines.
- **Fix:** delete it (it copies the whole file and does nothing). Real colour management is IV-44.
- **Verify:** decode still works for everything in `T/basic` and `T/exif`. `perf.peak_working_set_mb` is lower when loading a large JPEG.

- **Done:** removed the colour-context block (note left pointing at IV-44).
- **Result:** every fixture in `basic/`, `exif/`, `nav/` and `edge/` still decodes.

### [x] IV-10 Prefetch does synchronous file I/O on the UI thread; hydrates cloud placeholders
- **Where:** `warm_cache()` → `get_image_file_size()` → `image::get_size()` (WIC opens the file); `file::scan_folder()` attribute filter.
- **Fix:** move size estimation into the loader thread (estimate after load, or decide cacheability there). Skip `FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS` / `RECALL_ON_OPEN` files for prefetch (but allow them when explicitly navigated to).
- **Verify:** `load T/nav/img_15.png`. The `log` lines for "Caching" should come from a non-UI context, and `idle` should answer immediately after `key right` even with `SLOW_THINGS_DOWN`-style delays added to `get_size`.

- **Done:**
  - Prefetch is two-step. A worker reads the header size (`start_size_probe` → `WM_PREFETCH_SIZE`), then the UI thread decides whether it fits.
  - Sizes are reserved while loading (`cache_reserved`) so concurrent prefetches can't overshoot the cache, and remembered per folder (`prefetch_sizes`).
  - Cloud placeholder files (`RECALL_ON_DATA_ACCESS|RECALL_ON_OPEN`) are skipped for prefetch.
  - Test hook: `IMAGEVIEW_TEST_SLOW_PROBE=<ms>`.
- **Result:**
  - With a 300 ms probe delay, `key right` returns in about 80 ms.
  - Cache limit 32 MB with 9 MB images: the old build had 111.7 MB in use, the new one 25.8 MB.

### [x] IV-11 Failed files retried on every navigation, with error banners for background prefetches
- **Where:** `on_file_load_complete()` failure branch, `warm_cache()`.
- **Fix:** remember failures (e.g. keep a failed `image_file` with its hresult in `loaded_files`, size 0) and don't re-prefetch them. Only show the banner if the failed file was the one requested.
- **Verify:** copy `T/edge/truncated.png` into a copy of `T/nav` as `img_10b.png`, `load img_09.png`, then `key right`/`key left` a few times. `log 0 500 truncated` shows one load attempt, and `state.message.text` only shows the error while that file is current.

- **Done:** failed prefetches are remembered (`prefetch_sizes[f] = 0`) and not retried. Background failures are only logged; a banner appears only for the requested file (shared `load_error_message`).
- **Result:** `nav_bad/` (undecodable `img_05b.png`): no stray banners while navigating near it, one load attempt, and "Can't load file img_05b.png - Unknown file type" when it is the current file.

### [x] IV-12 Images > 16384px silently downscaled; saving writes the downscaled copy
- **Where:** `constrain_dimensions()`, `image::decode()`, `save_current_image()`.
- **Fix:** keep the full-resolution pixels (tile the texture, or keep a downscaled texture for display but the original pixels for save, copy and crop). At minimum, show "displaying at N%" and warn before saving a downscaled image. Guard against 0-sized results for extreme aspect ratios.
- **Verify:** `load T/edge/huge_17000x100.png`, then `save <tmp>/h.png`. `magick identify` must report 17000×100. `T/edge/tall_100x20000.png` likewise. `state.current_file.width` should report the true size.

- **Done:**
  - Pixels are kept at full resolution (save, copy and crop are lossless) unless decoded size > 1 GB, which falls back to a 16384 downscale on load.
  - The GPU texture gets an area-averaged downscaled copy when a side exceeds 16384.
  - Title and banner show the real (rotated) size, plus "(shown at N%)". Copy says "at display resolution". The pixel readout maps texture to image coordinates.
  - Saving an image that was reduced on load asks first.
  - `constrain_dimensions` never returns 0.
  - `state.current_file` gains `source_width/height` and `downscaled_on_load`.
- **Result:**
  - Old build saves `huge_17000x100` as 16384×96 (rotated 96×16384) and `tall_100x20000` as 81×16384.
  - New build saves 17000×100, 100×17000 and 100×20000.
  - A 17000×17000 image falls back to 16384² with the title "17000x17000 (shown at 96%)".
- **Follow-up (tiled rendering, supersedes the 1 GB limit and display-resolution copy):**
  - Investigation: 16384 is the D3D11/D3D12 hardware feature-level limit (RTX 3080 Ti rejects 16385 with `E_INVALIDARG`, WARP accepts 32768; D2D on hardware is also 16384). WIC decodes far beyond it (pixel-exact up to 33000², 4.06 GiB) as long as `CopyPixels` is called in strips (its buffer size is a UINT). WIC can't open files over 4 GB.
  - Pixels kept at full resolution up to half of physical RAM (min 1 GB); bigger images are scaled just enough to fit (not to 16384). Decode is in strips; EXIF orientation is done by `copy_mapped` (no WIC flip rotator, no 4 GB limit).
  - `image::pixel_mapping` describes any flip/rotate/crop. `display_mapping()` derives it from the shader's texture transform, so save, copy and crop (now CPU, from the full-resolution pixels) always match the screen. Save pulls strips from a `mapped_source` (an `IWICBitmapSource`) through `WriteSource`, so >4 GB images save.
  - Layout is in image pixels (`texture_width/height` = image size). The overview (area-averaged, ≤ 16384, made on the loader thread) is drawn as before; `src/tiles.cpp` draws 2048 px tiles (16 px gutter, 4 mips) over it when the image is shown bigger than the overview. Level L tiles are box-downscaled by 2^L on worker threads, uploaded ≤ 4 per frame, a ring around the visible ones is prefetched, 512 MB VRAM budget with LRU eviction (visible tiles never evicted), nearby-level tiles are drawn under the current level while it arrives. Tiles are cleared before anything frees/replaces the current pixels (show, paste, crop, EXIF prompt/setting, shutdown) and dropped on device loss.
  - Clipboard copies refuse > 4 GB (DIB sizes are 32 bit). `open_clipboard` retries for up to 5 s, letting sent messages (`WM_RENDERFORMAT` for our delayed PNG) through, and logs who holds it on failure; paste uses it (it used to call `OpenClipboard` once, which failed after big copies while another process read them).
  - Automation: `state.tiles` (level, visible/resident counts, queue, VRAM), `state.view.image_width/height`, `idle.tiles_loading` (`wait_idle` waits for visible tiles).
- **Follow-up result:**
  - 33000² (4.06 GiB) loads at full resolution in ~8 s. Screenshot check of every screen pixel against the coordinate-encoded image: exact at 1:1 and 1.21× under all 8 flip/rotate combinations, within tolerance zoomed out (29/29). 100000×4000 at levels 1 and 2, plain and rotated (14/14).
  - Save/copy/crop bit-identical to the old GPU/WIC paths for 10 flip/rotate combinations. Rotated 4 GiB PNG save 18 s, JPEG 3 s, pixel checked. JPEG/BMP/TIFF/PNG of a rotated 40000×100 correct.
  - Device lost, panning (ring already resident), navigating away mid-load ×6, crop of a crop mid-load, 70000×4000 crop stays tiled, 640 MB copy + paste while the clipboard image is current, EXIF setting change mid-load, and quit mid-load all pass (paste 4/4 after the clipboard fix). No D3D11 debug-layer messages captured in a Debug-build session.

### [x] IV-13 Drag/drop: effect not set, leaks, wrong unlock handle, `delete this` on a static
- **Where:** `drag_drop.h` `CDragDropHelper::DragEnter/DragOver/Drop/Release`, plus `file_dropper` global.
- **Fix:**
  - Set `*pdwEffect = DROPEFFECT_COPY` (or `DROPEFFECT_NONE` for unusable data) in all three callbacks; never leave MOVE in the mask.
  - Release `_pdtobj` and clear the drop tip in `Drop`.
  - `ReleaseStgMedium` the `GetData` result, and call `GlobalUnlock(s.hGlobal)`.
  - Make `Release` not delete a non-heap object (static lifetime, so refcounting is a no-op).
  - Move `OleInitialize` out of the static constructor into `main()`, with a matching `RevokeDragDrop`/`OleUninitialize`.
- **Verify:** manual: drag a file from Explorer on the same drive. The cursor shows Copy (not Move) and the source file still exists afterwards. Add automation `drop <path>` that calls `on_drop_shell_item` with a shell item array to cover the load path.

- **Done:** rewrote `CDragDropHelper`:
  - Only COPY (or LINK) is ever reported, and NONE for data it can't use.
  - `Drop` releases `_pdtobj` and clears the drop tip.
  - `GetData` is unlocked and released, and the text is length-bounded.
  - Static lifetime, so `Release` doesn't delete.
  - `OleInitialize`/`OleUninitialize` live in `main()`; the drop target is revoked in `WM_DESTROY`.
  - New automation `drop <path> | drop text:<string>` goes through the real `IDropTarget` methods and reports the effects.
- **Result:**
  - Offering COPY|MOVE|LINK gives COPY for files and text paths, and NONE on drop for non-path text.
  - 200 drops: handles flat after warm-up (745 → 761 → 761), GDI/USER flat.

### [x] IV-14 Mouse wheel zoom ignores small deltas (precision touchpads)
- **Where:** `OnMouseWheel()`: `zDelta * 10 / WHEEL_DELTA`.
- **Fix:** do the zoom maths in float, or accumulate the remainder.
- **Verify:** `load T/basic/red_64x48.png`, `wheel 640 360 8` ×15, `wait_idle`. `state.view.zoom` must be > 1 (today it stays at 1).

- **Done:** `do_zoom` takes a float percentage; the wheel uses `zDelta * 10.0f / WHEEL_DELTA`.
- **Result:** 15 wheel events of delta 8: zoom stayed 1.0 on the old build and reached 1.105 on the new.

### [x] IV-15 CF_DIB paste builds a wrong BMP header for V4/V5 headers and palettised DIBs
- **Where:** `on_paste()` CF_DIB branch.
- **Fix:** compute `bfOffBits = sizeof(BITMAPFILEHEADER) + biSize + color table (biClrUsed, or 1<<biBitCount for ≤8bpp) + (BI_BITFIELDS && biSize == 40 ? 12 : 0)`. Check the buffer is at least `sizeof(BITMAPINFOHEADER)` before reading it. Consider preferring CF_DIBV5.
- **Verify:** needs an automation `set_clipboard_dib <bmp file> [v5]` helper (or a small Python ctypes script) to put 8bpp, 24bpp and V5 DIBs on the clipboard, then `paste` and `screenshot`/`state` for each.

- **Done:** `bfOffBits` = header size (V4/V5 aware) + masks (only for 40-byte headers with BITFIELDS/ALPHABITFIELDS) + colour table (`biClrUsed`, or `1 << bpp` for ≤ 8 bpp). Short buffers and bad `biSize` are rejected before reading.
- **Result:**
  - Test DIBs: 24 bpp, 32 bpp BITFIELDS, 8 bpp with a 4-entry and a 256-entry palette, and a V5 header.
  - All paste correctly on the new build. V5 failed on the old build ("image is unrecognized").
  - Truncated and oversized headers now give "data is invalid" instead of reading past the buffer.

### [x] IV-16 Settings dialog has no keyboard navigation
- **Where:** `settings_ui::handle_dialog_message()`, main message loop.
- **Fix:** call `IsDialogMessageW(settings_dlg, &msg)` in the loop (keep the Esc handling).
- **Verify:** `post settings`, then with the dialog focused press Tab and check focus moves (manual, or add an automation `focus` query returning the class and ID of `GetFocus()` for the dialog's thread).

- **Done:**
  - Main loop body factored into `dispatch_message`. `handle_dialog_message` calls `IsDialogMessageW` and scrolls the focused control into view.
  - All child dialogs are `DS_CONTROL`, and bool checkboxes got `WS_TABSTOP`.
  - Section headers are owner-drawn buttons (they look the same, plus a focus rect), so Space/Enter toggle them.
  - Rows of collapsed sections are hidden, not just clipped. Focus moves to the header when its section collapses.
  - Ctrl+Tab / Ctrl+Shift+Tab switch pages.
  - New automation: `focus [settings]` and `focus_key <key> [shift] [ctrl]`.
- **Result:**
  - Before: Tab never moved focus.
  - After: Tab cycles Revert plus the 6 headers when collapsed, and 67 stops when all expanded. Space toggles sections and checkboxes (e.g. `auto_paste`). Esc still closes. Ctrl+Tab reaches About, and Tab then reaches Copy.
  - Follow-up: the bool checkbox has no caption, so it shows no focus rectangle.

### [x] IV-17 Cursor can stay hidden; capture state not reset on deactivate
- **Where:** `on_mouse_button_down/up` (`ShowCursor` pairing), `OnActivateApp`, no `WM_CAPTURECHANGED` handler.
- **Fix:** track "cursor hidden by us" in a bool and show/hide only on transitions. Handle `WM_CAPTURECHANGED` (and deactivation) by clearing `mouse_grab`, restoring the cursor and calling `ReleaseCapture`.
- **Verify:** `mouse_down 640 360 middle`, then `cancel_mode` (simulates losing capture). `state.input.cursor_showing` must be true and `mouse_grab` 0. Also `post settings` while the button is held.

- **Done:**
  - `hide_cursor`/`restore_cursor` only call `ShowCursor` on transitions.
  - New `abandon_mouse_buttons()` (clear grab, restore cursor, finalise a selection drag) runs on `WM_CAPTURECHANGED` (capture taken by another window) and on deactivation, which also releases capture.
  - `state.input.cursor_display_count` added.
- **Result:**
  - Middle-button down then capture lost: old build left display count −1 and grab=2, so the cursor stayed hidden and later moves kept zooming. New build: 0 and 0.
  - A second press-and-release with the dialog open no longer drifts the count (old: −2 → −1).
  - Selection drag interrupted: the selection is finalised instead of following the mouse with no button down.
  - `WM_ACTIVATEAPP(FALSE)` while held: grab and capture cleared, cursor shown.

### [x] IV-18 Cancelled file read returns with overlapped I/O still pending
- **Where:** `file::load()`, the `CancelIo` branches.
- **Fix:** after `CancelIo`, `GetOverlappedResult(file_handle, &overlapped, &n, TRUE)` before returning.
- **Verify:** code review, plus `kill` during a load of `T/edge/huge_17000x100.png` with `SLOW_THINGS_DOWN 1` shouldn't crash (Debug, App Verifier if available).

- **Done:** every early return after `ReadFile` goes through `abandon_io()`: `CancelIoEx` then `GetOverlappedResult(..., TRUE)`, so the buffer, the stack `OVERLAPPED` and the event outlive the I/O. Also covers the error and `WAIT_ABANDONED` branches.
- **Result:** code review. An in-flight cancel can't be produced reliably on a local disk (reads of a 137 MB file finish before `quit` arrives). Quitting during loads of 137 MB files: 12/12 clean exits on Debug.

### [x] IV-19 Single-instance check is racy
- **Where:** `main()`, the `reuse_window` / `FindWindowW` block.
- **Fix:** named mutex (`CreateMutexW` + `ERROR_ALREADY_EXISTS`) as the primary check. If another instance holds it, wait briefly for its window to appear, then forward the command line.
- **Verify:** start 5 instances at once with the same `IMAGEVIEW_AUTOMATION=multi` env and different files, e.g. a PowerShell loop of `Start-Process` (test instances only find each other). Exactly one `imageview.exe` process remains and its `state.current_file` is one of the files.

- **Done:**
  - Named mutex `Local\<window class>_instance` (so automation instances stay separate).
  - The owner is the instance. Others wait (up to 10 s) for its window and forward the command line, or take over if the owner exits first.
  - Released before relaunch-as-admin.
- **Result:** 5 instances started at once with `reuse_window` on:
  - old: 5 survivors in 5/5 runs;
  - new: exactly 1 survivor in 5/5 runs, the others exit 0 after forwarding;
  - `reuse_window` off: all 3 instances run.

### [x] IV-20 App silently exits if `GetPhysicallyInstalledSystemMemory` fails
- **Where:** `main()`.
- **Fix:** don't `CHK_BOOL` it; fall back to `GlobalMemoryStatusEx` and log.
- **Verify:** code review (fails on some VMs / bad SMBIOS).

- **Done:** on failure, log and fall back to `GlobalMemoryStatusEx().ullTotalPhys`; the value is only displayed on the About page.
- **Result:** code review (can't make the call fail here).

### [x] IV-21 Out-of-memory = abort (exceptions disabled), unbounded allocations
- **Where:** `file::load()` (up to 4 GB), `image::decode()` (1 GB pixels + 1 GB IWICBitmap for EXIF), `image::save()` (full copy), prefetch concurrency.
- **Fix:** check sizes against available memory before allocating, and use non-throwing allocation (`new (std::nothrow)`, or `VirtualAlloc` for big buffers) so failures become HRESULTs. Avoid the extra copy in `save()`. Bound concurrent decodes.
- **Verify:** `load` a ~2 GB file, or a 16384×16384 PNG with `setting cache_size_mb 16`. The app shows an error banner instead of disappearing (`ivctl ping` still answers).

- **Done:**
  - `check_can_allocate` / `resize_buffer` (util) commit-probe big allocations with `VirtualAlloc` (respects job limits and the page file, plus 64 MB headroom) and return `E_OUTOFMEMORY` instead of throwing.
  - Used for the file read buffer, decode pixels, the EXIF-orientation copy, the oversize-texture downscale, crop and clipboard reads.
  - `save()` no longer makes its own full copy.
  - Concurrent decodes are bounded by IV-24.
- **Result:** under a Job-object memory limit:
  - old: loading a 17000² image at 600 MB killed the process;
  - new: banner "Can't load file … Not enough memory resources", the next load works, clean exit;
  - a 137 MB file at 200 MB: same.
  - `GlobalMemoryStatusEx` turned out to ignore job limits, which is why a commit probe is used.

### [x] IV-22 Data races: `localize()` cache and `settings` read from worker threads
- **Where:** `localize()` static `unordered_map`; `image::decode()` reads `settings.image_rotation_option`.
- **Fix:** pre-load the string table at startup (or guard with a mutex/SRW lock). Pass the needed settings into the decode request by value.
- **Verify:** code review. Run the IV-03 navigation stress with a Debug build under App Verifier / ThreadSanitizer-equivalent if available.

- **Done:**
  - `localize()` no longer caches; `LoadStringW` with length 0 returns a read-only pointer into the resource, which is thread-safe.
  - `decode` no longer reads `settings` (IV-08).
  - No worker-thread code reads `settings` (the cache-limit reads are all on the UI thread).
- **Result:** code review; strings still appear (e.g. the load-error banners above).

### [x] IV-23 Error macros turn some failures into S_OK; CRT errors reported via GetLastError
- **Where:** `util.h` `_DO_BOOL` (returns `log_win32_error(..., 0)` = `S_OK` when `GetLastError()==0`), `file.cpp` `get_path_parts` (`_wsplitpath_s` errno → `GetLastError`), `get_window_text` on empty text.
- **Fix:** `_DO_BOOL` should return `E_FAIL` (or `HRESULT_FROM_WIN32(ERROR_GEN_FAILURE)`) when the last error is 0. `get_path_parts` should map errno with `HRESULT_FROM_WIN32(ERROR_BAD_PATHNAME)`. `get_window_text` should treat length 0 as an empty string, not an error.
- **Verify:** `load` a path longer than 260 chars (create it with `\\?\` in Python) and check for a clear error. `state` on a window with an empty title.

- **Done:**
  - `log_win32_error` and `display_error` return `E_FAIL` when the last error is 0.
  - `get_path_parts` sizes its buffers to the path (so `\\?\` long paths work) and maps the `_wsplitpath_s` errno to `ERROR_FILENAME_EXCED_RANGE`/`ERROR_BAD_PATHNAME`.
  - `get_window_text` treats an empty string as success.
- **Result:**
  - A 425-character `\\?\` path: old build failed with a random error and showed no message. New build loads it, scans the folder (2 files) and navigates.
  - Clearing a settings edit box: the old build logged `ERROR 00000000 (GetWindowTextLengthW)`, the new one logs nothing.

### [x] IV-24 One OS thread per prefetch; 113 threads observed
- **Where:** `start_file_loader()` → `thread_pool.create_thread()` for every load.
- **Observed:** `perf.threads` = 113 after viewing 5 small images. Some will be driver/D3D/WIC threads; needs investigating.
- **Fix:** bounded worker pool (e.g. `min(4, cores)`) with a priority queue (requested file first, then nearest neighbours). Cancel stale prefetches when the folder changes.
- **Verify:** `perf.threads` before and after navigating `T/nav` end to end. It should stay roughly constant and much lower.

---

- **Investigated:** new automation `threads` groups threads by start module. The app has 4 threads of its own. The NVIDIA D3D11 driver (`nvwgf2umx.dll`) had 69 at startup and 103 after the first texture. Loader threads are short-lived and didn't accumulate.
- **Done:**
  - `D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS`: renders from one thread, on demand.
  - Prefetch loads and size probes go through a bounded queue (`thread_pool.queue_work`, `clamp(cores/2, 2, 4)` transient workers, nearest-first order). Requested loads still get their own thread immediately.
  - If a requested file is still queued, it is taken out and loaded at once (no size probe).
  - Queued work is dropped at shutdown.
  - `idle` reports `prefetch_queued`/`prefetch_running`.
- **Result:**
  - Threads 115 → 48. Screenshots are pixel-identical, navigation timing is unchanged (noise), and private memory is 4 MB lower.
  - With a 300 ms probe delay: peak 4 running and 13 queued. Requesting the last-queued neighbour takes about 90 ms (old unbounded build: about 310 ms).
  - Quit with queued slow probes waits only for the running ones (0.66 s).

## P3 - low / correctness nits

### [x] IV-25 `CHK_NULL` pops a modal message box from anywhere
- **Where:** `util.h` `_DO_NULL` → `display_error()`.
- **Fix:** make `CHK_NULL` behave like the other macros (log and return `HRESULT_FROM_WIN32(GetLastError())`). Report errors to the user only at the UI layer.
- **Verify:** `dialogs` stays empty in the failure-path tests above.

- **Done:** `_DO_NULL` logs and returns `HRESULT_FROM_WIN32(GetLastError())` (E_FAIL if no error was set) like the other macros. No message box.

### [x] IV-26 `USE_DIRECTOMPOSITION` typo
- **Where:** `pch.h` defines `USE_DIRECTOMPOSITION` but the code tests `USE_DIRECTCOMPOSITION`.
- **Fix:** fix the spelling, and also fix `toggle_fullscreen()` resetting `GWL_EXSTYLE` to 0 (it would drop `WS_EX_NOREDIRECTIONBITMAP`). Make it a CMake option if it's wanted.
- **Verify:** build with it set to 1 and run `screenshot`.

- **Done:**
  - `USE_DIRECTCOMPOSITION` spelt correctly in `pch.h`, defaulting to 0.
  - New CMake option `IMAGEVIEW_DIRECTCOMPOSITION` (OFF by default).
  - `toggle_fullscreen` keeps the existing extended style.
- **Result:** the DirectComposition build renders, and `screenshot` is correct before and after a fullscreen round trip.

### [x] IV-27 Font family names crossed
- **Where:** `create_text_formats()`: banner uses `label_font_family_name`, label uses `banner_font_family_name`.
- **Fix:** decide which is intended (monospace for coordinates looks deliberate) and rename the variables to match.

- **Done:** the names now match what's used: banner is Noto Sans, labels are Roboto Mono (the monospace for coordinates was deliberate). Rendering is unchanged.

### [x] IV-28 `copy_selection_to_texture` creates a USAGE_DEFAULT texture with CPU read access
- **Where:** `copy_selection_to_texture()`, first `CreateTexture2D`.
- **Fix:** `CPUAccessFlags = 0` (it's copied to a staging texture anyway).
- **Verify:** Debug build with the D3D debug layer: `select 0 0 10 10`, `command copy`, `command crop`. `log 0 50 D3D11` is clean and both commands succeed.

- **Obsolete:** `copy_selection_to_texture` was removed when copy/crop moved to the CPU (large-image work).

### [x] IV-29 `HGLOBAL` leaks on clipboard error paths
- **Where:** `copy_selection()`, `copy_pixels_as_png()`, `copy_string_to_clipboard()`.
- **Fix:** `GlobalFree` on every failure path before ownership passes to `SetClipboardData`.

- **Done:** `copy_string_to_clipboard` uses `GMEM_MOVEABLE`, frees the block on every failure path (a deferred `GlobalFree` cancelled once `SetClipboardData` succeeds), and retries `OpenClipboard`.

### [x] IV-30 `WM_NCCREATE` not passed to `DefWindowProc`
- **Where:** `OnNCCreate()` / `WndProc`.
- **Fix:** call `DefWindowProcW` (via `FORWARD_WM_NCCREATE`) and return its result.
- **Verify:** `state.window.title` is correct immediately after `launch`.

- **Done:** `OnNCCreate` forwards to `DefWindowProcW` first and fails creation if that fails.
- **Result:** `state.window.title` is "ImageView" immediately after `launch`.

### [x] IV-31 `WINDOWPLACEMENT.length` never initialised
- **Where:** `settings_fields.h` default, `toggle_fullscreen()`, `OnDestroy()`.
- **Fix:** set `length = sizeof(WINDOWPLACEMENT)` before each `GetWindowPlacement`. Validate loaded placement (length, rect non-empty).
- **Verify:** `launch --fresh`, `command fullscreen`, `command fullscreen`, `kill`, `launch`. The window comes back at the same rect (`state.window.window_rect`).

- **Done:** `length` is set before both `GetWindowPlacement` calls and in `OnNCCreate`. `settings_t::sanitize()` fixes the length, and treats an empty or more-than-32768 rect as a first run.
- **Result:** the window rect (210,160)-(1110,760) survives a fullscreen round trip and a relaunch.

### [x] IV-32 Settings from the registry not validated (out-of-range enums/ranges)
- **Where:** `settings.cpp` `parse_enum`, `parse_ranged`, `parse_uint`.
- **Problem:** e.g. `zoom_button=7` indexes past `mouse_click[3]`, `dash_length=0` divides by zero, and a large `grid_multiplier` is an undefined shift.
- **Fix:** validate against the enum maps and the min/max in `settings_fields.h`; fall back to the default.
- **Verify:** `setting zoom_button 7` and `setting dash_length 0` must fail (or clamp), and the app keeps running.

- **Done** (with IV-07): `parse_ranged`/`parse_enum` validate against `settings_fields.h` min/max and the enum maps. `sanitize()` resets `grid_multiplier > 7`. The automation `setting` command uses the same validation.
- **Result:** the old build accepted `zoom_button=7`, `dash_length=0` and `grid_multiplier=40` from the registry. The new one logs "Ignoring invalid setting" and keeps the defaults, and `setting zoom_button 7` is rejected.

### [x] IV-33 Save: non-atomic overwrite, metadata dropped, stale cache after overwrite; transform order check
- **Where:** `image::save()`, `save_current_image()`.
- **Fix:**
  - Write to a temp file in the same folder, then `ReplaceFileW`/`MoveFileExW`.
  - Copy metadata (EXIF minus orientation, ICC, DPI) via `IWICMetadataQueryWriter` where the format allows.
  - After saving over a cached file, evict it from `loaded_files`.
  - Initialise `options` (C6001) and remove the commented-out swaps.
- **Verify:**
  - Rotate 90 + flip H was checked during setup and saves correctly. Still check rotate 270 + flip V and rotate 180 + both flips: `load T/basic/quadrants_200x100.png`, apply the transform, `save`, then compare saved quadrant colours with a `screenshot`.
  - Save over the current file, `key right`, `key left`; the new content shows.

- **Done:**
  - `image::save` encodes to `<name>.<tick>.imageview-tmp` in the same folder, then `ReplaceFileW` (keeps attributes and ACL) or `MoveFileExW`. The temp file is deleted on failure.
  - Resolution is copied from the original file. EXIF is copied JPEG to JPEG, with orientation reset to 1 because the pixels are saved as shown.
  - ICC isn't copied: decoded pixels are sRGB now (IV-44).
  - `forget_cached_file()` drops the saved-over file from the cache. If it's the current image, it's marked `stale` and dropped once something else is shown.
  - `paths_are_different` now normalises with `GetFullPathNameW` first. The save path and the cache keys differed only in slash direction, so the stale entry was never found.
  - The `options`/commented-out swaps went with the save rewrite for large images.
- **Result** (`low_batch2.py`):
  - JPEG to JPEG keeps 7 of 7 EXIF tags, with orientation 1.
  - Saving over a read-only file fails with "Access is denied", leaves it untouched, and leaves no temp files.
  - Saving over the current file, or over a cached neighbour, shows the new content after `key right`/`key left`.
  - Rotate 270 + flip V and rotate 180 + both flips save pixel-identical to the screen.

### [x] IV-34 `show_image` failure leaves `current_file` pointing at the new file with the old texture
- **Where:** `show_image()`.
- **Fix:** only set `current_file`/`rotation` after the texture is created.
- **Verify:** add a test hook to fail `create_texture` and check that `state.current_file` is unchanged.

- **Done:**
  - `show_image` creates the texture before touching `current_file`/`rotation`.
  - On failure it shows the error, and the tile renderer goes back to the old image.
  - If it was re-showing the same file, it drops to no image rather than showing a texture that doesn't match the pixels.
  - New automation command `fail_next_texture`.
- **Result:** after `fail_next_texture` + `load exif_rich.jpg`:
  - `state.current_file` is still `coords_300x200.png`, with its title and texture, and the banner shows the error.
  - The next load of the same file works.

### [x] IV-35 Folder scan failure never reported; path buffer leaked on early return
- **Where:** `do_folder_scan()`.
- **Fix:** always send a result (with an hresult) to the UI. Free `folder_path` via RAII before any `CHK_HR`. Show a message on failure.
- **Verify:** `load` a file in a folder you can read but not list (deny List Folder on a test dir). `state.folder.scan_pending` becomes false and a message is shown.

- **Done:** `do_folder_scan` always sends a `folder_scan_result` (new `hr` field; empty file list on failure) unless quitting. `on_folder_scanned` shows "Can't list the files in <folder> - <error>" for 5 s.
- **Result:** with List Folder denied on a test dir, `load x.png` shows the image, `scan_pending` becomes false, and the message appears.

### [x] IV-36 Dead "first file failed → quit" branch in `display_image`
- **Where:** `display_image()`; failed loads never get there (`on_file_load_complete` handles them).
- **Fix:** decide the intended behaviour for a bad file on the command line and implement it in `on_file_load_complete`, or delete the branch.

- **Done:** branch deleted. A bad file on the command line leaves the window open with the error in the banner (the existing `on_file_load_complete` behaviour), which seems better than quitting.

### [x] IV-37 DPI change leftovers
- **Where:** `OnDpiChanged()`.
- **Fix:** re-measure `small_label_size`, and scale `target_rect` as well as `current_rect`.
- **Verify:** move the window between monitors with different scaling (manual), or `window` it onto the other monitor, then `screenshot`.

- **Done:**
  - `small_label_size` is measured in `create_text_formats()`, so it is redone on a DPI change.
  - `OnDpiChanged` scales `current_rect` and `target_rect` about the window centre, so the subsequent resize keeps the centre texel in the middle.
  - A `create_text_formats` failure is logged.
- **Result:** with a simulated `WM_DPICHANGED` 96→144 on a zoomed image, width goes 360→540 and the centre texel uv is unchanged (0.522, 0.525). It renders with a selection, and going back to 96 restores 360.

### [x] IV-38 Logging nits
- **Where:** `log_win32_error` (`{:08x}` on a negative HRESULT prints `-7ff8fff2`); release builds log at debug level.
- **Fix:** cast to `uint32` for hex. Default release `log_level` to `info`, or compile out `LOG_DEBUG` in release with `LOG_LEVEL_MAX`.
- **Verify:** `log 0 20 ERROR` shows `8007xxxx`-style codes.

- **Done:**
  - `log_win32_error` formats `static_cast<uint32>(hr)`, and the WM trace casts `lParam`.
  - Release builds default to `info`. The automation mode switches to `debug` at startup (`capture_log`) so tests still see everything.
- **Result:** before this, a `CHK_HR` failure logged `ERROR -7ff8ff85`; the same path now logs `8007007b`.

### [x] IV-39 Hotkey labels for extended keys
- **Where:** `hotkeys.cpp` `get_key_text()`: `GetKeyNameTextW((scan & 0x7f) << 16)` drops the extended bit.
- **Fix:** set bit 24 for extended keys (Home/End/Ins/Del/arrows/PgUp/PgDn/Divide etc).

- **Done:** `MapVirtualKeyExW(..., MAPVK_VK_TO_VSC_EX)`, with bit 24 set for 0xE0-prefixed scan codes.
- **Result:** hotkey names in the log are `Right`, `Left`, `Ctrl-Right` etc. (they were the numpad names before).

### [x] IV-40 `make_lowercase` builds `std::locale("")` on every call
- **Where:** `util.h`; called per file in `scan_folder` via `can_load_file_extension`.
- **Fix:** use `LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, ...)` or `CharLowerBuffW`.
- **Verify:** time the scan of a folder with ~10k files (`log` timestamps for "Scan folder" vs "images found").

- **Done:** `make_lowercase(std::wstring)` uses `LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE)`. The `std::locale` template is kept only for narrow strings.
- **Result:** `UPPER.PNG` loads and saves as `OUT.JPG`.

### [x] IV-41 Per-view side effects on the UI thread
- **Where:** `show_image()`: `file::set_access_time` (opens the file again) and `recent_files::add` (`SHAddToRecentDocs` for every image arrowed through).
- **Fix:** move both off the UI thread. Consider only adding to Recent for explicitly opened files, not every next/prev.

- **Done:** `set_access_time` and `recent_files::add` run on the thread pool (with COM initialised for `SHAddToRecentDocs`).
- **Recent only gets files you opened:**
  - These count as opening a file: the command line (including one forwarded by a second instance), File > Open, the Recent menu, a pasted or dropped path, and automation `load`.
  - These don't: arrowing through a folder, reloading after a settings change, and reopening the last file at startup.
  - `load_image(path, explicit_open)` records the path in `recent_pending`. `show_image` adds the file to Recent only if it's that file. A later non-explicit load clears it, so arrowing away before the file arrives doesn't add it.
  - Saving still adds the saved file, as before.
  - `state.cache` now includes `recent` and `recent_pending`.
- **Result** (`recent_test.py`):
  - After `load a`, Recent has a. After arrowing to d it still has only a, but d's access time is updated.
  - Explicitly loading the already-cached c adds c. Arrowing on to e doesn't add anything.

### [x] IV-42 Save dialog extension matching by substring
- **Where:** `dialog::save_file()`, `wcsstr(filter_specs[i].pszSpec, ext.c_str())`.
- **Fix:** tokenise the spec on `;` and compare `*.ext` exactly. Handle an empty extension.

- **Done:** the filter spec is split on `;` and each `*.ext` token is compared exactly (case-insensitive). An empty extension never matches, so it falls back to PNG.
- **Not run:** the save dialog isn't automated. Checked by reading the code.

### [x] IV-43 Explorer tab ignores install/remove failures
- **Where:** `tab_explorer.cpp` `on_command_explorer`.
- **Fix:** check the HRESULTs and show the error text in the status line.

- **Done:** Add, Remove and Purge check their HRESULTs. On failure the status line shows "Failed: <error>" and stays until the next action. Purge only sets `settings_purged` if the settings were actually deleted.
- **Not run:** this needs the settings dialog and registry changes. Checked by reading the code.

### [x] IV-44 No colour management; mipmaps from straight alpha in gamma space
- **Where:** `image::decode()`, `create_texture()`, `ps_texture.hlsl`.
- **Fix:** apply the embedded ICC profile → sRGB (or display profile) via `IWICColorTransform`. Premultiply before generating mips (or generate mips manually) to avoid dark fringes on transparent images.
- **Verify:** `load T/basic/alpha_128x64.png`, `wheel` out to ~25%, `screenshot`, and check there's no dark edge. Wide-gamut test image: manual.

- **Done:**
  - **Colour management:** `convert_to_srgb()` in `decode` wraps the source in an `IWICColorTransform` to sRGB when the frame has an embedded ICC profile that doesn't describe itself as sRGB (its `desc` tag), or EXIF colour space 2 (Adobe RGB). Formats it can't take directly go through BGRA first. Failure is logged and the image is shown unconverted.
    - It converts to sRGB, not to the display profile (noted as a TODO).
  - **Alpha:**
    - `image_t::has_alpha`, set in `decode` only if the pixel format supports transparency and some pixel isn't 255. Opaque images skip all of the following.
    - `create_texture` premultiplies while uploading, in 16 MB strips.
    - Tiles are built premultiplied, including the level 1-3 box filter.
    - `downscale_pixels` (overview) is alpha-weighted, with straight output.
    - `ps_texture` is `check * (1 - a) + pixel`.
    - `img` stays straight alpha for save/copy.
  - **CMake fix found on the way:** the source root came before the build dir in the include path, so a stale, .gitignored `shader_inc/` left by the old VS build was compiled in instead of the generated shaders. Shader edits had no effect in CMake builds until now. The build dir now comes first.
    - The shader sources hadn't changed since January 2024, older than the stale headers, so earlier results weren't affected.
- **Result** (`iv44.py`, new vs old build):
  - A P3 test profile (PNG and JPEG) is within 0 of LittleCMS on in-gamut patches and has gradient p99 ≤ 7. The old build was off by p99 50; unconverted pixels would be 73 off.
  - An sRGB-tagged PNG is untouched and isn't transformed.
  - CMYK JPEG with RSWOP is within 3 (the old build already got this right through WIC's converter).
  - Opaque-black / transparent-white 1 px stripes read 12.0 (want 12.0) at 0.43× (texture mips), 0.23× (overview), 0.48× (level-1 tiles) and 0.9× (level-0 tiles + GPU mips). The old build reads about 75.

### [x] IV-45 Misc dead / duplicate code
- `image_flip_*` / `image_rotate_*` stubs (`image.cpp`)
- `select_mode_t` (unused, value 2 duplicated)
- `SafeSet` (wouldn't compile if used)
- `get_x`/`get_y` (sign loss, unused)
- `center_rect_on_default_monitor` and `append_clipboard_to_buffer` duplicated in `util.cpp` and `app.cpp`
- `cache_mutex` (single-threaded, meaningless)
- `ID_ZOOM_ALL`/`ID_ZOOM_ORIGINAL` entries in the menu table
- `wcex.cbSize = sizeof(WNDCLASSEXA)`
- unused `file_loader` indirection thread once IV-03/IV-24 are done

- **Done:** all removed:
  - the image stubs, `select_mode_t`, `SafeSet`, `get_x`/`get_y`;
  - the `util.cpp` duplicates (the `app.cpp` versions are the live ones);
  - `cache_mutex` (`loaded_files` is UI-thread only);
  - the `ID_ZOOM_ALL`/`ID_ZOOM_ORIGINAL` table entries;
  - the file loader thread (`load_image` calls `start_file_loader` directly);
  - the unused `ps_copy_texture` shader.

  Also `cbSize = sizeof(WNDCLASSEXW)`.

### [x] IV-46 Unchecked results flagged by /analyze
- `file_types_handler.cpp` `check_registry_value`: `value_size` uninitialised before the size query (C6001; benign but initialise it).
- `scanner_function`: `CoInitialize` result ignored (C6031).
- **Verify:** `cmake -DIMAGEVIEW_CODE_ANALYSIS=ON` build is warning-free.

- **Done:** `value_size` is initialised and the buffer sized in wchars from the byte count.
  - `/analyze` also flagged four more, all fixed: `GetKeyboardState` and `GlobalLock` results in automation commands, `GetModuleHandle` null check, and `1 << l` overflow in `tiles.cpp`.
- **Result:** the `IMAGEVIEW_CODE_ANALYSIS=ON` build has 0 warnings.

---

## Automation hooks to add as fixes need them

These came up while writing the verify steps above. Also added along the way:
- `message_stats [reset]`: per-message counts for the main window.
- `ivctl launch --exe PATH`: for A/B runs against an older build.
- `threads`: thread count grouped by start module (IV-24).
- `idle` now includes `prefetch_queued`/`prefetch_running`; `state.input.cursor_display_count`; `state.current_file.source_width/height/downscaled_on_load`.
- Test delays (automation only): `IMAGEVIEW_TEST_SLOW_RECENT_SCAN`, `IMAGEVIEW_TEST_SLOW_PROBE`.

- ~~`simulate_device_lost` (IV-02)~~ done
- `clipboard` (list formats/sizes) and `set_clipboard_dib` (IV-05, IV-15): done outside the app with a ctypes script instead
- ~~`drop <path>` (IV-13)~~ done (`drop <path> | drop text:<string>`)
- ~~`focus` (IV-16)~~ done (`focus [settings]`, `focus_key <key> [shift] [ctrl]`)
- ~~a fault-injection flag for `create_texture` (IV-34)~~ done (`fail_next_texture`)
