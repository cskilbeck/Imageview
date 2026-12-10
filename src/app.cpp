//////////////////////////////////////////////////////////////////////
// ImageView

// Goals

// Minimize application size and system resource usage
// Minimalist, responsive UI
// Flexible user input settings
// Handle most common image file formats
// Run standalone with no installer
// Rotate/flip images
// Can be localized without too much hassle

// Limitations

// Windows only (Windows 7 and newer)
// Cannot edit or mark up images

// Implementation

// Native Win32 APIs
// C++ std library
// WIC for all image load/save operations
// UTF16 exclusively
// D3D11 for drawing
// DirectWrite for text output
// Registry to store settings

//////////////////////////////////////////////////////////////////////
// TO DO

// colorspace / SRGB / HDR
// file type association / handler thing ('open with' menu)
// shortcut/hotkey editor
// mutual exclude mouse buttons
// settings dialog : cache size not reet
// pause render()/update() when app loses focus
// make render() pixel correct for select rect etc
// fix the cache
// fix all the leaks
// proper error handling/reporting

// get these into another file:
//      d3d
//      d2d
//      cache
//      scanner

#include "pch.h"

LOG_CONTEXT("app");

//////////////////////////////////////////////////////////////////////

namespace imageview::app
{
    // the window handle
    HWND window{ null };

    // is it running as admin
    bool is_elevated{ false };

    // detected system memory size at startup
    uint64 system_memory_gb;

    // GetModuleHandle(null)
    HMODULE instance;
}

//////////////////////////////////////////////////////////////////////

namespace
{
    using namespace imageview;
    using namespace DirectX;

    using app::window;

#include "shader_inc/vs_rectangle.h"
#include "shader_inc/ps_texture.h"
#include "shader_inc/ps_solid.h"
#include "shader_inc/ps_stripe.h"

    //////////////////////////////////////////////////////////////////////
    // WM_USER messages for scanner thread

    enum scanner_thread_user_message_t : uint
    {
        WM_SCAN_FOLDER = WM_USER,    // please scan a folder (lparam -> path)
    };

    //////////////////////////////////////////////////////////////////////
    // types of WM_COPYDATA messages that can be sent

    enum class copydata_t : DWORD
    {
        commandline = 1
    };

    //////////////////////////////////////////////////////////////////////
    // selection admin

    // where on selection is mouse hovering
    enum selection_hover_t : uint
    {
        sel_hover_inside = 0,
        sel_hover_left = 1,
        sel_hover_right = 2,
        sel_hover_top = 4,
        sel_hover_bottom = 8,
        sel_hover_topleft = sel_hover_left | sel_hover_top,
        sel_hover_topright = sel_hover_right | sel_hover_top,
        sel_hover_bottomleft = sel_hover_left | sel_hover_bottom,
        sel_hover_bottomright = sel_hover_right | sel_hover_bottom,

        sel_hover_outside = 0x80000000
    };

    DEFINE_ENUM_FLAG_OPERATORS(selection_hover_t);

    enum class shift_snap_axis_t
    {
        none,    // snap mode might be active but no axis chosen yet
        x,
        y
    };

    enum class snap_mode_t
    {
        none,
        axis,
        square
    };

    //////////////////////////////////////////////////////////////////////
    // valid rotation angles are 0, 90, 180, 270

    matrix rotate_matrix[4] = {
        XMMatrixSet(+1, +0, 0, 0, +0, +1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1),
        XMMatrixSet(+0, -1, 0, 0, +1, +0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 1),
        XMMatrixSet(-1, +0, 0, 0, +0, -1, 0, 0, 0, 0, 1, 0, 1, 1, 0, 1),
        XMMatrixSet(+0, +1, 0, 0, -1, +0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1),
    };

    // flip [neither, x, y, x & y]

    matrix flip_matrix[4] = {
        XMMatrixSet(+1, 0, 0, 0, 0, +1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1),
        XMMatrixSet(-1, 0, 0, 0, 0, +1, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1),
        XMMatrixSet(+1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 1, 0, 1),
        XMMatrixSet(-1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 1, 1, 0, 1),
    };

    rotation_angle_t rotation = rotate_0;

    bool flip_horiz{ false };
    bool flip_vert{ false };

    //////////////////////////////////////////////////////////////////////
    // fonts are hard coded for now, embedded as resources

    // banner (filename, messages) is proportional, labels (coordinates, sizes) are monospaced
    wchar const *banner_font_family_name{ L"Noto Sans" };
    wchar const *label_font_family_name{ L"Roboto Mono" };

    // folder containing most recently loaded file (so we know if a folder scan is in the same folder as current file)
    std::wstring current_folder;

    // index in folder scan of currently viewed file
    int current_file_cursor{ -1 };

    //////////////////////////////////////////////////////////////////////
    // case-insensitive path comparator matching Windows ordinal filename semantics

    struct path_less
    {
        bool operator()(std::wstring const &a, std::wstring const &b) const noexcept
        {
            return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) ==
                   CSTR_LESS_THAN;
        }
    };

    //////////////////////////////////////////////////////////////////////
    // files which have been loaded

    std::map<std::wstring, image::image_file *, path_less> loaded_files;

    //////////////////////////////////////////////////////////////////////
    // files which have been requested to load

    std::map<std::wstring, image::image_file *, path_less> loading_files;

    // incremented when EXIF rotation setting changes so stale in-flight decodes are discarded
    uint64 load_generation{ 0 };

    //////////////////////////////////////////////////////////////////////

    // window class name, suffixed in automation mode so test instances and normal
    // instances never find each other (see main())
    std::wstring window_class{ L"ImageViewWindowClass_2DAE134A-7E46-4E75-9DFA-207695F48699" };

    // most recently scanned folder results
    std::unique_ptr<file::folder_scan_result> current_folder_scan;

    // how many files loaded so far in this run
    int files_loaded{ 0 };

    // the most recently requested file to show - when a file_load succeeds, if it's this one, show it
    image::image_file *requested_file{ null };

    // dummy image file for showing the clipboard
    image::image_file clipboard_image_file;

    // folder scanner thread id so we can PostMessage to it
    uint scanner_thread_id{ (uint)-1 };

    // file loading happens in this thread

    // set this to signal that the application is exiting
    // all threads should quit asap when this is set
    HANDLE quit_event{ null };

    // which image currently being displayed (which might be that dodgy clipboard one)
    image::image_file *current_file{ null };

    // file pinned while a modal Save dialog is open (prevents eviction/swap mid-save)
    image::image_file *pinned_save_file{ null };
    bool pinned_save_file_orphaned{ false };

    // wait on this before sending a message to the window which must arrive safely
    HANDLE window_created_event{ null };

    // admin for showing a message
    std::wstring current_message;
    uint64 message_timestamp_ms{ 0 };
    int message_fade_time{ 0 };

    vec2 small_label_size{ 0, 0 };
    float label_pad{ 2.0f };

    // hex text of current pixel being hovered over (if alt key held down)
    std::wstring rgb_pixel_text;

    // cache admin
    uint64 cache_in_use{ 0 };

    // cache space promised to prefetches which are still loading
    uint64 cache_reserved{ 0 };

    // prefetch size probe results for the current folder (0 = can't be loaded, don't retry)
    std::map<std::wstring, uint64, path_less> prefetch_sizes;

    // how many times WM_SHOWWINDOW (because startup hassle)
    int window_show_count{ 0 };

    // window size admin
    int window_width{ 1280 };
    int window_height{ 720 };
    int old_window_width{ 1280 };
    int old_window_height{ 720 };

    // if popup_menu_active, disable some mouse zoom stuff
    bool popup_menu_active{ false };

    // when we're calling SetWindowPos, suppress DPI change handling because it causes a weird problem
    // this isn't a great solution but it does get by. Nobody seems to know the right way to handle that
    bool ignore_dpi_for_a_moment{ false };

    // current dpi for the window, updated by WM_DPICHANGED
    float dpi{ 96.0f };

    // on exit, relaunch as admin
    bool relaunch_as_admin{ false };

    // some window admin
    bool s_in_sizemove = false;
    bool s_in_suspend = false;
    bool s_minimized = false;

    thread_pool_t thread_pool;

    //////////////////////////////////////////////////////////////////////
    // shader constants header is shared with the HLSL files

#pragma pack(push, 4)

    struct shader_const_t
    {

#include "shader_constants.h"

    } shader;

#pragma pack(pop)

    // all the com pointers

    ComPtr<ID3D11Device1> d3d_device;
    ComPtr<ID3D11DeviceContext1> d3d_context;

    ComPtr<IDXGISwapChain1> swap_chain;
    ComPtr<ID3D11RenderTargetView> rendertarget_view;

#if USE_DIRECTCOMPOSITION
    ComPtr<IDCompositionDevice> directcomposition_device;
    ComPtr<IDCompositionTarget> directcomposition_target;
    ComPtr<IDCompositionVisual> directcomposition_visual;
#endif

    ComPtr<ID3D11PixelShader> texture_shader;
    ComPtr<ID3D11PixelShader> solid_shader;
    ComPtr<ID3D11PixelShader> stripe_shader;


    ComPtr<ID3D11VertexShader> vertex_shader;

    ComPtr<ID3D11ShaderResourceView> image_texture_view;
    ComPtr<ID3D11Texture2D> image_texture;

    ComPtr<ID3D11SamplerState> sampler_state;
    ComPtr<ID3D11Buffer> constant_buffer;
    ComPtr<ID3D11RasterizerState> rasterizer_state;

    ComPtr<ID3D11BlendState> blend_state;

    ComPtr<IDWriteFactory5> dwrite_factory;
    ComPtr<ID2D1Factory> d2d_factory;
    ComPtr<ID2D1RenderTarget> d2d_render_target;

    ComPtr<ID2D1SolidColorBrush> text_fg_brush;
    ComPtr<ID2D1SolidColorBrush> text_outline_brush;
    ComPtr<ID2D1SolidColorBrush> text_bg_brush;

    ComPtr<IDWriteTextFormat> banner_format;
    ComPtr<IDWriteTextFormat> label_format;

    ComPtr<IDWriteFontCollection> font_collection;

    // see font_loader.h
    ResourceFontContext font_context;

    // mouse admin
    int mouse_grab{ 0 };

    // true while the cursor is hidden for zooming (so ShowCursor calls stay balanced)
    bool cursor_hidden{ false };
    POINT mouse_pos[btn_count] = {};
    POINT mouse_offset[btn_count] = {};
    POINT mouse_click[btn_count] = {};
    POINT cur_mouse_pos{};
    POINT shift_mouse_pos{};
    POINT ctrl_mouse_pos{};
    uint64 mouse_click_timestamp[btn_count];
    bool crosshairs_active{ false };

    // hold modifier key to snap selection square or fix on an axis
    shift_snap_axis_t snap_axis{ shift_snap_axis_t::none };
    snap_mode_t snap_mode{ snap_mode_t::none };
    float axis_snap_radius{ 8 };    // TODO (chs): make this a setting?

    bool selecting{ false };         // dragging new selection rectangle
    bool drag_selection{ false };    // dragging the existing selection rectangle
    bool grabbing_selection{ false };

    bool select_active{ false };          // a defined selection rectangle exists
    selection_hover_t selection_hover{ sel_hover_outside };    // where on the selection rectangle being hovered
    bool app_active{ true };
    vec2 drag_select_pos{ 0, 0 };         // where they originally grabbed the selection rectangle in texels
    vec2 selection_size{ 0, 0 };          // size of selection rectangle in texels

    // the fixed point of the selection rectangle
    vec2 select_anchor;

    // the floating point of the selection rectangle
    vec2 select_current;

    // sticky zoom mode on window resize
    bool has_been_zoomed_or_dragged{ false };
    zoom_mode_t last_zoom_mode{ zoom_mode_t::shrink_to_fit };

    // texture drawn in this rectangle which is in pixels
    rect_f current_rect;

    // texture rectangle target for animated zoom etc
    rect_f target_rect;

    // true texture dimensions (with no transform)
    int actual_texture_width{ 0 };
    int actual_texture_height{ 0 };

    // texture dimensions after transform (rotate 90 or 270)
    int texture_width{ 0 };
    int texture_height{ 0 };

    // full resolution tiles for images too big for one texture (drawn over the overview)
    tiles::tile_renderer big_tiles;
    std::vector<tiles::draw_item_t> tile_draw_list;

    // size of the current image's pixels (texture_width/height are these, swapped if rotated
    // 90/270, and the GPU texture may be smaller - see actual_texture_width/height)
    int image_width{ 0 };
    int image_height{ 0 };

    // zoom limits in pixels
    float min_zoom{ 8 };      // min size of entire image
    float max_zoom{ 192 };    // max size of 1 pixel

    // frame/wall timer for animation
    timer_t app_timer;

    // timer for flashing when copy
    timer_t copy_flash_timer;

    // is copy flash active
    bool copy_flashing;

    // when was the selection copied for animating flash
    double copy_timestamp{ 0 };

    HCURSOR current_mouse_cursor;

    // which frame rendering
    int frame_count{ 0 };

    // render on demand: any message to the main window sets this, drawing a frame clears it
    // (things which animate are covered by is_animating())
    bool redraw_requested{ true };

    // last Present() said the window can't be seen (minimized, covered, screen locked)
    bool present_occluded{ false };

    // the next frame follows an idle period, so don't use the elapsed time for animation
    bool timer_resync{ false };

    // window has been shown after startup (it's hidden until the first image arrives)
    bool initial_show_done{ false };

    // the graphics device was lost and couldn't be recreated yet, keep trying
    bool device_retry_pending{ false };
    uint64 device_retry_after_ms{ 0 };

    // full path of a file the user explicitly opened, added to Recent when it's shown (see load_image)
    std::wstring recent_pending;

#if IMAGEVIEW_AUTOMATION
    // automation: make the next Present() report DXGI_ERROR_DEVICE_REMOVED
    bool simulate_device_lost{ false };

    // automation: fail this many subsequent create_device() calls (exercises retry loop)
    int simulate_device_fail_count{ 0 };

    // automation: make the next show_image fail as if create_texture had
    bool fail_next_texture{ false };

    // automation: count of each message received by WndProc (see 'message_stats')
    std::map<UINT, uint64> message_counts;
#endif

    // 10 recent files
    std::vector<std::wstring> recent_files_list;

    //////////////////////////////////////////////////////////////////////
    // cursors for hovering over rectangle interior/corners/edges
    // see selection_hover_t

    struct cursor_def
    {
        enum class src
        {
            system,
            user
        };

        src source;
        short id;

        cursor_def(src s, wchar const *i) : source(s), id((short)((intptr_t)i & 0xffff))
        {
        }

        cursor_def(src s, short i) : source(s), id(i)
        {
        }

        HCURSOR get_hcursor() const
        {
            HMODULE h = null;
            if(source == src::user) {
                h = app::instance;
            }
            return LoadCursor(h, MAKEINTRESOURCEW(id));
        }
    };

    cursor_def sel_hover_cursors[16] = {
        { cursor_def::src::user, IDC_CURSOR_HAND },    //  0 - inside
        { cursor_def::src::system, IDC_SIZEWE },       //  1 - left
        { cursor_def::src::system, IDC_SIZEWE },       //  2 - right
        { cursor_def::src::system, IDC_ARROW },        //  3 - xx left and right shouldn't be possible
        { cursor_def::src::system, IDC_SIZENS },       //  4 - top
        { cursor_def::src::system, IDC_SIZENWSE },     //  5 - left and top
        { cursor_def::src::system, IDC_SIZENESW },     //  6 - right and top
        { cursor_def::src::system, IDC_ARROW },        //  7 - xx top left and right
        { cursor_def::src::system, IDC_SIZENS },       //  8 - bottom
        { cursor_def::src::system, IDC_SIZENESW },     //  9 - bottom left
        { cursor_def::src::system, IDC_SIZENWSE },     // 10 - bottom right
        { cursor_def::src::system, IDC_ARROW },        // 11 - xx bottom left and right
        { cursor_def::src::system, IDC_ARROW },        // 12 - xx bottom and top
        { cursor_def::src::system, IDC_ARROW },        // 13 - xx bottom top and left
        { cursor_def::src::system, IDC_ARROW },        // 14 - xx bottom top and right
        { cursor_def::src::system, IDC_ARROW }         // 15 - xx bottom top left and right
    };

    HRESULT show_image(image::image_file *f);
    HRESULT open_clipboard(HWND owner);
    void clear_selection();
    void on_exif_prompt();
    void on_prefetch_size(image::image_file *f);
    std::wstring load_error_message(std::wstring const &filename, HRESULT hr);
    HRESULT update_file_index(image::image_file *f);

    //////////////////////////////////////////////////////////////////////
    // set the banner message and how long before it fades out

    double message_elapsed_seconds()
    {
        return static_cast<double>(GetTickCount64() - message_timestamp_ms) / 1000.0;
    }

    void set_message(std::wstring const &message, int fade_time)
    {
        current_message = message;
        message_timestamp_ms = GetTickCount64();
        message_fade_time = fade_time;
        redraw_requested = true;
    }

    //////////////////////////////////////////////////////////////////////
    // message box for catastrophic errors

    void error_message_box(std::wstring const &msg, HRESULT hr)
    {
        std::wstring err = windows_error_message(hr);
        message_box(null, std::format(L"{}\r\n{}", msg, err), MB_ICONEXCLAMATION);
    }

    //////////////////////////////////////////////////////////////////////
    // make an image the current one

    HRESULT display_image(image::image_file *f)
    {
        if(f == null) {
            return E_INVALIDARG;
        }
        select_active = false;

        HRESULT load_hr = f->hresult;

        // failed loads are normally reported by on_file_load_complete and never get here (a bad
        // file on the command line leaves the window open with the error in the banner)
        if(FAILED(load_hr)) {
            std::wstring err_str = windows_error_message(load_hr);
            std::wstring name;
            CHK_HR(file::get_filename(f->filename, name));
            set_message(std::format(L"{} {} - {}", localize(IDS_CANT_LOAD_FILE), name, err_str), 3);
            return load_hr;
        }
        files_loaded += 1;
        f->view_count += 1;
        return show_image(f);
    }

    //////////////////////////////////////////////////////////////////////
    // get size of file + decoded image for cache

    HRESULT get_image_file_size(std::wstring const &filename, uint64 *size)
    {
        if(size == null || filename.empty()) {
            return E_INVALIDARG;
        }

        uint64 file_size;

        // test hook: simulate slow storage (network share, cloud) - see automation.h
        automation::test_delay(L"IMAGEVIEW_TEST_SLOW_PROBE");

        CHK_HR(file::get_size(filename, file_size));

        uint32 w, h;
        uint64 image_size;

        CHK_HR(image::get_size(filename, w, h, image_size));

        *size = (size_t)image_size + file_size;

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // wait until the main window exists (returns false if quitting first)

    bool wait_window_or_quit()
    {
        HANDLE handles[2] = { window_created_event, quit_event };
        return WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0;
    }

    //////////////////////////////////////////////////////////////////////
    // kick off a file loader thread

    // requested loads get their own thread right away, prefetches (background) are queued so
    // only a few run at once and they don't compete with the one the user is waiting for

    void start_file_loader(image::image_file *loader, bool background)
    {
        auto load = [](image::image_file *fl) {
            LOG_CONTEXT("file_loader");

            // load the file synchronously to this thread
            fl->hresult = file::load(fl->filename, fl->bytes, quit_event);

            if(SUCCEEDED(fl->hresult)) {

                // Need to call this in any thread which uses Windows Imaging Component
                HRESULT com_hr = CoInitializeEx(null, COINIT_APARTMENTTHREADED);

                // decode the image
                fl->hresult = image::decode(fl);

                if(SUCCEEDED(com_hr)) {
                    CoUninitialize();
                }
            }

            // let the window know, either way, that the file load attempt is complete, failed or
            // otherwise (unless the app is already exiting)
            if(wait_window_or_quit()) {
                PostMessageW(window, app::WM_FILE_LOAD_COMPLETE, 0, reinterpret_cast<LPARAM>(fl));
            }
        };

        if(background) {
            thread_pool.queue_work(loader, [=]() { load(loader); });
        } else {
            thread_pool.create_thread(load, loader);
        }
    }

    //////////////////////////////////////////////////////////////////////
    // remove furthest items from cache until cache_in_use + required_bytes <= cache_size

    void trim_cache(uint64 required_bytes = 0)
    {
        size_t cache_size = settings.cache_size_mb * 1048576llu;

        while((cache_in_use + required_bytes) > cache_size) {

            image::image_file *loser = null;
            uint loser_diff = 0;
            for(auto const &fl : loaded_files) {
                if(fl.second == current_file || fl.second == pinned_save_file) {
                    continue;
                }
                uint diff = (fl.second->index == -1)
                                ? UINT_MAX
                                : static_cast<uint>(std::abs(fl.second->index - current_file_cursor));
                if(loser == null || diff > loser_diff) {
                    loser_diff = diff;
                    loser = fl.second;
                }
            }

            if(loser != null) {

                cache_in_use -= loser->total_size();
                LOG_DEBUG(L"Removing {} ({}) from cache (now {} MB in use)",
                          loser->filename,
                          loser->index,
                          cache_in_use / 1048576);

                loaded_files.erase(loser->filename);
                delete loser;
            } else {
                break;
            }
        }
    }

    //////////////////////////////////////////////////////////////////////
    // warm the cache by loading N files either side of the current one

    //////////////////////////////////////////////////////////////////////
    // make room for a prefetch of `size` bytes if possible

    bool prefetch_fits(uint64 size)
    {
        uint64 cache_size = settings.cache_size_mb * 1048576llu;
        trim_cache(cache_reserved + size);
        return (cache_in_use + cache_reserved + size) <= cache_size;
    }

    //////////////////////////////////////////////////////////////////////
    // prefetch step 1 (worker thread): read the headers to find out how big it will be
    // (this used to be done on the UI thread)

    void start_size_probe(image::image_file *loader)
    {
        thread_pool.queue_work(loader, [fl = loader]() {
            LOG_CONTEXT("prefetch");

            HRESULT com_hr = CoInitializeEx(null, COINIT_APARTMENTTHREADED);

            uint64 size = 0;
            if(FAILED(get_image_file_size(fl->filename, &size))) {
                size = 0;
            }
            fl->estimated_size = size;

            if(SUCCEEDED(com_hr)) {
                CoUninitialize();
            }

            if(wait_window_or_quit()) {
                PostMessageW(window, app::WM_PREFETCH_SIZE, 0, reinterpret_cast<LPARAM>(fl));
            }
        });
    }

    //////////////////////////////////////////////////////////////////////
    // prefetch step 2 (UI thread): the size is known, load it if it fits in the cache
    // (or if it's been requested in the meantime)

    void on_prefetch_size(image::image_file *f)
    {
        if(f->load_generation != load_generation) {
            auto it = loading_files.find(f->filename);
            if(it != loading_files.end() && it->second == f) {
                loading_files.erase(it);
            }
            if(requested_file == f) {
                requested_file = null;
            }
            delete f;
            return;
        }

        prefetch_sizes[f->filename] = f->estimated_size;

        bool const wanted = f == requested_file;

        // must still be in the current folder (unless it's been asked for)
        bool const in_folder = SUCCEEDED(update_file_index(f));

        if(wanted || (in_folder && f->estimated_size != 0 && prefetch_fits(f->estimated_size))) {

            if(!wanted) {
                f->reserved_size = f->estimated_size;
                cache_reserved += f->reserved_size;
                LOG_DEBUG(L"Caching {} ({} bytes)", f->filename, f->estimated_size);
            }
            start_file_loader(f, !wanted);
            return;
        }

        loading_files.erase(f->filename);
        delete f;
    }

    //////////////////////////////////////////////////////////////////////
    // prefetch files around the current one

    HRESULT warm_cache()
    {
        // if it's a normal file in the current folder
        if(current_folder_scan != null && current_file != null && !current_file->is_clipboard &&
           current_file->index != -1) {

            int const num_images_to_cache = 12;

            for(int i = 0; i < num_images_to_cache; ++i) {

                int y = current_file->index - (i + 2) / 2 * ((i & 1) * 2 - 1);

                if(y < 0 || y >= (int)current_folder_scan->files.size()) {
                    continue;
                }

                file::info const &info = current_folder_scan->files[y];

                // don't download cloud files (OneDrive etc) just to prefetch them
                if((info.attributes & (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0) {
                    continue;
                }

                std::wstring this_file = file::join_path(current_folder_scan->path, info.name);

                if(loading_files.contains(this_file) || loaded_files.contains(this_file)) {
                    continue;
                }

                // size already known? then decide now, else probe it on a worker thread
                auto known = prefetch_sizes.find(this_file);
                if(known != prefetch_sizes.end() && (known->second == 0 || !prefetch_fits(known->second))) {
                    continue;
                }

                image::image_file *cache_file = new image::image_file();
                cache_file->filename = this_file;
                cache_file->is_cache_load = true;
                cache_file->rotation_option = settings.image_rotation_option;
                cache_file->load_generation = load_generation;
                loading_files[this_file] = cache_file;

                if(known != prefetch_sizes.end()) {
                    cache_file->estimated_size = known->second;
                    cache_file->reserved_size = known->second;
                    cache_reserved += known->second;
                    LOG_DEBUG(L"Caching {} ({} bytes)", this_file, known->second);
                    start_file_loader(cache_file, true);
                } else {
                    start_size_probe(cache_file);
                }
            }
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // load an image file or get it from the cache (or notice that it's
    // already being loaded and just let it arrive later)

    // explicit: the user asked for this file (command line, open dialog, recent menu, paste/drop)
    // rather than arrowing to it, so it goes into Recent when it's shown

    HRESULT load_image(std::wstring const &filename, bool explicit_open = false)
    {
        if(filename.empty()) {
            return E_INVALIDARG;
        }

        // get somewhat canonical filepath and parts thereof

        std::wstring folder;
        std::wstring name;
        std::wstring fullpath;

        CHK_HR(file::get_full_path(filename, fullpath));
        CHK_HR(file::get_filename(fullpath, name));
        CHK_HR(file::get_path(fullpath, folder));

        // the most recent request wins: arrowing away before it shows means it isn't wanted
        recent_pending = explicit_open ? fullpath : std::wstring{};

        // if it's coming from a new folder, kick off a folder scan first

        bool is_new_folder;
        CHK_HR(file::paths_are_different(current_folder, folder, is_new_folder));

        if(is_new_folder) {

            // tell the scanner thread to scan this new folder
            // when it's done it will notify main thread with a windows message

            current_folder = folder;
            current_folder_scan.reset();
            current_file_cursor = -1;
            prefetch_sizes.clear();

            for(auto &fl : loaded_files) {
                fl.second->index = -1;
            }
            for(auto &fl : loading_files) {
                fl.second->index = -1;
            }

            // sigh, manually marshall the filename for the message, the receiver is responsible for
            // freeing it
            wchar *fullpath_buffer = new wchar[fullpath.size() + 1];
            memcpy(fullpath_buffer, fullpath.c_str(), (fullpath.size() + 1) * sizeof(wchar));

            if(!PostThreadMessageW(scanner_thread_id, WM_SCAN_FOLDER, 0, reinterpret_cast<LPARAM>(fullpath_buffer))) {
                delete[] fullpath_buffer;
            }
        }

        // if it's in the cache already (and not stale from being overwritten), just show it

        auto found = loaded_files.find(fullpath);
        if(found != loaded_files.end() && !found->second->stale) {
            LOG_DEBUG(L"Already got {}", name);
            requested_file = null;
            update_file_index(found->second);
            current_file_cursor = found->second->index;
            CHK_HR(display_image(found->second));
            CHK_HR(warm_cache());
            return S_OK;
        }

        // TODO (chs): fix this lame
        if(settings.show_filename != show_filename_never) {
            set_message(std::format(L"{}{}", fullpath, localize(IDS_IS_LOADING)), 5);
        }

        // if it's currently being loaded with the current generation, mark it for viewing when it arrives

        found = loading_files.find(fullpath);
        if(found != loading_files.end() && found->second->load_generation == load_generation) {
            LOG_DEBUG(L"In progress {}", name);
            requested_file = found->second;
            // if it's a prefetch (size probe or load) still waiting in the queue, take it out
            // and load it right now (no need to check the size, it's wanted regardless)
            if(thread_pool.remove_work(found->second)) {
                LOG_DEBUG(L"Loading queued prefetch {} now", name);
                start_file_loader(found->second, false);
            }
            return S_OK;
        }

        // if it's not a cache_load, remove things from the cache until there's room for it
        // remove files what are furthest away from it by index

        // file_loader object is later transferred from loading_files to loaded_files

        LOG_INFO(L"Loading {}", name);

        image::image_file *fl = new image::image_file();
        fl->filename = fullpath;
        fl->rotation_option = settings.image_rotation_option;
        fl->load_generation = load_generation;
        loading_files[fullpath] = fl;

        // when this file arrives, please display it

        requested_file = fl;

        start_file_loader(fl, false);

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    bool looks_like_path(std::wstring const &s)
    {
        if(s.empty() || s.size() > 1024) {
            return false;
        }
        if(s.find_first_of(L"\r\n\t<>\"|?*") != std::wstring::npos) {
            return false;
        }
        if(s.find_first_of(L"\\/") != std::wstring::npos) {
            return true;
        }
        if(s.size() >= 2 && iswalpha(s[0]) && s[1] == L':') {
            return true;
        }
        std::wstring ext;
        if(SUCCEEDED(file::get_extension(s, ext)) && ext.size() >= 2 && ext.size() <= 10) {
            bool alnum_ext = true;
            for(size_t i = 1; i < ext.size(); ++i) {
                if(!iswalnum(ext[i])) {
                    alnum_ext = false;
                    break;
                }
            }
            if(alnum_ext) {
                return true;
            }
        }
        return false;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT load_image_file(std::wstring const &filepath)
    {
        if(filepath.empty()) {
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        if(!file::exists(filepath)) {
            if(looks_like_path(filepath)) {
                set_message(std::format(L"{} {}", localize(IDS_CANT_LOAD_FILE), filepath), 2);
            }
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        return load_image(filepath, true);
    }

    //////////////////////////////////////////////////////////////////////
    // DragDrop admin

    struct FileDropper : public CDragDropHelper
    {
        //////////////////////////////////////////////////////////////////////
        // user dropped something on the window, try to load it as a file

        HRESULT on_drop_shell_item(IShellItemArray *psia, DWORD grfKeyState) override
        {
            UNREFERENCED_PARAMETER(grfKeyState);
            ComPtr<IShellItem> shell_item;
            CHK_HR(psia->GetItemAt(0, &shell_item));
            PWSTR path{};
            CHK_HR(shell_item->GetDisplayName(SIGDN_FILESYSPATH, &path));
            DEFER(CoTaskMemFree(path));
            return load_image_file(path);
        }

        //////////////////////////////////////////////////////////////////////
        // dropped a thing that can be interpreted as text, try to load it as a file

        HRESULT on_drop_string(wchar const *str) override
        {
            return load_image_file(strip_quotes(str));
        }
    } file_dropper;

    //////////////////////////////////////////////////////////////////////
    // D3D Debug admin

#if defined(_DEBUG)

    ComPtr<ID3D11Debug> d3d_debug;

    void set_d3d_debug_name(ID3D11DeviceChild *resource, char const *name)
    {
        resource->SetPrivateData(WKPDID_D3DDebugObjectName, (UINT)strlen(name), name);
    }

    template <typename T> void set_d3d_debug_name(ComPtr<T> &resource, char const *name)
    {
        set_d3d_debug_name(resource.Get(), name);
    }

#define D3D_SET_NAME(x) set_d3d_debug_name(x, #x)

#else

#define D3D_SET_NAME(...) \
    do {                  \
    } while(false)

#endif

    //////////////////////////////////////////////////////////////////////

    void clear_message()
    {
        current_message.clear();
    }

    //////////////////////////////////////////////////////////////////////
    // SetWindowText with ** admin ** prepender and current filename

    //////////////////////////////////////////////////////////////////////
    // percentage of the image's real size it was loaded at (100 unless it was too big to keep in memory)

    int display_scale_percent()
    {
        if(current_file == null || !current_file->downscaled_on_load) {
            return 100;
        }
        uint source_w = current_file->source_width != 0 ? current_file->source_width : current_file->img.width;
        if(source_w == 0) {
            return 100;
        }
        return std::clamp(static_cast<int>((uint64)current_file->img.width * 100 / source_w), 1, 100);
    }

    //////////////////////////////////////////////////////////////////////
    // " 1920x1080" (as rotated) or " 90000x60000 (shown at 50%)"

    std::wstring dims_text()
    {
        if(current_file == null) {
            return {};
        }
        uint w = current_file->source_width != 0 ? current_file->source_width : current_file->img.width;
        uint h = current_file->source_height != 0 ? current_file->source_height : current_file->img.height;
        if(rotation == rotate_90 || rotation == rotate_270) {
            std::swap(w, h);
        }
        // TODO (chs): localize 'x', 'shown at'
        std::wstring text = std::format(L"{}x{}", w, h);
        int percent = display_scale_percent();
        if(percent < 100) {
            text += std::format(L" (shown at {}%)", percent);
        }
        return text;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT setup_window_text()
    {
        std::wstring name(localize(IDS_AppName));
        std::wstring details;
        std::wstring admin;

        if(app::is_elevated) {

            admin = localize(IDS_ADMIN);
        }

        if(current_file != null) {

            name = current_file->filename;

            if(!settings.show_full_filename_in_titlebar) {

                CHK_HR(file::get_filename(name, name));
            }
            details = L" " + dims_text();
        }
        SetWindowTextW(window, std::format(L"{}{}{}", admin, name, details).c_str());
        return S_OK;
    }

    void reset_zoom(zoom_mode_t mode);

    void update_filename_message()
    {
        if(current_file == null) {
            return;
        }
        int fade_time;
        switch(settings.show_filename) {
        case show_filename_always:
            fade_time = 0;
            break;
        case show_filename_briefly:
            fade_time = 5;
            break;
        default:
        case show_filename_never:
            fade_time = -1;
            break;
        }

        if(fade_time >= 0) {
            std::wstring msg{ std::format(L"{} {}", current_file->filename, dims_text()) };
            set_message(msg, fade_time);
        } else {
            clear_message();
        }
    }

    //////////////////////////////////////////////////////////////////////
    // new settings have arrived, update stuff which isn't automatically
    // picked up by the renderer

    void on_new_settings(settings_t const &old_settings)
    {
        setup_window_text();

        if(settings.zoom_mode != old_settings.zoom_mode) {
            reset_zoom(settings.zoom_mode);
        }

        if(settings.show_filename != old_settings.show_filename) {
            update_filename_message();
        }

        if(settings.cache_size_mb != old_settings.cache_size_mb) {
            {
                trim_cache(0);
            }
            warm_cache();
        }

        if(settings.image_rotation_option != old_settings.image_rotation_option) {
            load_generation += 1;
            std::wstring reload_filename;
            if(current_file != null && !current_file->is_clipboard) {
                reload_filename = current_file->filename;
                current_file = null;
                image_texture.Reset();
                image_texture_view.Reset();
                image_width = image_height = 0;
                texture_width = texture_height = 0;
                actual_texture_width = actual_texture_height = 0;
                clear_selection();
            }
            big_tiles.clear();
            requested_file = null;
            {
                for(auto &fl : loaded_files) {
                    if(fl.second == pinned_save_file) {
                        pinned_save_file_orphaned = true;
                    } else {
                        delete fl.second;
                    }
                }
                loaded_files.clear();
                cache_in_use = 0;
            }
            if(!reload_filename.empty()) {
                load_image(reload_filename);
            }
        }
    }

    //////////////////////////////////////////////////////////////////////

    RECT center_rect_on_default_monitor(RECT const &r)
    {
        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        int ww = rect_width(r);
        int wh = rect_height(r);
        RECT rc;
        rc.left = (sw - ww) / 2;
        rc.top = (sh - wh) / 2;
        rc.right = rc.left + ww;
        rc.bottom = rc.top + wh;
        return rc;
    }

    //////////////////////////////////////////////////////////////////////
    // append helps because then we can prepend a BITMAPFILEHEADER
    // when we're loading the clipboard and pretend it's a file

    HRESULT append_clipboard_to_buffer(std::vector<byte> &buffer, UINT format)
    {
        auto last_error_hr = []() -> HRESULT {
            DWORD err = GetLastError();
            return err != 0 ? HRESULT_FROM_WIN32(err) : E_FAIL;
        };

        CHK_HR(open_clipboard(window));

        DEFER(CloseClipboard());

        HANDLE c = GetClipboardData(format);
        if(c == null) {
            return last_error_hr();
        }

        void *data = GlobalLock(c);
        if(data == null) {
            return last_error_hr();
        }
        DEFER(GlobalUnlock(c));

        size_t size = GlobalSize(c);
        if(size == 0) {
            return last_error_hr();
        }

        size_t existing = buffer.size();
        CHK_HR(resize_buffer(buffer, size + existing));
        memcpy(buffer.data() + existing, data, size);

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // scale a number by the current dpi

    template <typename T> T dpi_scale(T x)
    {
        return (T)((x * dpi) / 96.0f);
    }

    //////////////////////////////////////////////////////////////////////
    // and vice versa

    template <typename T> T dpi_unscale(T x)
    {
        return (T)((x * 96.0f) / dpi);
    }

    //////////////////////////////////////////////////////////////////////

    matrix get_texture_transform()
    {
        matrix m = rotate_matrix[static_cast<uint>(rotation)];

        if(flip_horiz || flip_vert) {

            bool xflip = flip_horiz;
            bool yflip = flip_vert;

            if(rotation == rotate_90 || rotation == rotate_270) {

                std::swap(xflip, yflip);
            }

            uint flipper = (xflip ? 1 : 0) + (yflip ? 2 : 0);

            m = XMMatrixMultiply(flip_matrix[flipper], m);
        }
        return m;
    }

    //////////////////////////////////////////////////////////////////////
    // draw a rectangle at screen pixel coordinates

    HRESULT draw_rectangle(rect_f const &rc, D3D11_VIEWPORT const &vp)
    {
        // get viewport coordinates from pixel coordinates

        float x = rc.x;
        float y = rc.y;
        float w = rc.w;
        float h = rc.h;

        float left = x * 2.0f / vp.Width - 1.0f;
        float top = y * -2.0f / vp.Height + 1.0f;

        float width = w * 2.0f / vp.Width;
        float height = h * -2.0f / vp.Height;

        // if rotated 90 or 270, swap some stuff around

        shader.rect = { left, top, width, height };

        // update shader constants

        D3D11_MAPPED_SUBRESOURCE mapped_subresource;

        CHK_HR(d3d_context->Map(constant_buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped_subresource));

        memcpy(mapped_subresource.pData, &shader, sizeof(shader_const_t));

        d3d_context->Unmap(constant_buffer.Get(), 0);

        // draw a quad

        d3d_context->Draw(4, 0);

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    //
    // the mapping from displayed image pixels (flipped/rotated) to the stored pixels, worked
    // out from the matrix the shader uses so it always matches what's on screen

    image::pixel_mapping display_mapping()
    {
        image::image_t const &img = current_file->img;

        uint dw = img.width;
        uint dh = img.height;
        if(rotation == rotate_90 || rotation == rotate_270) {
            std::swap(dw, dh);
        }

        XMFLOAT4X4 m;
        XMStoreFloat4x4(&m, get_texture_transform());

        // display pixel centre -> display uv -> image uv (row vector * matrix) -> image pixel
        auto source = [&](double x, double y, int64 &sx, int64 &sy) {
            double cx = (x + 0.5) / dw;
            double cy = (y + 0.5) / dh;
            double u = cx * m._11 + cy * m._21 + m._41;
            double v = cx * m._12 + cy * m._22 + m._42;
            sx = static_cast<int64>(floor(u * img.width));
            sy = static_cast<int64>(floor(v * img.height));
        };

        int64 ox, oy, ax, ay, bx, by;
        source(0, 0, ox, oy);
        source(1, 0, ax, ay);
        source(0, 1, bx, by);

        image::pixel_mapping pm;
        pm.x0 = ox;
        pm.y0 = oy;
        pm.xx = static_cast<int>(ax - ox);
        pm.yx = static_cast<int>(ay - oy);
        pm.xy = static_cast<int>(bx - ox);
        pm.yy = static_cast<int>(by - oy);
        pm.width = dw;
        pm.height = dh;
        return pm;
    }

    //////////////////////////////////////////////////////////////////////
    // the mapping for the selection (or the whole image if nothing's selected) as displayed

    HRESULT selection_mapping(image::pixel_mapping &out)
    {
        if(current_file == null || !current_file->is_decoded()) {
            return E_NOT_VALID_STATE;
        }

        image::pixel_mapping m = display_mapping();

        int64 x0 = 0;
        int64 y0 = 0;
        int64 x1 = static_cast<int64>(m.width) - 1;
        int64 y1 = static_cast<int64>(m.height) - 1;

        if(select_active) {
            vec2 tl = vec2::floor(vec2::min(select_anchor, select_current));
            vec2 br = vec2::floor(vec2::max(select_anchor, select_current));
            x0 = std::max(x0, static_cast<int64>(tl.x));
            y0 = std::max(y0, static_cast<int64>(tl.y));
            x1 = std::min(x1, static_cast<int64>(br.x));
            y1 = std::min(y1, static_cast<int64>(br.y));
        }

        if(x1 < x0 || y1 < y0) {
            return E_BOUNDS;
        }

        out = m.sub_rect(static_cast<uint>(x0),
                         static_cast<uint>(y0),
                         static_cast<uint>(x1 - x0 + 1),
                         static_cast<uint>(y1 - y0 + 1));

        if(!image::mapping_in_bounds(out, current_file->img.width, current_file->img.height)) {
            LOG_ERROR(L"Selection mapping out of bounds");
            return E_UNEXPECTED;
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // copy the current selection into clipboard as a DIBV5

    //////////////////////////////////////////////////////////////////////
    // the clipboard PNG is slow to encode for big images, so it's encoded in the
    // background and supplied with delayed rendering (WM_RENDERFORMAT)
    // so it can only ever end up on the clipboard alongside the DIBs it was copied with

    struct clipboard_png_t
    {
        HANDLE done_event{ CreateEventW(null, TRUE, FALSE, null) };
        HGLOBAL data{ null };    // owned by us until it's handed to the clipboard
        HRESULT hr{ E_PENDING };

        clipboard_png_t() = default;
        clipboard_png_t(clipboard_png_t const &) = delete;
        clipboard_png_t &operator=(clipboard_png_t const &) = delete;

        ~clipboard_png_t()
        {
            if(data != null) {
                GlobalFree(data);
            }
            if(done_event != null) {
                CloseHandle(done_event);
            }
        }
    };

    // the PNG we've promised to the clipboard, null if we don't own the clipboard
    std::shared_ptr<clipboard_png_t> clipboard_png;

    //////////////////////////////////////////////////////////////////////

    UINT png_clipboard_format()
    {
        static UINT const cf_png = RegisterClipboardFormatW(L"PNG");
        return cf_png;
    }

    //////////////////////////////////////////////////////////////////////
    // the clipboard is shared, another app (e.g. a clipboard manager) may have it open briefly

    HRESULT open_clipboard(HWND owner)
    {
        // other clipboard listeners (e.g. clipboard history) can hold it open for a few seconds
        // after a big copy while they read every format, so keep trying for a while. Whoever
        // has it open may be waiting for us to render the delayed PNG: WM_RENDERFORMAT is sent,
        // so it's only delivered while this thread is in a message function - let sent
        // messages through
        ULONGLONG const deadline = GetTickCount64() + 5000;
        DWORD err = 0;
        for(int retry = 0; GetTickCount64() < deadline; ++retry) {
            if(OpenClipboard(owner)) {
                if(retry != 0) {
                    LOG_DEBUG(L"Opened the clipboard after {} retries", retry);
                }
                return S_OK;
            }
            err = GetLastError();
            MsgWaitForMultipleObjects(0, null, FALSE, retry < 10 ? 5 : 20, QS_SENDMESSAGE);
            MSG msg;
            PeekMessageW(&msg, null, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }

        // who's hogging it?
        HWND holder = GetOpenClipboardWindow();
        DWORD pid = 0;
        if(holder != null) {
            GetWindowThreadProcessId(holder, &pid);
        }
        std::wstring holder_name;
        if(HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid); proc != null) {
            wchar name[MAX_PATH]{};
            DWORD len = MAX_PATH;
            if(QueryFullProcessImageNameW(proc, 0, name, &len)) {
                holder_name = name;
            }
            CloseHandle(proc);
        }
        LOG_ERROR(L"Can't open the clipboard, it's open in window {} (process {} {})",
                  reinterpret_cast<uintptr_t>(holder),
                  pid,
                  holder_name);
        return err != 0 ? HRESULT_FROM_WIN32(err) : HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
    }

    //////////////////////////////////////////////////////////////////////
    // WM_RENDERFORMAT: someone wants the PNG, wait for the encoder if necessary

    void render_clipboard_png()
    {
        if(clipboard_png == null) {
            return;
        }
        auto job = clipboard_png;

        if(WaitForSingleObject(job->done_event, 30000) != WAIT_OBJECT_0) {
            LOG_ERROR(L"Timed out encoding PNG for clipboard");
            return;
        }
        if(FAILED(job->hr) || job->data == null) {
            LOG_ERROR(L"Can't encode PNG for clipboard: {}", windows_error_message(job->hr));
            return;
        }
        if(SetClipboardData(png_clipboard_format(), job->data) != null) {
            job->data = null;    // the clipboard owns it now
            if(clipboard_png == job) {
                clipboard_png.reset();
            }
        } else {
            LOG_ERROR(L"SetClipboardData(PNG) failed: {}", windows_error_message(GetLastError()));
        }
    }

    //////////////////////////////////////////////////////////////////////
    // frees an HGLOBAL unless ownership was given away

    struct hglobal_t
    {
        HGLOBAL h{ null };

        explicit hglobal_t(SIZE_T size, UINT flags = GMEM_MOVEABLE) : h(GlobalAlloc(flags, size))
        {
        }

        hglobal_t(hglobal_t const &) = delete;
        hglobal_t &operator=(hglobal_t const &) = delete;

        ~hglobal_t()
        {
            if(h != null) {
                GlobalFree(h);
            }
        }

        HGLOBAL release()
        {
            HGLOBAL r = h;
            h = null;
            return r;
        }
    };

    //////////////////////////////////////////////////////////////////////

    HRESULT copy_selection()
    {
        image::pixel_mapping m;
        CHK_HR(selection_mapping(m));

        if(m.width == 0 || m.height == 0 || m.width > static_cast<uint>(INT_MAX / 4) ||
           m.height > static_cast<uint>(INT_MAX)) {
            set_message(std::format(L"{}x{} is too big to copy to the clipboard", m.width, m.height), 3);
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        }

        int w = static_cast<int>(m.width);
        int h = static_cast<int>(m.height);

        size_t pixel_size = 4llu;
        uint64 pixel_buffer_size = static_cast<uint64>(pixel_size) * m.width * m.height;

        uint64 stride = ((static_cast<uint64>(m.width) * 3) + 3) & ~3llu;
        uint64 dib_img_size64 = stride * m.height;

        // DIB sizes are 32 bit
        if(pixel_buffer_size + sizeof(BITMAPV5HEADER) > UINT32_MAX ||
           dib_img_size64 + sizeof(BITMAPINFOHEADER) > UINT32_MAX) {
            // TODO (chs): localize
            set_message(std::format(L"{}x{} is too big to copy to the clipboard", w, h), 3);
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        }

        // DIBV5 + a copy for the PNG encoder + DIB
        CHK_HR(check_can_allocate(pixel_buffer_size * 2 + dib_img_size64));

        // create CF_DIBV5 clipformat

        size_t dibv5_buffer_size = sizeof(BITMAPV5HEADER) + pixel_buffer_size;
        hglobal_t dibv5_data(dibv5_buffer_size);
        if(dibv5_data.h == null) {
            return E_OUTOFMEMORY;
        }
        byte *dibv5_buffer = reinterpret_cast<byte *>(GlobalLock(dibv5_data.h));
        if(dibv5_buffer == null) {
            return HRESULT_FROM_WIN32(GetLastError());
        }

        BITMAPV5HEADER *bmiv5 = reinterpret_cast<BITMAPV5HEADER *>(dibv5_buffer);
        mem_clear(bmiv5);
        bmiv5->bV5Size = sizeof(BITMAPV5HEADER);
        bmiv5->bV5Width = w;
        bmiv5->bV5Height = -h;
        bmiv5->bV5Planes = 1;
        bmiv5->bV5BitCount = 32;
        bmiv5->bV5Compression = BI_RGB;
        bmiv5->bV5SizeImage = static_cast<DWORD>(pixel_buffer_size);
        bmiv5->bV5RedMask = 0x00ff0000;
        bmiv5->bV5GreenMask = 0x0000ff00;
        bmiv5->bV5BlueMask = 0x000000ff;
        bmiv5->bV5AlphaMask = 0xff000000;
        bmiv5->bV5CSType = LCS_WINDOWS_COLOR_SPACE;
        bmiv5->bV5Intent = LCS_GM_GRAPHICS;

        byte *pixels = dibv5_buffer + sizeof(BITMAPV5HEADER);

        // the image pixels are BGRA, same as the DIBV5, so straight in (flipped/rotated as displayed)
        image::copy_mapped(current_file->img, m, 0, 0, m.width, m.height, pixels, m.width * pixel_size);

        // the PNG encoder gets its own copy of the pixels (nothrow under /EHs-c-)
        std::shared_ptr<byte[]> pixels_copy(new(std::nothrow) byte[pixel_buffer_size]);
        if(!pixels_copy) {
            GlobalUnlock(dibv5_data.h);
            return E_OUTOFMEMORY;
        }
        memcpy(pixels_copy.get(), pixels, pixel_buffer_size);

        // create CF_DIB clipformat (24 bit BGR, zero-initialized so row padding bytes never leak heap memory)

        size_t dib_buffer_size = sizeof(BITMAPINFOHEADER) + dib_img_size64;
        hglobal_t dib_data(dib_buffer_size, GHND);
        if(dib_data.h == null) {
            GlobalUnlock(dibv5_data.h);
            return E_OUTOFMEMORY;
        }
        byte *dib_buffer = reinterpret_cast<byte *>(GlobalLock(dib_data.h));
        if(dib_buffer == null) {
            GlobalUnlock(dibv5_data.h);
            return HRESULT_FROM_WIN32(GetLastError());
        }

        BITMAPINFOHEADER *bmi = reinterpret_cast<BITMAPINFOHEADER *>(dib_buffer);

        mem_clear(bmi);
        bmi->biSize = sizeof(BITMAPINFOHEADER);
        bmi->biBitCount = 24;
        bmi->biCompression = BI_RGB;
        bmi->biWidth = w;
        bmi->biHeight = -h;
        bmi->biPlanes = 1;
        bmi->biSizeImage = static_cast<DWORD>(dib_img_size64);

        byte *dib_row = dib_buffer + sizeof(BITMAPINFOHEADER);
        byte const *src_row = pixels;
        for(int y = 0; y < h; ++y) {
            byte const *s = src_row;
            byte *d = dib_row;
            for(int x = 0; x < w; ++x) {
                *d++ = s[0];
                *d++ = s[1];
                *d++ = s[2];
                s += 4;
            }
            src_row += w * pixel_size;
            dib_row += stride;
        }

        GlobalUnlock(dib_data.h);
        GlobalUnlock(dibv5_data.h);

        // start encoding the PNG in the background (it's slow for big images)

        auto png_job = std::make_shared<clipboard_png_t>();
        if(png_job->done_event == null) {
            return HRESULT_FROM_WIN32(GetLastError());
        }

        CHK_HR(thread_pool.create_thread(
            [](std::shared_ptr<clipboard_png_t> job, std::shared_ptr<byte[]> pixels_buffer, int pw, int ph) {
                LOG_CONTEXT("clipboard_png");

                HRESULT com_hr = CoInitializeEx(null, COINIT_APARTMENTTHREADED);

                job->hr = image::encode_png_to_hglobal(
                    pixels_buffer.get(), static_cast<uint>(pw), static_cast<uint>(ph), &job->data);

                if(SUCCEEDED(com_hr)) {
                    CoUninitialize();
                }
                SetEvent(job->done_event);
            },
            png_job,
            pixels_copy,
            w,
            h));

        // put the DIBs on the clipboard and promise a PNG, all in one go
        // we must be the clipboard owner (window) to get WM_RENDERFORMAT

        {
            CHK_HR(open_clipboard(window));
            DEFER(CloseClipboard());

            // if we owned the clipboard, this sends us WM_DESTROYCLIPBOARD (clears clipboard_png)
            CHK_BOOL(EmptyClipboard());

            CHK_BOOL(SetClipboardData(CF_DIBV5, dibv5_data.h));
            dibv5_data.release();

            CHK_BOOL(SetClipboardData(CF_DIB, dib_data.h));
            dib_data.release();

            // delayed rendering
            SetClipboardData(png_clipboard_format(), null);

            clipboard_png = png_job;
        }

        // TODO (chs): localize 'x', 'reduced'
        std::wstring copied = std::format(L"{} {}x{}", localize(IDS_COPIED), w, h);
        if(display_scale_percent() < 100) {
            copied += std::format(L" (from the reduced image, {}%)", display_scale_percent());
        }
        set_message(copied, 3);

        copy_flashing = true;
        copy_flash_timer.reset();

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // copy selection and record timestamp for flash notification

    HRESULT on_copy()
    {
        CHK_HR(copy_selection());
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // process a command line, could be from another instance

    HRESULT on_command_line(std::wstring const &cmd_line)
    {
        LOG_INFO(L"COMMAND LINE: {}", cmd_line);

        // parse args
        int argc = 0;
        wchar **argv = CommandLineToArgvW(cmd_line.c_str(), &argc);
        if(argv == null) {
            return E_FAIL;
        }
        DEFER(LocalFree(argv));

        wchar const *filepath{ null };

        if(argc > 1 && argv[1] != null && argv[1][0] != L'\0') {
            filepath = argv[1];
        }

        if(filepath != null) {
            return load_image(filepath, true);
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // get texture size as a vec2

    vec2 texture_size()
    {
        return { static_cast<float>(texture_width), static_cast<float>(texture_height) };
    }

    //////////////////////////////////////////////////////////////////////
    // get window size as a vec2

    vec2 window_size()
    {
        return { static_cast<float>(window_width), static_cast<float>(window_height) };
    }

    //////////////////////////////////////////////////////////////////////
    // get size of a texel in window pixels

    vec2 texel_size()
    {
        return div_point(current_rect.size(), texture_size());
    }

    //////////////////////////////////////////////////////////////////////
    // convert a texel pos to a window pixel pos

    vec2 texels_to_pixels(vec2 pos)
    {
        return mul_point(pos, texel_size());
    }

    //////////////////////////////////////////////////////////////////////
    // clamp a texel pos to the texture dimensions

    vec2 clamp_to_texture(vec2 pos)
    {
        vec2 t = texture_size();
        return vec2{ std::clamp(pos.x, 0.0f, t.x - 1), std::clamp(pos.y, 0.0f, t.y - 1) };
    }

    //////////////////////////////////////////////////////////////////////
    // convert a window pixel pos to a texel pos

    vec2 screen_to_texture_pos(vec2 pos)
    {
        vec2 relative_pos = sub_point(pos, current_rect.top_left());
        return div_point(relative_pos, texel_size());
    }

    //////////////////////////////////////////////////////////////////////
    // convert a window pos to texel pos

    vec2 screen_to_texture_pos(POINT pos)
    {
        return screen_to_texture_pos(vec2(pos));
    }

    //////////////////////////////////////////////////////////////////////
    // convert texel pos to window pixel pos with clamp to texture

    vec2 texture_to_screen_pos(vec2 pos)
    {
        return add_point(current_rect.top_left(), texels_to_pixels(vec2::floor(clamp_to_texture(pos))));
    }

    //////////////////////////////////////////////////////////////////////
    // convert texel pos to window pixel pos without clamp

    vec2 texture_to_screen_pos_unclamped(vec2 pos)
    {
        return add_point(current_rect.top_left(), texels_to_pixels(vec2::floor(pos)));
    }

    //////////////////////////////////////////////////////////////////////
    // set the current mouse cursor

    void set_mouse_cursor(HCURSOR c)
    {
        if(c == null) {
            c = LoadCursor(null, IDC_ARROW);
        }
        current_mouse_cursor = c;
        SetCursor(c);
    }

    //////////////////////////////////////////////////////////////////////
    // reset the zoom mode to one of `reset_zoom_mode`

    void reset_zoom(zoom_mode_t mode)
    {
        last_zoom_mode = mode;

        if(texture_width <= 0 || texture_height <= 0) {
            return;
        }

        float width_factor = static_cast<float>(window_width) / texture_width;
        float height_factor = static_cast<float>(window_height) / texture_height;

        float scale_factor{ 1.0f };

        switch(mode) {

        case zoom_mode_t::one_to_one:
            break;

        case zoom_mode_t::shrink_to_fit:
            scale_factor = std::min(1.0f, std::min(width_factor, height_factor));
            break;

        case zoom_mode_t::fit_to_window:
            scale_factor = std::min(width_factor, height_factor);
            break;
        }

        target_rect.w = texture_width * scale_factor;
        target_rect.h = texture_height * scale_factor;

        target_rect.x = (window_width - target_rect.w) / 2.0f;
        target_rect.y = (window_height - target_rect.h) / 2.0f;

        has_been_zoomed_or_dragged = false;
    }

    //////////////////////////////////////////////////////////////////////
    // select nothing

    void clear_selection()
    {
        selecting = false;
        drag_selection = false;
        grabbing_selection = false;
        select_active = false;
        selection_hover = sel_hover_outside;
        set_mouse_cursor(null);
        SetCursor(current_mouse_cursor);    // update cursor now, don't wait for a mouse move
    }

    //////////////////////////////////////////////////////////////////////
    // select the whole image

    void select_all()
    {
        if(image_texture.Get() != null) {
            drag_select_pos = { 0, 0 };
            select_anchor = { 0, 0 };
            select_current = sub_point(texture_size(), { 1, 1 });
            selection_size = select_current;
            select_active = true;
            selecting = false;
            drag_selection = false;
            grabbing_selection = false;
            selection_hover = sel_hover_outside;
        }
    }

    //////////////////////////////////////////////////////////////////////

    void reset_transform()
    {
        flip_horiz = false;
        flip_vert = false;
        rotation = rotate_0;
        texture_width = image_width;
        texture_height = image_height;
        reset_zoom(settings.zoom_mode);
        current_rect = target_rect;
        clear_selection();
        setup_window_text();
        if(current_file != null && !current_message.empty() && current_message.starts_with(current_file->filename)) {
            current_message = std::format(L"{} {}", current_file->filename, dims_text());
        }
    }

    void normalize_selection()
    {
        vec2 tl = vec2::floor(vec2::min(select_anchor, select_current));
        vec2 br = vec2::floor(vec2::max(select_anchor, select_current));
        select_anchor = tl;
        select_current = br;
        selection_size = sub_point(br, tl);
    }

    //////////////////////////////////////////////////////////////////////

    void flip(flip_type_t flip_type)
    {
        flip_type_t select_flip = flip_type;

        // if the image is on its side, flip the other axis

        if(rotation == rotate_90 || rotation == rotate_270) {

            flip_type = static_cast<flip_type_t>(1 - flip_type);
        }

        // flip_x / flip_y are used for drawing the texture

        if(flip_type == flip_horizontal) {
            flip_horiz = !flip_horiz;
        } else {
            flip_vert = !flip_vert;
        }

        // flip the selection visually

        if(select_active) {
            switch(select_flip) {

            case flip_horizontal: {
                vec2 t = sub_point(texture_size(), { 1, 1 });
                select_anchor.x = t.x - select_anchor.x;
                select_current.x = t.x - select_current.x;
            } break;

            case flip_vertical: {
                vec2 t = sub_point(texture_size(), { 1, 1 });
                select_anchor.y = t.y - select_anchor.y;
                select_current.y = t.y - select_current.y;
            } break;
            }
            normalize_selection();
        }
    }

    //////////////////////////////////////////////////////////////////////

    void rotate(int direction)
    {
        rotation = static_cast<rotation_angle_t>(static_cast<uint>(rotation + direction) % rotate_max);

        // rotate the selection

        selecting = false;

        if(select_active) {

            vec2 t = sub_point(texture_size(), { 1, 1 });

            if(direction > 0) {

                select_anchor = { t.y - select_anchor.y, select_anchor.x };
                select_current = { t.y - select_current.y, select_current.x };

            } else {

                select_anchor = { select_anchor.y, t.x - select_anchor.x };
                select_current = { select_current.y, t.x - select_current.x };
            }
            normalize_selection();
        }

        // dimensions are swapped for any 90 degree rotation

        std::swap(texture_width, texture_height);

        // rotate the draw rectangle by 90 degrees (or re-apply zoom mode if not manually zoomed/dragged)

        if(!has_been_zoomed_or_dragged) {
            reset_zoom(last_zoom_mode);
        } else {
            target_rect = target_rect.rotate90();
        }
        current_rect = target_rect;

        setup_window_text();
        if(current_file != null && !current_message.empty() && current_message.starts_with(current_file->filename)) {
            current_message = std::format(L"{} {}", current_file->filename, dims_text());
        }
    }

    //////////////////////////////////////////////////////////////////////
    // get dimensions of a string including padding

    HRESULT measure_string(std::wstring const &text, IDWriteTextFormat *format, float padding, vec2 &size)
    {
        ComPtr<IDWriteTextLayout> text_layout;

        CHK_HR(dwrite_factory->CreateTextLayout(text.c_str(),
                                                static_cast<UINT32>(text.size()),
                                                format,
                                                std::max(1.0f, dpi_unscale(static_cast<float>(window_width * 2))),
                                                std::max(1.0f, dpi_unscale(static_cast<float>(window_height * 2))),
                                                &text_layout));

        DWRITE_TEXT_METRICS m;
        CHK_HR(text_layout->GetMetrics(&m));

        size.x = m.width + padding * 4;
        size.y = m.height + padding;

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // create the d2d text formats

    HRESULT create_text_formats()
    {
        // d2d_render_target has dpiX/dpiY set to window DPI, so DirectWrite sizes are in DIPs
        float banner_font_size = 16.0f;
        float label_font_size = 12.0f;

        auto weight = DWRITE_FONT_WEIGHT_REGULAR;
        auto style = DWRITE_FONT_STYLE_NORMAL;
        auto stretch = DWRITE_FONT_STRETCH_NORMAL;

        // TODO (chs): localization

        CHK_HR(dwrite_factory->CreateTextFormat(banner_font_family_name,
                                                font_collection.Get(),
                                                weight,
                                                style,
                                                stretch,
                                                banner_font_size,
                                                L"en-us",
                                                banner_format.ReleaseAndGetAddressOf()));
        CHK_HR(dwrite_factory->CreateTextFormat(label_font_family_name,
                                                font_collection.Get(),
                                                weight,
                                                style,
                                                stretch,
                                                label_font_size,
                                                L"en-us",
                                                label_format.ReleaseAndGetAddressOf()));

        // the selection labels are sized from this, it changes with the dpi
        CHK_HR(measure_string(L"X 9999 Y 9999", label_format.Get(), label_pad, small_label_size));

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // create the d3d device
    // it's ok to do this before we know how big to make the rendertarget_view

    HRESULT create_device();
    HRESULT create_resources();

    //////////////////////////////////////////////////////////////////////

    bool is_device_lost(HRESULT hr)
    {
        return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
               hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR || hr == D2DERR_RECREATE_TARGET;
    }

    //////////////////////////////////////////////////////////////////////
    // release everything which belongs to the d3d device

    void release_device_resources()
    {
        if(d3d_context.Get() != null) {
            d3d_context->ClearState();
            d3d_context->Flush();
        }

        image_texture_view.Reset();
        image_texture.Reset();

        big_tiles.release_gpu();
        tile_draw_list.clear();

        text_fg_brush.Reset();
        text_outline_brush.Reset();
        text_bg_brush.Reset();
        d2d_render_target.Reset();
        banner_format.Reset();
        label_format.Reset();
        font_collection.Reset();
        font_context.Reset();
        dwrite_factory.Reset();
        d2d_factory.Reset();

        rendertarget_view.Reset();
        blend_state.Reset();

#if USE_DIRECTCOMPOSITION
        directcomposition_visual.Reset();
        directcomposition_target.Reset();
        directcomposition_device.Reset();
#endif
        swap_chain.Reset();

        texture_shader.Reset();
        solid_shader.Reset();
        stripe_shader.Reset();
        vertex_shader.Reset();
        sampler_state.Reset();
        constant_buffer.Reset();
        rasterizer_state.Reset();

#if defined(_DEBUG)
        d3d_debug.Reset();
#endif
        d3d_context.Reset();
        d3d_device.Reset();
    }

    //////////////////////////////////////////////////////////////////////
    // recreate the image texture for the current file (no side effects, unlike show_image)

    HRESULT recreate_image_texture()
    {
        if(current_file == null || FAILED(current_file->hresult) || current_file->img.pixels == null) {
            return S_OK;
        }
        ComPtr<ID3D11Texture2D> new_texture;
        ComPtr<ID3D11ShaderResourceView> new_srv;
        CHK_HR(create_texture(d3d_device.Get(), d3d_context.Get(), &new_texture, &new_srv, current_file));
        image_texture = new_texture;
        image_texture_view = new_srv;
        D3D_SET_NAME(image_texture);
        D3D_SET_NAME(image_texture_view);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // device removed/reset (driver update, TDR, GPU unplugged...): rebuild everything
    // if it can't be rebuilt right now, render() keeps retrying - not fatal

    HRESULT recover_from_device_lost(HRESULT reason)
    {
        HRESULT removed_reason = d3d_device.Get() != null ? d3d_device->GetDeviceRemovedReason() : S_OK;

        if(!device_retry_pending) {
            LOG_ERROR(L"Graphics device lost: {} (removed reason {:08X})",
                      windows_error_message(reason),
                      static_cast<uint32>(removed_reason));
        }

        release_device_resources();
        present_occluded = false;

        HRESULT hr = create_device();
        if(SUCCEEDED(hr)) {
            hr = create_resources();
        }
        if(SUCCEEDED(hr)) {
            hr = recreate_image_texture();
        }
        if(FAILED(hr)) {
            if(!device_retry_pending) {
                LOG_ERROR(L"Can't recreate graphics device yet ({}), will retry", windows_error_message(hr));
            }
            release_device_resources();
            device_retry_pending = true;
            device_retry_after_ms = GetTickCount64() + 250;
            return S_OK;
        }

        if(device_retry_pending) {
            LOG_INFO(L"Graphics device recreated");
        }
        device_retry_pending = false;
        device_retry_after_ms = 0;
        LOG_INFO(L"Recovered from device lost");
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT create_device()
    {
        LOG_DEBUG(L"CREATE DEVICE: {}x{}", window_width, window_height);

#if IMAGEVIEW_AUTOMATION
        if(simulate_device_fail_count > 0) {
            simulate_device_fail_count -= 1;
            return DXGI_ERROR_DEVICE_REMOVED;
        }
#endif

        // the app renders from one thread and only when something changes, so the driver's
        // internal worker threads are just overhead (the NVIDIA driver made ~100 of them)
        UINT create_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;

#if defined(_DEBUG)
        create_flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

        static D3D_FEATURE_LEVEL const feature_levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
        };

        D3D_FEATURE_LEVEL feature_level{ D3D_FEATURE_LEVEL_11_0 };

        uint32 num_feature_levels = (UINT)std::size(feature_levels);

        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        CHK_HR(D3D11CreateDevice(null,
                                 D3D_DRIVER_TYPE_HARDWARE,
                                 null,
                                 create_flags,
                                 feature_levels,
                                 num_feature_levels,
                                 D3D11_SDK_VERSION,
                                 &device,
                                 &feature_level,
                                 &context));

#if defined(_DEBUG)
        if(SUCCEEDED(device.As(&d3d_debug))) {
            ComPtr<ID3D11InfoQueue> d3d_info_queue;
            if(SUCCEEDED(d3d_debug.As(&d3d_info_queue))) {
                d3d_info_queue->SetBreakOnSeverity(D3D11_MESSAGE_SEVERITY_CORRUPTION, true);
                d3d_info_queue->SetBreakOnSeverity(D3D11_MESSAGE_SEVERITY_ERROR, true);
                D3D11_MESSAGE_ID hide[] = {
                    D3D11_MESSAGE_ID_SETPRIVATEDATA_CHANGINGPARAMS,
                    // TODO: Add more message IDs here as needed.
                };
                D3D11_INFO_QUEUE_FILTER filter = {};
                filter.DenyList.NumIDs = static_cast<UINT>(std::size(hide));
                filter.DenyList.pIDList = hide;
                d3d_info_queue->AddStorageFilterEntries(&filter);
            }
        }
#endif

        CHK_HR(device.As(&d3d_device));
        CHK_HR(context.As(&d3d_context));

        CHK_HR(d3d_device->CreateVertexShader(vs_rectangle_bin, sizeof(vs_rectangle_bin), null, &vertex_shader));
        D3D_SET_NAME(vertex_shader);

        CHK_HR(d3d_device->CreatePixelShader(ps_solid_bin, sizeof(ps_solid_bin), null, &solid_shader));
        D3D_SET_NAME(solid_shader);

        CHK_HR(d3d_device->CreatePixelShader(ps_texture_bin, sizeof(ps_texture_bin), null, &texture_shader));
        D3D_SET_NAME(texture_shader);

        CHK_HR(d3d_device->CreatePixelShader(ps_stripe_bin, sizeof(ps_stripe_bin), null, &stripe_shader));
        D3D_SET_NAME(stripe_shader);

        CD3D11_SAMPLER_DESC sampler_desc(D3D11_DEFAULT);
        sampler_desc.Filter = D3D11_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR;
        sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_BORDER;
        sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_BORDER;
        sampler_desc.BorderColor[0] = 0;
        sampler_desc.BorderColor[1] = 0;
        sampler_desc.BorderColor[2] = 0;
        sampler_desc.BorderColor[3] = 0;
        CHK_HR(d3d_device->CreateSamplerState(&sampler_desc, &sampler_state));
        D3D_SET_NAME(sampler_state);

        CD3D11_BUFFER_DESC constant_buffer_desc((sizeof(shader_const_t) + 0xf) & 0xfffffff0,
                                                D3D11_BIND_CONSTANT_BUFFER,
                                                D3D11_USAGE_DYNAMIC,
                                                D3D11_CPU_ACCESS_WRITE);
        CHK_HR(d3d_device->CreateBuffer(&constant_buffer_desc, null, &constant_buffer));
        D3D_SET_NAME(constant_buffer);

        CD3D11_RASTERIZER_DESC rasterizer_desc(D3D11_DEFAULT);
        CHK_HR(d3d_device->CreateRasterizerState(&rasterizer_desc, &rasterizer_state));
        D3D_SET_NAME(rasterizer_state);

        D3D11_BLEND_DESC blend_desc{};
        blend_desc.RenderTarget[0].BlendEnable = TRUE;
        blend_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        blend_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        blend_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        blend_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        blend_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        blend_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        CHK_HR(d3d_device->CreateBlendState(&blend_desc, &blend_state));
        D3D_SET_NAME(blend_state);

        // DirectWrite / Direct2D init

        CHK_HR(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2d_factory)));

        CHK_HR(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
                                   __uuidof(IDWriteFactory5),
                                   reinterpret_cast<IUnknown **>(dwrite_factory.ReleaseAndGetAddressOf())));

        CHK_HR(font_context.Initialize(dwrite_factory.Get()));

        UINT const fontResourceIDs[] = { IDR_FONT_NOTO, IDR_FONT_ROBOTO };

        CHK_HR(font_context.CreateFontCollection(fontResourceIDs, _countof(fontResourceIDs), &font_collection));

        dpi = get_window_dpi(window);

        CHK_HR(create_text_formats());

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // create window size dependent resources

    HRESULT create_resources()
    {
        LOG_DEBUG(L"CREATE RESOURCES: {}x{}", window_width, window_height);

        if(d3d_device.Get() == null) {
            CHK_HR(create_device());
        }

        ID3D11RenderTargetView *nullViews[] = { null };
        d3d_context->OMSetRenderTargets(static_cast<UINT>(std::size(nullViews)), nullViews, null);

        text_fg_brush.Reset();
        text_outline_brush.Reset();
        text_bg_brush.Reset();
        d2d_render_target.Reset();
        rendertarget_view.Reset();

        d3d_context->Flush();

        const UINT client_width = static_cast<UINT>(window_width);
        const UINT client_height = static_cast<UINT>(window_height);
        const DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
        const DXGI_SCALING scaling_mode = DXGI_SCALING_STRETCH;
        const DXGI_SWAP_CHAIN_FLAG swap_flags = (DXGI_SWAP_CHAIN_FLAG)0;

#if USE_DIRECTCOMPOSITION
        constexpr UINT backBufferCount = 2;
        const DXGI_SWAP_EFFECT swap_effect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
#else
        constexpr UINT backBufferCount = 1;
        const DXGI_SWAP_EFFECT swap_effect = DXGI_SWAP_EFFECT_DISCARD;
#endif

        // If the swap chain already exists, resize it, otherwise create one.
        if(swap_chain.Get() != null) {

            HRESULT hr = swap_chain->ResizeBuffers(backBufferCount, client_width, client_height, format, swap_flags);

            if(is_device_lost(hr)) {

                // recreates everything including the swap chain (so no recursion back here)
                return recover_from_device_lost(hr);
            }
            CHK_HR(hr);
        }

        if(swap_chain.Get() == null) {

            // First, retrieve the underlying DXGI Device from the D3D Device.
            ComPtr<IDXGIDevice1> dxgiDevice;
            CHK_HR(d3d_device.As(&dxgiDevice));

            // Identify the physical adapter (GPU or card) this device is running on.
            ComPtr<IDXGIAdapter> dxgiAdapter;
            CHK_HR(dxgiDevice->GetAdapter(dxgiAdapter.GetAddressOf()));

            // And obtain the factory object that created it.
            ComPtr<IDXGIFactory2> dxgiFactory;
            CHK_HR(dxgiAdapter->GetParent(IID_PPV_ARGS(dxgiFactory.GetAddressOf())));

            // Create a descriptor for the swap chain.
            DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
            swapChainDesc.Width = client_width;
            swapChainDesc.Height = client_height;
            swapChainDesc.Format = format;
            swapChainDesc.SampleDesc.Count = 1;
            swapChainDesc.SampleDesc.Quality = 0;
            swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            swapChainDesc.BufferCount = backBufferCount;
            swapChainDesc.SwapEffect = swap_effect;
            swapChainDesc.Scaling = scaling_mode;
            swapChainDesc.Flags = swap_flags;

#if USE_DIRECTCOMPOSITION
            swapChainDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            auto cleanup_dcomp = defer::deferred([&]() {
                directcomposition_visual.Reset();
                directcomposition_target.Reset();
                directcomposition_device.Reset();
                swap_chain.Reset();
            });
            CHK_HR(dxgiFactory->CreateSwapChainForComposition(d3d_device.Get(), &swapChainDesc, NULL, &swap_chain));

            CHK_HR(DCompositionCreateDevice(NULL, IID_PPV_ARGS(&directcomposition_device)));
            CHK_HR(directcomposition_device->CreateTargetForHwnd(window, FALSE, &directcomposition_target));
            CHK_HR(directcomposition_device->CreateVisual(&directcomposition_visual));
            CHK_HR(directcomposition_target->SetRoot(directcomposition_visual.Get()));
            CHK_HR(directcomposition_visual->SetContent(swap_chain.Get()));
            CHK_HR(directcomposition_device->Commit());
            cleanup_dcomp.cancel();
#else
            CHK_HR(
                dxgiFactory->CreateSwapChainForHwnd(d3d_device.Get(), window, &swapChainDesc, NULL, NULL, &swap_chain));
#endif
        }

        ComPtr<ID3D11Texture2D> back_buffer;
        CHK_HR(swap_chain->GetBuffer(0, IID_PPV_ARGS(back_buffer.GetAddressOf())));
        D3D_SET_NAME(back_buffer);

        CD3D11_RENDER_TARGET_VIEW_DESC desc(D3D11_RTV_DIMENSION_TEXTURE2D, DXGI_FORMAT_B8G8R8A8_UNORM);

        CHK_HR(d3d_device->CreateRenderTargetView(back_buffer.Get(), &desc, &rendertarget_view));
        D3D_SET_NAME(rendertarget_view);

        // Direct 2D init

        ComPtr<IDXGISurface> render_surface;
        CHK_HR(swap_chain->GetBuffer(0, IID_PPV_ARGS(render_surface.GetAddressOf())));

        D2D1_RENDER_TARGET_PROPERTIES props;
        props.dpiX = dpi;
        props.dpiY = dpi;
        props.pixelFormat.format = DXGI_FORMAT_UNKNOWN;
        props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_IGNORE;
        props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;
        props.type = D2D1_RENDER_TARGET_TYPE_HARDWARE;
        props.usage = D2D1_RENDER_TARGET_USAGE_NONE;

        CHK_HR(
            d2d_factory->CreateDxgiSurfaceRenderTarget(render_surface.Get(), &props, d2d_render_target.GetAddressOf()));

        // TODO (chs): settings colors for these elements

        CHK_HR(d2d_render_target->CreateSolidColorBrush(D2D1_COLOR_F{ 1, 1, 1, 0.9f }, &text_fg_brush));
        CHK_HR(d2d_render_target->CreateSolidColorBrush(D2D1_COLOR_F{ 1, 1, 1, 0.25f }, &text_outline_brush));
        CHK_HR(d2d_render_target->CreateSolidColorBrush(D2D1_COLOR_F{ 0, 0, 0, 0.4f }, &text_bg_brush));

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // main loop message handling: dialog navigation, accelerators, dispatch

    void dispatch_message(MSG &msg)
    {
        if(settings_ui::handle_dialog_message(&msg)) {
            return;
        }

        if(msg.hwnd != window || !TranslateAcceleratorW(window, hotkeys::accelerators, &msg)) {

            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    //////////////////////////////////////////////////////////////////////
    // paste the clipboard - if it's a bitmap, paste that else if it's
    // a string, try to load that file

    HRESULT on_paste()
    {
        if(window == null) {
            return E_UNEXPECTED;
        }

        // if clipboard contains a PNG or DIB, make it look like a file we just loaded

        UINT cf_png = RegisterClipboardFormatW(L"PNG");
        UINT cf_filename = RegisterClipboardFormatW(CFSTR_FILENAMEW);

        image::image_file f;
        f.is_clipboard = true;
        f.rotation_option = settings.image_rotation_option;
        f.hresult = E_FAIL;

        if(IsClipboardFormatAvailable(cf_png)) {

            CHK_HR(append_clipboard_to_buffer(f.bytes, cf_png));

        } else if(IsClipboardFormatAvailable(CF_DIBV5) || IsClipboardFormatAvailable(CF_DIB)) {

            UINT dib_fmt = IsClipboardFormatAvailable(CF_DIBV5) ? CF_DIBV5 : CF_DIB;

            f.bytes.resize(sizeof(BITMAPFILEHEADER));

            CHK_HR(append_clipboard_to_buffer(f.bytes, dib_fmt));

            size_t const dib_size = f.bytes.size() - sizeof(BITMAPFILEHEADER);
            if(dib_size < sizeof(BITMAPINFOHEADER)) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }

            BITMAPINFOHEADER i;
            memcpy(&i, f.bytes.data() + sizeof(BITMAPFILEHEADER), sizeof(i));

            if(i.biSize < sizeof(BITMAPINFOHEADER) || i.biSize > dib_size) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }

            // pixels follow the header (which may be V4/V5), any color masks and the color table
            size_t offset = i.biSize;
            if(i.biSize == sizeof(BITMAPINFOHEADER)) {
                if(i.biCompression == BI_BITFIELDS) {
                    offset += 3 * sizeof(DWORD);
                } else if(i.biCompression == 6 /* BI_ALPHABITFIELDS */) {
                    offset += 4 * sizeof(DWORD);
                }
            }
            size_t colors = i.biClrUsed;
            if(colors == 0 && i.biBitCount >= 1 && i.biBitCount <= 8) {
                colors = size_t{ 1 } << i.biBitCount;
            }
            if(offset > dib_size || colors > (dib_size - offset) / sizeof(RGBQUAD)) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }
            offset += colors * sizeof(RGBQUAD);

            if(f.bytes.size() > UINT32_MAX || sizeof(BITMAPFILEHEADER) + offset > UINT32_MAX) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }

            BITMAPFILEHEADER b{};
            b.bfType = 'MB';
            b.bfSize = static_cast<DWORD>(f.bytes.size());
            b.bfOffBits = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + offset);
            memcpy(f.bytes.data(), &b, sizeof(b));
        }

        if(!f.bytes.empty()) {
            f.filename = localize(IDS_CLIPBOARD_FILENAME);
            f.hresult = S_OK;
            f.index = -1;
            f.is_cache_load = true;
            f.view_count = 0;
            CHK_HR(image::decode(&f));
            clear_selection();
            big_tiles.clear();
            requested_file = null;
            clipboard_image_file = std::move(f);
            clipboard_image_file.img.pixels = clipboard_image_file.pixels.data();
            clipboard_image_file.overview.pixels =
                clipboard_image_file.overview_pixels.empty() ? null : clipboard_image_file.overview_pixels.data();
            return show_image(&clipboard_image_file);
        }

        UINT fmt = 0;
        if(IsClipboardFormatAvailable(cf_filename)) {
            fmt = cf_filename;
        } else if(IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            fmt = CF_UNICODETEXT;
        }
        if(fmt != 0) {
            std::vector<byte> buffer;
            CHK_HR(append_clipboard_to_buffer(buffer, fmt));
            size_t wchar_count = buffer.size() / sizeof(wchar);
            std::wstring text(wchar_count, L'\0');
            if(wchar_count > 0) {
                memcpy(text.data(), buffer.data(), wchar_count * sizeof(wchar));
                size_t nul = text.find(L'\0');
                if(nul != std::wstring::npos) {
                    text.resize(nul);
                }
            }
            return file_dropper.on_drop_string(text.c_str());
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // scan a folder - this runs in the folder_scanner_thread
    // results are sent to the main thread with SendMessage

    HRESULT do_folder_scan(wchar const *folder_path)
    {
        LOG_CONTEXT("folder_scan");

        // we own folder_path (see load_image)
        std::unique_ptr<wchar const[]> owned_path(folder_path);

        std::wstring path;

        file::folder_scan_result *results = null;

        HRESULT hr = file::get_path(owned_path.get(), path);

        if(SUCCEEDED(hr)) {

            LOG_INFO(L"Scan folder {}", path);

            file::scan_folder_sort_field sort_field = file::scan_folder_sort_field::name;
            file::scan_folder_sort_order order = file::scan_folder_sort_order::ascending;

            hr = scan_folder(path, sort_field, order, &results, quit_event);
        }

        // quitting? nobody wants to know
        if(WaitForSingleObject(quit_event, 0) == WAIT_OBJECT_0) {
            delete results;
            return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
        }

        // tell the UI either way, else it waits for the scan forever
        if(FAILED(hr)) {
            LOG_ERROR(L"Can't scan folder {}: {}", owned_path.get(), windows_error_message(hr));
            delete results;
            results = new(std::nothrow) file::folder_scan_result();
            if(results == null) {
                return E_OUTOFMEMORY;
            }
            results->path = path.empty() ? std::wstring(owned_path.get()) : path;
            results->hr = hr;
        }

        // post the results to the window (never SendMessage: avoids exit leak and open_clipboard re-entrancy)
        if(!wait_window_or_quit() ||
           !PostMessageW(window, app::WM_FOLDER_SCAN_COMPLETE, 0, reinterpret_cast<LPARAM>(results))) {
            delete results;
        }

        return hr;
    }

    //////////////////////////////////////////////////////////////////////
    // wait for a batch of posted thread messages (or quit_event)
    // returns false if quit_event is set
    // MWMO_INPUTAVAILABLE matters: without it, messages which were already in the queue
    // when we last looked don't wake us, so the 2nd of 2 quickly posted messages got stranded

    bool get_thread_messages(std::vector<MSG> &messages)
    {
        messages.clear();
        while(messages.empty()) {
            DWORD r = MsgWaitForMultipleObjectsEx(1, &quit_event, INFINITE, QS_POSTMESSAGE, MWMO_INPUTAVAILABLE);
            if(r == WAIT_OBJECT_0) {
                return false;
            }
            if(r == WAIT_FAILED) {
                LOG_ERROR(L"MsgWaitForMultipleObjectsEx failed: {}", windows_error_message(GetLastError()));
                return false;
            }
            MSG msg;
            while(PeekMessageW(&msg, null, 0, 0, PM_REMOVE)) {
                messages.push_back(msg);
            }
        }
        return true;
    }

    //////////////////////////////////////////////////////////////////////
    // file_scanner_thread waits for scan requests and processes them
    // in this thread

    void scanner_function()
    {
        LOG_CONTEXT("folder_scan");

        HRESULT com_hr = CoInitializeEx(null, COINIT_APARTMENTTHREADED);
        if(FAILED(com_hr)) {
            LOG_ERROR(L"CoInitializeEx failed: {}", windows_error_message(com_hr));
        }

        std::vector<MSG> messages;

        while(get_thread_messages(messages)) {

            // only the most recent request matters, the main thread ignores results
            // for any folder other than the current one
            wchar const *latest = null;
            for(auto const &msg : messages) {
                if(msg.message == WM_SCAN_FOLDER) {
                    delete[] latest;
                    latest = reinterpret_cast<wchar const *>(msg.lParam);
                }
            }
            if(latest != null) {
                do_folder_scan(latest);
            }
        }

        // free any requests which arrived as we were quitting
        MSG msg;
        while(PeekMessageW(&msg, null, WM_SCAN_FOLDER, WM_SCAN_FOLDER, PM_REMOVE)) {
            delete[] reinterpret_cast<wchar const *>(msg.lParam);
        }

        if(SUCCEEDED(com_hr)) {
            CoUninitialize();
        }
        LOG_INFO(L"Scanner thread exit");
    }

    //////////////////////////////////////////////////////////////////////
    // if loaded file is in the current folder, find index with list of files

    HRESULT update_file_index(image::image_file *f)
    {
        if(current_folder_scan == null || f == null) {
            return E_INVALIDARG;
        }
        std::wstring folder;
        CHK_HR(file::get_path(f->filename, folder));

        bool differ = true;
        CHK_HR(file::paths_are_different(folder, current_folder_scan->path, differ));
        if(differ) {
            f->index = -1;
            return E_CHANGED_STATE;
        }

        std::wstring name;
        CHK_HR(file::get_filename(f->filename, name));
        int id = 0;
        for(auto &ff : current_folder_scan->files) {
            if(_wcsicmp(ff.name.c_str(), name.c_str()) == 0) {
                f->index = id;
                LOG_DEBUG(L"{} is at index {}", name, id);
                if(current_file_cursor == -1) {
                    current_file_cursor = f->index;
                }
                return S_OK;
            }
            id += 1;
        }
        f->index = -1;
        return E_NOT_SET;
    }

    //////////////////////////////////////////////////////////////////////
    // folder scan complete

    void on_folder_scanned(file::folder_scan_result *scan_result)
    {
        bool differ = false;
        if(SUCCEEDED(file::paths_are_different(current_folder, scan_result->path, differ)) && differ) {
            delete scan_result;
            return;
        }

        if(FAILED(scan_result->hr)) {
            // TODO (chs): localize
            set_message(std::format(L"Can't list the files in {} - {}",
                                    scan_result->path,
                                    windows_error_message(scan_result->hr)),
                        5);
        } else {
            LOG_INFO(L"{} images found in {}", scan_result->files.size(), scan_result->path);
        }

        // an empty list if it failed: no next/prev, but the scan isn't pending any more
        current_folder_scan.reset(scan_result);

        for(auto &fl : loaded_files) {
            update_file_index(fl.second);
        }

        if(current_file != null && !current_file->is_clipboard) {
            update_file_index(current_file);
            current_file_cursor = current_file->index;
        }

        warm_cache();
    }

    //////////////////////////////////////////////////////////////////////
    // move to another file in the folder

    void move_file_cursor(int movement)
    {
        // can't key left/right while folder is still being scanned
        // TODO(chs): remember the moves and apply them when the scan is complete?
        if(current_folder_scan == null || current_file_cursor == -1) {
            return;
        }

        int new_file_cursor = std::clamp(current_file_cursor + movement, 0, (int)current_folder_scan->files.size() - 1);

        if(new_file_cursor != current_file_cursor) {
            current_file_cursor = new_file_cursor;
            std::wstring const &name = current_folder_scan->files[current_file_cursor].name;
            load_image(file::join_path(current_folder_scan->path, name));
        }
    }

    //////////////////////////////////////////////////////////////////////
    // a file got loaded
    // move it from loading into loaded pile
    // show it if it was the most recently requested image
    // maintain cache

    void on_file_load_complete(image::image_file *f)
    {
        LOG_DEBUG(L"LOADED {}", f->filename);

        // release the cache space reserved for it while it loaded (it's accounted for properly below)
        cache_reserved -= std::min(cache_reserved, f->reserved_size);
        f->reserved_size = 0;

        auto erase_if_same = [&]() {
            auto it = loading_files.find(f->filename);
            if(it != loading_files.end() && it->second == f) {
                loading_files.erase(it);
            }
        };

        // discard decodes started under an old EXIF rotation setting
        if(f->load_generation != load_generation) {
            erase_if_same();
            if(requested_file == f) {
                requested_file = null;
            }
            delete f;
            return;
        }

        if(FAILED(f->hresult)) {
            erase_if_same();

            // don't keep trying to prefetch it
            prefetch_sizes[f->filename] = 0;

            // only complain if it was asked for, not if it was just a prefetch
            if(requested_file == f) {
                requested_file = null;
                set_message(load_error_message(f->filename, f->hresult), 5);
            } else {
                LOG_INFO(L"Prefetch of {} failed: {}", f->filename, windows_error_message(f->hresult));
            }
            delete f;
            return;
        }

        // transfer from loading to loaded (if an old stale entry shares the key, replace it cleanly)
        erase_if_same();
        image::image_file *replaced_current = null;
        auto existing = loaded_files.find(f->filename);
        if(existing != loaded_files.end() && existing->second != f) {
            image::image_file *old = existing->second;
            cache_in_use -= old->total_size();
            loaded_files.erase(existing);
            if(old == pinned_save_file) {
                pinned_save_file_orphaned = true;
            } else if(old == current_file) {
                replaced_current = old;
            } else {
                delete old;
            }
        }
        loaded_files[f->filename] = f;


        // update cache total size
        cache_in_use += f->total_size();

        // fill in the index so we know where it is in the list of files

        update_file_index(f);

        // if it's most recently requested, show it
        if(f == requested_file) {
            requested_file = null;
            display_image(f);
            current_file_cursor = f->index;
            f->is_cache_load = false;    // warm the cache for this file please
        }

        if(replaced_current != null && current_file != replaced_current) {
            delete replaced_current;
        }

        bool is_cache_load = f->is_cache_load;

        trim_cache();

        // if this image was displayed, cache some file around it

        if(!is_cache_load) {
            warm_cache();
        }
    }

    //////////////////////////////////////////////////////////////////////
    // raw mouse input is only registered while zoom-dragging so desktop mouse movement
    // doesn't permanently wake our message loop

    bool raw_mouse_registered{ false };

    void set_raw_mouse_input(bool enable)
    {
        if(enable == raw_mouse_registered) {
            return;
        }
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = HID_USAGE_PAGE_GENERIC;
        rid.usUsage = HID_USAGE_GENERIC_MOUSE;
        rid.dwFlags = enable ? RIDEV_INPUTSINK : RIDEV_REMOVE;
        rid.hwndTarget = enable ? window : null;
        if(RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
            raw_mouse_registered = enable;
        }
    }

    //////////////////////////////////////////////////////////////////////
    // hide/show the cursor for zooming - only on transitions, ShowCursor() is a counter

    void hide_cursor()
    {
        set_raw_mouse_input(true);
        if(!cursor_hidden) {
            ShowCursor(FALSE);
            cursor_hidden = true;
        }
    }

    void restore_cursor()
    {
        set_raw_mouse_input(false);
        if(cursor_hidden) {
            ShowCursor(TRUE);
            cursor_hidden = false;
        }
    }

    //////////////////////////////////////////////////////////////////////
    // this thread's ShowCursor() counter (>= 0 means the cursor is shown)

    int cursor_display_count()
    {
        int count = ShowCursor(TRUE) - 1;
        ShowCursor(FALSE);
        return count;
    }

    //////////////////////////////////////////////////////////////////////
    // get current mouse buttons

    bool get_mouse_buttons(mouse_button_t button)
    {
        return (mouse_grab & (1 << static_cast<int>(button))) != 0;
    }

    //////////////////////////////////////////////////////////////////////

    void set_mouse_button(mouse_button_t button)
    {
        int mask = 1 << static_cast<int>(button);
        if(mouse_grab == 0) {
            SetCapture(window);
        }
        mouse_grab |= mask;
    }

    //////////////////////////////////////////////////////////////////////

    void clear_mouse_button(mouse_button_t button)
    {
        int mask = 1 << static_cast<int>(button);
        mouse_grab &= ~mask;
        if(mouse_grab == 0 && GetCapture() == window) {
            ReleaseCapture();
        }
    }

    //////////////////////////////////////////////////////////////////////
    // this is a mess, but kinda necessarily so

    HRESULT get_startup_rect_and_style(RECT *r, DWORD *style, DWORD *ex_style)
    {
        if(r == null || style == null || ex_style == null) {
            return E_INVALIDARG;
        }

#if USE_DIRECTCOMPOSITION
        *ex_style = WS_EX_NOREDIRECTIONBITMAP;
#else
        *ex_style = 0;
#endif

        // if settings.fullscreen, use settings.fullscreen_rect (which will be on a monitor (which may
        // or may not still exist...))

        int default_monitor_width = GetSystemMetrics(SM_CXSCREEN);
        int default_monitor_height = GetSystemMetrics(SM_CYSCREEN);

        // default startup is windowed, 2/3rd size of default monitor
        if(settings.first_run) {
            settings.fullscreen_rect = { 0, 0, default_monitor_width, default_monitor_height };
            *style = WS_OVERLAPPEDWINDOW;
            *r = { 0, 0, default_monitor_width * 2 / 3, default_monitor_height * 2 / 3 };
            window_width = rect_width(*r);
            window_height = rect_height(*r);
            AdjustWindowRectEx(r, *style, FALSE, *ex_style);
            *r = center_rect_on_default_monitor(*r);
            return S_OK;
        }

        switch(settings.fullscreen_startup_mode) {
        case fullscreen_startup_option::start_fullscreen:
            settings.fullscreen = true;
            break;
        case fullscreen_startup_option::start_windowed:
            settings.fullscreen = false;
            break;
        default:
            break;
        }

        switch(settings.startup_zoom_mode) {
        case startup_zoom_mode_option::startup_zoom_shrink_to_fit:
            settings.zoom_mode = zoom_mode_t::shrink_to_fit;
            break;
        case startup_zoom_mode_option::startup_zoom_fit_to_window:
            settings.zoom_mode = zoom_mode_t::fit_to_window;
            break;
        case startup_zoom_mode_option::startup_zoom_one_to_one:
            settings.zoom_mode = zoom_mode_t::one_to_one;
            break;
        case startup_zoom_mode_option::startup_zoom_remember:
        default:
            break;
        }
        last_zoom_mode = settings.zoom_mode;

        if(!settings.fullscreen) {

            *style = WS_OVERLAPPEDWINDOW;
            *r = settings.window_placement.rcNormalPosition;

            // get client size of window rect for WS_OVERLAPPEDWINDOW
            RECT z{ 0, 0, 0, 0 };
            AdjustWindowRectEx(&z, *style, false, *ex_style);
            window_width = std::max(100, rect_width(*r) - rect_width(z));
            window_height = std::max(100, rect_height(*r) - rect_height(z));

        } else {

            *style = WS_POPUP;

            // check the monitor is still there and the same size
            MONITORINFO i;
            i.cbSize = sizeof(MONITORINFO);
            HMONITOR m = MonitorFromPoint(rect_top_left(settings.fullscreen_rect), MONITOR_DEFAULTTONEAREST);
            if(m != null && GetMonitorInfo(m, &i) &&
               memcmp(&settings.fullscreen_rect, &i.rcMonitor, sizeof(RECT)) == 0) {
                *r = settings.fullscreen_rect;
            } else {
                *r = { 0, 0, default_monitor_width, default_monitor_height };
            }
            // client size is same as window rect for WS_POPUP (no border/caption etc)
            window_width = rect_width(*r);
            window_height = rect_height(*r);
        }
        LOG_INFO(L"Startup window is {}x{} (at {},{})", window_width, window_height, r->left, r->top);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // Setup the shortcut key labels in the popup menu based on the accelerators

    HRESULT setup_menu_accelerators(HMENU menu)
    {
        // admin for enabling/disabling menu items based on app state

        static auto got_selection = []() -> uint { return current_file != null && select_active ? 0 : MFS_DISABLED; };

        static auto got_image = []() -> uint { return current_file != null ? 0 : MFS_DISABLED; };

        static auto check_alpha = []() -> uint { return settings.checkerboard_enabled ? MFS_CHECKED : 0; };

        static auto check_fullscreen = []() -> uint { return settings.fullscreen ? MFS_CHECKED : 0; };

        static auto check_fixedgrid = []() -> uint { return settings.fixed_checkerboard ? MFS_CHECKED : 0; };

        static auto got_paste = []() -> uint {
            UINT cf_png = RegisterClipboardFormatW(L"PNG");
            UINT cf_filename = RegisterClipboardFormatW(CFSTR_FILENAMEW);
            bool can_paste = IsClipboardFormatAvailable(cf_png) || IsClipboardFormatAvailable(CF_DIBV5) ||
                             IsClipboardFormatAvailable(CF_DIB) || IsClipboardFormatAvailable(cf_filename) ||
                             IsClipboardFormatAvailable(CF_UNICODETEXT);
            return can_paste ? 0 : MFS_DISABLED;
        };

        static std::unordered_map<UINT, std::function<uint()>> menu_process_table = {
            { ID_COPY, got_image },
            { ID_PASTE, got_paste },
            { ID_SELECT_ALL, got_image },
            { ID_SELECT_NONE, got_image },
            { ID_SELECT_CROP, got_selection },
            { ID_FILE_SAVE, got_image },
            { ID_FILE_NEXT, got_image },
            { ID_FILE_PREV, got_image },
            { ID_VIEW_ALPHA, check_alpha },
            { ID_VIEW_FULLSCREEN, check_fullscreen },
            { ID_VIEW_FIXEDGRID, check_fixedgrid },
            { ID_ZOOM_1, got_image },
            { ID_ZOOM_CENTER, got_image },
            { ID_ZOOM_FIT, got_image },
            { ID_ZOOM_SHRINKTOFIT, got_image },
            { ID_ZOOM_RESET, got_image },
            { ID_ZOOM_SELECTION, got_image },
            { ID_ROTATE_CLOCKWISE, got_image },
            { ID_ROTATE_COUNTER_CLOCKWISE, got_image },
            { ID_FLIP_HORIZONTAL, got_image },
            { ID_FLIP_VERTICAL, got_image },
            { ID_RESET_TRANSFORM, got_image },
        };

        // scan the menu to enable/disable, add/remove checks and add hotkey info

        std::stack<HMENU> menu_stack;

        menu_stack.push(menu);

        while(!menu_stack.empty()) {

            HMENU cur_menu = menu_stack.top();
            menu_stack.pop();

            int item_count = GetMenuItemCount(cur_menu);

            for(int i = 0; i < item_count; ++i) {

                MENUITEMINFOW mii;
                mii.cbSize = sizeof(mii);
                mii.fMask = MIIM_FTYPE | MIIM_ID | MIIM_SUBMENU;

                if(GetMenuItemInfoW(cur_menu, i, MF_BYPOSITION, &mii)) {

                    // if it's a sub menu, just push it
                    if(mii.hSubMenu != null) {
                        menu_stack.push(mii.hSubMenu);
                    }

                    // else setup the menu item
                    else if(mii.fType == MFT_STRING) {

                        // get the menu item text
                        mii.fMask = MIIM_STRING;
                        mii.dwItemData = 0;
                        mii.dwTypeData = null;
                        mii.cch = 0;
                        CHK_BOOL(GetMenuItemInfoW(cur_menu, i, MF_BYPOSITION, &mii));
                        mii.cch += 1;
                        std::wstring text;
                        text.resize(mii.cch);
                        mii.fMask = MIIM_STRING;
                        mii.dwItemData = 0;
                        mii.dwTypeData = text.data();
                        CHK_BOOL(GetMenuItemInfoW(cur_menu, i, MF_BYPOSITION, &mii));
                        text.pop_back();
                        text = text.substr(0, text.find('\t'));    // truncate if there's already a tab

                        // append hotkeys to string
                        std::wstring key_label;
                        if(hotkeys::get_hotkey_text(mii.wID, key_label) == S_OK) {
                            text = std::format(L"{}\t{}", text, key_label);
                        }

                        // callback sets enabled/disabled/checked states
                        mii.fState = MF_ENABLED;    // which is 0
                        auto process_fn = menu_process_table.find(mii.wID);
                        if(process_fn != menu_process_table.end()) {
                            mii.fState |= process_fn->second();
                        }

                        // set the text and state
                        mii.fMask = MIIM_STRING | MIIM_STATE;
                        mii.dwTypeData = text.data();
                        mii.cch = static_cast<uint>(text.size());

                        CHK_BOOL(SetMenuItemInfoW(cur_menu, i, MF_BYPOSITION, &mii));
                    }
                }
            }
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // toggle between normal window and fake fullscreen

    void toggle_fullscreen()
    {
        settings.fullscreen = !settings.fullscreen;

        DWORD style = WS_OVERLAPPEDWINDOW;

        // keep WS_EX_NOREDIRECTIONBITMAP (DirectComposition) etc
        DWORD ex_style = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE));

        if(settings.fullscreen) {
            settings.window_placement.length = sizeof(WINDOWPLACEMENT);
            GetWindowPlacement(window, &settings.window_placement);
            LOG_INFO(L"toggle_fullscreen: {}", rect_to_string(settings.window_placement.rcNormalPosition));
            style = WS_POPUP;
        }

        SetWindowLongPtr(window, GWL_STYLE, style);
        SetWindowLongPtr(window, GWL_EXSTYLE, ex_style);

        if(settings.fullscreen) {

            MONITORINFO monitor_info{ 0 };
            monitor_info.cbSize = sizeof(MONITORINFO);

            HMONITOR h = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
            RECT window_rect;
            if(h != null && GetMonitorInfoW(h, &monitor_info)) {
                window_rect = monitor_info.rcMonitor;
            } else {
                window_rect = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
            }

            settings.fullscreen_rect = window_rect;

            int sx = window_rect.left;
            int sy = window_rect.top;
            int sw = rect_width(window_rect);
            int sh = rect_height(window_rect);

            // this hide/show nonsense to deal with D3D (and it's still ugly)
            SetWindowPos(window, HWND_TOP, sx, sy, sw, sh, SWP_FRAMECHANGED | SWP_HIDEWINDOW);
            ShowWindow(window, SW_SHOW);

        } else {

            ignore_dpi_for_a_moment = true;
            SetWindowPlacement(window, &settings.window_placement);
            SetWindowPos(window, null, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
            ignore_dpi_for_a_moment = false;

            float new_dpi = get_window_dpi(window);
            if(new_dpi != dpi) {
                dpi = new_dpi;
                (void)create_text_formats();
                (void)create_resources();
            }
        }
        settings_ui::new_settings_update();
    }

    //////////////////////////////////////////////////////////////////////
    // find where on the selection the mouse is hovering
    //    sets selection_hover
    //    sets mouse cursor appropriately

    void check_selection_hover(vec2 pos)
    {
        if(!select_active) {
            set_mouse_cursor(null);
            return;
        }

        rect_f select_rect(select_current, select_anchor);

        // get screen coords of selection rectangle
        vec2 tl = texture_to_screen_pos(select_rect.top_left());
        vec2 br = texture_to_screen_pos_unclamped(add_point({ 1, 1 }, select_rect.bottom_right()));

        // selection grab border is +/- N pixels (setting: 4 to 32 pixels)
        float border = dpi_scale(settings.select_border_grab_size) / 2.0f;
        vec2 b{ border, border };

        // expand outer rect
        vec2 expanded_topleft = vec2::max({ 0, 0 }, sub_point(tl, b));
        vec2 expanded_bottomright = vec2::min(window_size(), add_point(br, b));

        selection_hover = selection_hover_t::sel_hover_outside;

        // mouse is in the expanded box?
        if(rect_f(expanded_topleft, expanded_bottomright).contains(pos)) {

            selection_hover = selection_hover_t::sel_hover_inside;    // which is to say zero

            // distances from the edges
            float ld = fabsf(pos.x - tl.x);
            float rd = fabsf(pos.x - br.x);
            float td = fabsf(pos.y - tl.y);
            float bd = fabsf(pos.y - br.y);

            // closest horizontal, vertical edge distances
            float hd = std::min(ld, rd);
            float vd = std::min(td, bd);

            if(vd < border) {
                selection_hover |= (td < bd) ? sel_hover_top : sel_hover_bottom;
            }
            if(hd < border) {
                selection_hover |= (ld < rd) ? sel_hover_left : sel_hover_right;
            }
            set_mouse_cursor(sel_hover_cursors[selection_hover].get_hcursor());

        } else {
            set_mouse_cursor(null);
        }
    }

    //////////////////////////////////////////////////////////////////////
    // WM_[L/M/R]BUTTONDOWN]

    void on_mouse_button_down(POINT pos, mouse_button_t button)
    {
        assert(button < btn_count);

        mouse_click_timestamp[button] = GetTickCount64();
        mouse_click[button] = pos;
        mouse_pos[button] = pos;
        memset(mouse_offset, 0, sizeof(mouse_offset));

        set_mouse_button(button);

        if(button == settings.select_button) {

            bool renew_selection{ false };

            if(select_active && selection_hover != sel_hover_outside) {

                vec2 tl = vec2::min(select_anchor, select_current);
                vec2 br = vec2::max(select_anchor, select_current);

                if(selection_hover == sel_hover_topleft || selection_hover == sel_hover_topright ||
                   selection_hover == sel_hover_bottomleft || selection_hover == sel_hover_bottomright) {

                    select_current = clamp_to_texture(screen_to_texture_pos(pos));
                    grabbing_selection = false;
                    renew_selection = true;

                    if((selection_hover & sel_hover_left) != 0) {
                        select_anchor.x = br.x;
                    } else {
                        select_anchor.x = tl.x;
                    }
                    if((selection_hover & sel_hover_top) != 0) {
                        select_anchor.y = br.y;
                    } else {
                        select_anchor.y = tl.y;
                    }
                } else {
                    grabbing_selection = true;
                    drag_select_pos = vec2::floor(screen_to_texture_pos(pos));
                }
            }

            if(!renew_selection && !grabbing_selection && image_texture.Get() != null) {

                select_anchor = clamp_to_texture(screen_to_texture_pos(pos));
                select_current = select_anchor;
                select_active = false;
            }

        } else if(button == settings.zoom_button && !popup_menu_active) {

            hide_cursor();
        }
    }

    //////////////////////////////////////////////////////////////////////
    // WM_[L/M/R]BUTTONUP]

    void on_mouse_button_up(POINT pos, uint button)
    {
        mouse_button_t btn = static_cast<mouse_button_t>(button);
        clear_mouse_button(btn);

        // if RMB released within double-click time and haven't
        // moved it much since they pressed it, show popup menu

        if(btn == settings.menu_button) {

            uint64 since = GetTickCount64() - mouse_click_timestamp[settings.menu_button];

            if(since < static_cast<uint64>(GetDoubleClickTime())) {

                uint hover_high;
                uint hover_wide;

                SystemParametersInfo(SPI_GETMOUSEHOVERHEIGHT, 0, &hover_high, 0);
                SystemParametersInfo(SPI_GETMOUSEHOVERWIDTH, 0, &hover_wide, 0);

                POINT const &click_pos = mouse_click[settings.menu_button];

                uint x_distance = std::abs(click_pos.x - pos.x);
                uint y_distance = std::abs(click_pos.y - pos.y);

                if(x_distance < hover_wide && y_distance < hover_high) {

                    HMENU menu = LoadMenu(app::instance, MAKEINTRESOURCE(IDR_MENU_POPUP));
                    DEFER(DestroyMenu(menu));
                    HMENU popup_menu = GetSubMenu(menu, 0);
                    POINT screen_pos{ click_pos.x, click_pos.y };
                    ClientToScreen(window, &screen_pos);

                    setup_menu_accelerators(popup_menu);

                    // insert recent files into the recent files menu entry

                    bool got_recent_files{ true };
                    if(FAILED(recent_files::get_files(recent_files_list))) {
                        recent_files_list.clear();
                        recent_files_list.push_back(std::format(L"{}", localize(IDS_SCANNING_RECENT_FILES)));
                        got_recent_files = false;
                    }

                    MENUITEMINFOW dummy_info;
                    mem_clear(&dummy_info);
                    dummy_info.cbSize = sizeof(dummy_info);
                    dummy_info.fMask = MIIM_ID;
                    if(GetMenuItemInfoW(menu, ID_RECENT_DUMMY, MF_BYCOMMAND, &dummy_info) == 0) {
                        log_win32_error(L"GetMenuItemInfoW");
                    } else if(!recent_files_list.empty()) {
                        uint index = ID_RECENT_FILE_00;
                        MENUITEMINFOW recent_info;
                        mem_clear(&recent_info);
                        recent_info.cbSize = sizeof(recent_info);
                        recent_info.fMask = MIIM_ID | MIIM_STRING | MIIM_DATA;
                        recent_info.fType = MFT_STRING;
                        for(auto &f : recent_files_list) {
                            recent_info.wID = index;
                            recent_info.cch = static_cast<uint>(f.size());
                            recent_info.dwTypeData = f.data();
                            InsertMenuItemW(menu, dummy_info.wID, MF_BYCOMMAND, &recent_info);

                            if(!got_recent_files) {
                                EnableMenuItem(menu, index, MF_BYCOMMAND | MF_GRAYED);
                            }
                            index += 1;
                        }
                        DeleteMenu(menu, ID_RECENT_DUMMY, MF_BYCOMMAND);
                    }

                    restore_cursor();
                    popup_menu_active = true;
                    TrackPopupMenu(popup_menu, TPM_RIGHTBUTTON, screen_pos.x, screen_pos.y, 0, window, null);
                    clear_message();
                    timer_resync = true;
                    popup_menu_active = false;
                }
            }
        }

        if(btn == settings.zoom_button) {

            restore_cursor();
            clear_mouse_button(settings.drag_button);    // in case they pressed the drag button while zooming

        } else if(btn == settings.select_button) {

            selecting = false;
            if(grabbing_selection) {
                clear_selection();
            } else {

                drag_selection = false;
                grabbing_selection = false;

                // when selection is finalized, select_anchor is top left, select_current is bottom right
                normalize_selection();
            }
        }
    }

    //////////////////////////////////////////////////////////////////////
    // set max zoom to 1/10th of monitor largest dimension

    void set_max_zoom(RECT const *r)
    {
        HMONITOR m = MonitorFromPoint(rect_midpoint(*r), MONITOR_DEFAULTTOPRIMARY);
        if(m != null) {
            MONITORINFO mi;
            mi.cbSize = sizeof(mi);
            if(GetMonitorInfo(m, &mi)) {
                long w = rect_width(mi.rcMonitor);
                long h = rect_height(mi.rcMonitor);
                long dimension = std::max(w, h);
                max_zoom = floor(dimension / 10.0f);
                LOG_DEBUG(L"max_zoom set to {} (monitor is {}x{})", max_zoom, w, h);
            }
        }
    }

    //////////////////////////////////////////////////////////////////////
    // zoom in or out, focusing on a point

    // delta is percent of current size (fractional: precision touchpads send small wheel deltas)
    void do_zoom(POINT pos, float delta)
    {
        if(texture_width <= 0 || texture_height <= 0 || current_rect.w <= 0.0f || current_rect.h <= 0.0f) {
            return;
        }

        // get normalized position
        float px = (pos.x - current_rect.x) / current_rect.w;
        float py = (pos.y - current_rect.y) / current_rect.h;

        // largest axis dimension
        float max_dim = (float)std::max(texture_width, texture_height);

        // clamp to max zoom
        float max_w = max_zoom * texture_width;
        float max_h = max_zoom * texture_height;

        // clamp so it can't go smaller than 'min_zoom' pixels in largest axis
        float min_w = min_zoom * texture_width / max_dim;
        float min_h = min_zoom * texture_height / max_dim;

        // delta to add to width, height to get new zoom
        float dx = current_rect.w * 0.01f * delta;
        float dy = current_rect.h * 0.01f * delta;

        // new width, height
        float nw = current_rect.w + dx;
        float nh = current_rect.h + dy;

        // clamp to max
        if(nw > max_w || nh > max_h) {
            dx = max_w - current_rect.w;
            dy = max_h - current_rect.h;
        }

        // clamp to min
        if(nw < min_w || nh < min_h) {
            dx = min_w - current_rect.w;
            dy = min_h - current_rect.h;
        }

        current_rect.w += dx;
        current_rect.h += dy;
        current_rect.x -= px * dx;
        current_rect.y -= py * dy;

        target_rect = current_rect;

        has_been_zoomed_or_dragged = true;
    }

    //////////////////////////////////////////////////////////////////////
    // zoom to the selection allowing for labels

    void zoom_to_selection()
    {
        if(!select_active) {
            reset_zoom(zoom_mode_t::fit_to_window);
            return;
        }

        // this is bogus
        // first calculate a zoom for just the selection
        // then adjust to count for the labels which gives
        // a close but slightly off result.
        // the right way would be to work out the
        // size including the labels first time
        // but I can't be arsed

        auto calc_target = [&](vec2 const &sa, vec2 const &sc) -> rect_f {
            float w = fabsf(sc.x - sa.x) + 1;
            float h = fabsf(sc.y - sa.y) + 1;
            float mx = (sa.x + sc.x) / 2 + 0.5f;
            float my = (sa.y + sc.y) / 2 + 0.5f;
            float ws = window_width / w;
            float hs = window_height / h;
            float s = std::min(max_zoom, std::min(ws, hs));
            return rect_f{
                window_width / 2 - mx * s, window_height / 2 - my * s, texture_width * s, texture_height * s
            };
        };

        vec2 tl = vec2::min(select_anchor, select_current);
        vec2 br = vec2::max(select_anchor, select_current);

        rect_f new_target = calc_target(tl, br);

        float scale = texture_width / new_target.w;

        vec2 extra{ dpi_scale(small_label_size.x * 2 + 12.0f) * scale,
                    dpi_scale(small_label_size.y * 2 + 6.0f) * scale };

        // still wrong after 2nd calc_target but less wrong enough
        target_rect = calc_target(sub_point(tl, extra), add_point(extra, br));

        has_been_zoomed_or_dragged = true;
    }

    //////////////////////////////////////////////////////////////////////
    // center the image in the window

    void center_in_window()
    {
        if(current_file == null) {
            return;
        }
        target_rect.x = (window_width - target_rect.w) / 2.0f;
        target_rect.y = (window_height - target_rect.h) / 2.0f;
    }

    //////////////////////////////////////////////////////////////////////
    // crop the image to the selection

    HRESULT crop_to_selection()
    {
        if(!select_active || current_file == null) {
            return E_NOT_VALID_STATE;
        }

        image::pixel_mapping m;
        CHK_HR(selection_mapping(m));

        uint width = m.width;
        uint height = m.height;
        uint64 pitch = 4llu * width;

        // copy it first: the current image may be the one it's going into
        std::vector<byte> pixels;
        CHK_HR(resize_buffer(pixels, pitch * height));
        image::copy_mapped(current_file->img, m, 0, 0, width, height, pixels.data(), pitch);

        image::image_file cropped;

        cropped.is_clipboard = true;
        cropped.pixels = std::move(pixels);
        cropped.filename = localize(IDS_CROPPED_FILENAME);
        cropped.hresult = S_OK;
        cropped.index = -1;
        cropped.is_cache_load = true;
        cropped.view_count = 0;
        cropped.orientation_pending = false;
        cropped.exif_orientation = 1;
        cropped.source_width = width;
        cropped.source_height = height;
        cropped.downscaled_on_load = false;

        cropped.img.pixels = cropped.pixels.data();
        cropped.img.width = width;
        cropped.img.height = height;
        cropped.img.row_pitch = static_cast<uint>(pitch);
        cropped.img.has_alpha = current_file->img.has_alpha;

        CHK_HR(image::make_overview(&cropped));

        big_tiles.clear();
        requested_file = null;

        clipboard_image_file = std::move(cropped);
        clipboard_image_file.img.pixels = clipboard_image_file.pixels.data();
        clipboard_image_file.overview.pixels =
            clipboard_image_file.overview_pixels.empty() ? null : clipboard_image_file.overview_pixels.data();

        clear_selection();

        return show_image(&clipboard_image_file);
    }

    //////////////////////////////////////////////////////////////////////
    // draw some text with a box round it

    HRESULT draw_string(std::wstring const &text,
                        IDWriteTextFormat *format,
                        vec2 pos,
                        vec2 pivot,
                        float opacity,
                        float corner_radius,
                        float padding)
    {
        // pos is in physical pixels; corner_radius and padding are in DIPs (D2D scales by render target DPI)
        pos.x = dpi_unscale(pos.x);
        pos.y = dpi_unscale(pos.y);

        ComPtr<IDWriteTextLayout> text_layout;

        // This sucks that you have to create and destroy a com object to draw a text string

        CHK_HR(dwrite_factory->CreateTextLayout(text.c_str(),
                                                (UINT32)text.size(),
                                                format,
                                                std::max(1.0f, dpi_unscale(static_cast<float>(window_width) * 2)),
                                                std::max(1.0f, dpi_unscale(static_cast<float>(window_height) * 2)),
                                                &text_layout));

        // work out baseline as a fraction of the height
        // scale the outline box a bit

        DWRITE_TEXT_METRICS m;
        CHK_HR(text_layout->GetMetrics(&m));

        float w = m.width;
        float h = m.height;
        float r = std::min(h / 3, corner_radius);
        float text_outline_width = 1.0f;
        D2D1_POINT_2F text_pos{ pos.x - (w * pivot.x), pos.y - (h * pivot.y) };

        D2D1_ROUNDED_RECT rr;
        rr.rect = D2D1_RECT_F{ text_pos.x - padding * 2,
                               text_pos.y - padding * 0.5f,
                               text_pos.x + w + padding * 2,
                               text_pos.y + h + padding * 0.5f };
        rr.radiusX = r;
        rr.radiusY = r;

        text_fg_brush->SetOpacity(opacity);
        text_bg_brush->SetOpacity(opacity);
        text_outline_brush->SetOpacity(opacity);

        d2d_render_target->FillRoundedRectangle(rr, text_bg_brush.Get());

        d2d_render_target->DrawRoundedRectangle(rr, text_outline_brush.Get(), text_outline_width);

        d2d_render_target->DrawTextLayout(text_pos, text_layout.Get(), text_fg_brush.Get());

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // sample the pixel under the current mouse cursor (returns RGBA hex text)

    bool sample_cursor_pixel(vec2 &display_pos, std::wstring &out_rgba_text)
    {
        if(current_file == null || !current_file->is_decoded() || texture_width <= 0 || texture_height <= 0) {
            return false;
        }
        vec2 p = clamp_to_texture(vec2::floor(screen_to_texture_pos(cur_mouse_pos)));
        display_pos = p;

        vec2 ts = sub_point(texture_size(), { 1, 1 });

        bool fh = flip_horiz;
        bool fv = flip_vert;

        if(rotation == rotate_90 || rotation == rotate_270) {
            std::swap(fh, fv);
        }

        vec2 texel_pos = p;

        if(fh) {
            texel_pos.x = ts.x - texel_pos.x;
        }

        if(fv) {
            texel_pos.y = ts.y - texel_pos.y;
        }

        texel_pos = vec2::rotate(ts, texel_pos, rotation);

        byte const *pixel{ null };
        if(SUCCEEDED(current_file->img.get_pixel(static_cast<uint>(texel_pos.x), static_cast<uint>(texel_pos.y), pixel)) &&
           pixel != null) {
            // pixels are BGRA, show as RGBA
            out_rgba_text = std::format(L"{:02X}{:02X}{:02X}{:02X}", pixel[2], pixel[1], pixel[0], pixel[3]);
            return true;
        }
        out_rgba_text = L"????????";
        return false;
    }

    //////////////////////////////////////////////////////////////////////
    // draw text overlays after drawing the image

    HRESULT draw_text_overlays()
    {
        d2d_render_target->BeginDraw();

        if(crosshairs_active) {

            vec2 p{};
            (void)sample_cursor_pixel(p, rgb_pixel_text);

            vec2 half_texel = mul_point(texel_size(), { 0.5f, 0.5f });
            vec2 screen_pos = add_point(texture_to_screen_pos(p), half_texel);

            vec2 draw_pos = add_point(screen_pos, { -dpi_scale(label_pad * 4), -dpi_scale(label_pad * 2) });

            std::wstring text{ std::format(L"{},{}", p.x, p.y) };
            draw_string(text, label_format.Get(), draw_pos, { 1, 1 }, 1.0f, label_pad, label_pad);

            draw_pos = add_point(screen_pos, { dpi_scale(label_pad * 4), -dpi_scale(label_pad * 2) });

            draw_string(rgb_pixel_text, label_format.Get(), draw_pos, { 0, 1 }, 1.0f, label_pad, label_pad);
        }

        if(select_active) {

            vec2 select_tl = vec2::min(select_anchor, select_current);
            vec2 select_br = vec2::max(select_anchor, select_current);

            vec2 offset{ dpi_scale(18.0f), dpi_scale(12.0f) };
            vec2 s_tl = sub_point(texture_to_screen_pos_unclamped(select_tl), offset);
            vec2 s_br = add_point(texture_to_screen_pos_unclamped({ select_br.x + 1, select_br.y + 1 }), offset);
            draw_string(std::format(L"{},{}", (int)select_tl.x, (int)select_tl.y),
                        label_format.Get(),
                        s_tl,
                        { 1, 1 },
                        1.0f,
                        2,
                        2);
            float sw = floor(select_br.x) - floorf(select_tl.x) + 1;
            float sh = floorf(select_br.y) - floorf(select_tl.y) + 1;
            draw_string(std::format(L"{}x{}", sw, sh), label_format.Get(), s_br, { 0, 0 }, 1.0f, 2, 2);
        }

        if(!current_message.empty()) {

            float elapsed = static_cast<float>(message_elapsed_seconds());

            float message_alpha{ 0 };

            if(message_fade_time == 0) {

                message_alpha = 1.0f;

            } else if(elapsed < message_fade_time) {

                message_alpha = elapsed / std::max(0.1f, static_cast<float>(message_fade_time));

                message_alpha = 1 - powf(message_alpha, 16);
            } else {
                current_message.clear();
            }

            if(message_alpha > 0.0f) {

                vec2 pos{ dpi_scale(16.0f), window_height - dpi_scale(12.0f) };

                draw_string(std::format(L"{}", current_message),
                            banner_format.Get(),
                            pos,
                            { 0.0f, 1.0f },
                            message_alpha,
                            3.0f,
                            3.0f);
            }
        }

        CHK_HR(d2d_render_target->EndDraw());

        return S_OK;
    }

#if IMAGEVIEW_AUTOMATION

    //////////////////////////////////////////////////////////////////////
    // automation: if capture_path is set, render() saves the back buffer
    // (after drawing, before Present) to it as a PNG

    std::wstring capture_path;
    HRESULT capture_hr{ S_OK };

    HRESULT capture_back_buffer(std::wstring const &path)
    {
        ComPtr<ID3D11Texture2D> back_buffer;
        CHK_HR(swap_chain->GetBuffer(0, IID_PPV_ARGS(back_buffer.GetAddressOf())));

        D3D11_TEXTURE2D_DESC desc;
        back_buffer->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;

        ComPtr<ID3D11Texture2D> staging;
        CHK_HR(d3d_device->CreateTexture2D(&desc, null, staging.GetAddressOf()));

        d3d_context->CopyResource(staging.Get(), back_buffer.Get());

        D3D11_MAPPED_SUBRESOURCE mapped{};
        CHK_HR(d3d_context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));

        uint pitch = desc.Width * 4;
        std::vector<byte> pixels(static_cast<size_t>(pitch) * desc.Height);
        for(uint y = 0; y < desc.Height; ++y) {
            byte const *src = reinterpret_cast<byte const *>(mapped.pData) + static_cast<size_t>(mapped.RowPitch) * y;
            byte *dst = pixels.data() + static_cast<size_t>(pitch) * y;
            memcpy(dst, src, pitch);
            for(uint x = 0; x < desc.Width; ++x) {
                dst[x * 4 + 3] = 0xff;    // back buffer alpha is meaningless, make it opaque
            }
        }
        d3d_context->Unmap(staging.Get(), 0);

        image::image_t shot{ pixels.data(), desc.Width, desc.Height, pitch };
        return image::save(path, shot, image::pixel_mapping::identity(desc.Width, desc.Height));
    }

#endif

    //////////////////////////////////////////////////////////////////////
    // render a frame

    HRESULT render()
    {
        // still trying to get a device back after losing it?

        if(device_retry_pending) {
            if(GetTickCount64() < device_retry_after_ms) {
                return S_OK;
            }
            CHK_HR(recover_from_device_lost(E_PENDING));
            if(device_retry_pending) {
                return S_OK;
            }
        }

        // create d3d stuff if necessary

        if(d3d_device.Get() == null) {
            CHK_HR(create_device());
        }

        if(rendertarget_view.Get() == null) {
            CHK_HR(create_resources());
        }

        if(device_retry_pending || d3d_context.Get() == null || rendertarget_view.Get() == null) {
            return S_OK;
        }

        // setup rendertarget and viewport

        d3d_context->OMSetRenderTargets(1, rendertarget_view.GetAddressOf(), null);

        CD3D11_VIEWPORT viewport(0.0f, 0.0f, static_cast<float>(window_width), static_cast<float>(window_height));

        d3d_context->RSSetViewports(1, &viewport);

        // clear screen

        vec4 border_color = color_from_uint32(settings.border_color);
        d3d_context->ClearRenderTargetView(rendertarget_view.Get(), reinterpret_cast<float *>(&border_color));

        // all the image related stuff

        if(image_texture.Get() != null) {

            // draw texture with optional checkerboard background

            // setup UV transform based on flip/rotate

            shader.texture_transform = get_texture_transform();

            // setup checkerboard or background color

            vec4 g1;
            vec4 g2;

            if(!settings.checkerboard_enabled) {

                g1 = color_from_uint32(settings.background_color);
                g2 = g1;

            } else {

                g1 = color_from_uint32(settings.grid_color_1);
                g2 = color_from_uint32(settings.grid_color_2);

                // setup checkerboard offset

                shader.checkerboard_offset = { 0, 0 };

                if(!settings.fixed_checkerboard) {

                    shader.checkerboard_offset = { -current_rect.x, -current_rect.y };
                }

                // setup checkerboard size

                uint gs = settings.grid_size * (1 << settings.grid_multiplier);
                shader.check_strip_size = 1.0f / std::max(4u, gs);
            }

            shader.colors[0] = g1;
            shader.colors[1] = g2;
            shader.colors[2] = g2;
            shader.colors[3] = g1;

            // draw the image

            d3d_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

            d3d_context->VSSetConstantBuffers(0, 1, constant_buffer.GetAddressOf());
            d3d_context->VSSetShader(vertex_shader.Get(), null, 0);

            d3d_context->PSSetConstantBuffers(0, 1, constant_buffer.GetAddressOf());
            d3d_context->PSSetShader(texture_shader.Get(), null, 0);
            d3d_context->PSSetShaderResources(0, 1, image_texture_view.GetAddressOf());
            d3d_context->PSSetSamplers(0, 1, sampler_state.GetAddressOf());

            d3d_context->RSSetState(rasterizer_state.Get());

            d3d_context->OMSetBlendState(null, null, 0xffffffff);

            // clamp draw rectangle to whole screen pixels

            rect_f r = current_rect;
            r.x = std::floor(r.x);
            r.y = std::floor(r.y);
            r.w = std::floor(r.w);
            r.h = std::floor(r.h);

            auto check_draw = [](HRESULT draw_hr) -> HRESULT {
                if(is_device_lost(draw_hr)) {
                    return recover_from_device_lost(draw_hr);
                }
                return draw_hr;
            };

            HRESULT draw_hr = draw_rectangle(r, viewport);
            if(is_device_lost(draw_hr)) {
                return recover_from_device_lost(draw_hr);
            }
            CHK_HR(draw_hr);

            // full resolution tiles over the overview if the image is too big for one texture

            tiles::view_t tile_view;
            tile_view.image_rect = r;
            tile_view.viewport_width = viewport.Width;
            tile_view.viewport_height = viewport.Height;
            tile_view.texture_transform = shader.texture_transform;
            tile_view.rotated = rotation == rotate_90 || rotation == rotate_270;

            HRESULT tile_hr = big_tiles.update(d3d_device.Get(), d3d_context.Get(), tile_view, tile_draw_list);
            if(is_device_lost(tile_hr)) {
                return recover_from_device_lost(tile_hr);
            }
            CHK_HR(tile_hr);

            if(!tile_draw_list.empty()) {
                matrix image_transform = shader.texture_transform;
                for(auto const &item : tile_draw_list) {
                    shader.texture_transform = item.texture_transform;
                    d3d_context->PSSetShaderResources(0, 1, &item.srv);
                    HRESULT item_hr = draw_rectangle(item.screen_rect, viewport);
                    if(is_device_lost(item_hr)) {
                        return recover_from_device_lost(item_hr);
                    }
                    CHK_HR(item_hr);
                }
                shader.texture_transform = image_transform;
                d3d_context->PSSetShaderResources(0, 1, image_texture_view.GetAddressOf());
            }

            // draw selection overlay and selection outline

            uint32 select_color = settings.select_fill_color;
            bool draw_selection = select_active;

            vec2 tl = vec2::min(select_anchor, select_current);
            vec2 br = vec2::max(select_anchor, select_current);

            if(!select_active) {
                tl = vec2{ 0, 0 };
                br = sub_point(texture_size(), { 1.0f, 1.0f });
                select_color = 0x00000000;
            }

            double const select_flash_time = settings.copy_flash_time / 10.0;

            if(copy_flashing) {

                copy_flash_timer.update();
                double since = copy_flash_timer.wall_time();

                if(select_flash_time > 0.0 && since <= select_flash_time) {

                    draw_selection = true;
                    int lerp = static_cast<int>((since / select_flash_time) * 255.0);
                    select_color = color_lerp(settings.copy_flash_color, select_color, lerp);

                } else {

                    copy_flashing = false;
                }
            }

            if(draw_selection) {

                // first the solid rectangle selection overlay

                d3d_context->PSSetShader(solid_shader.Get(), null, 0);
                d3d_context->OMSetBlendState(blend_state.Get(), null, 0xffffffff);

                br = add_point(br, { 1.0f, 1.0f });

                // TODO (chs): fix the rounding errors which can happen in here

                tl = texture_to_screen_pos_unclamped(tl);
                br = texture_to_screen_pos_unclamped(br);

                shader.colors[0] = color_from_uint32(select_color);

                CHK_HR(check_draw(draw_rectangle({ tl.x, tl.y, br.x - tl.x, br.y - tl.y }, viewport)));
                if(device_retry_pending || d3d_context.Get() == null) {
                    return S_OK;
                }

                if(select_active) {

                    // then the stripey outline

                    d3d_context->PSSetShader(stripe_shader.Get(), null, 0);

                    shader.colors[0] = color_from_uint32(settings.select_outline_color1);
                    shader.colors[1] = color_from_uint32(settings.select_outline_color2);

                    shader.check_strip_size = 1.0f / settings.dash_length;

                    // NOTE: dodgy fix for the stripe-near-zero problem is to add stripe * max(window_width,
                    // window_height) to the frame count so it doesn't wrap near the origin

                    shader.frame = fmodf(settings.dash_anim_speed * frame_count / 10.0f, settings.dash_length * -2.0f) +
                                   settings.dash_length * std::max(window_width, window_height);

                    float bw = static_cast<float>(settings.select_border_width);

                    // top
                    rect_f horiz{ tl.x - bw, tl.y - bw, (br.x - tl.x) + bw * 2.0f, bw };
                    HRESULT hr_outline = draw_rectangle(horiz, viewport);
                    if(is_device_lost(hr_outline)) {
                        return recover_from_device_lost(hr_outline);
                    }
                    CHK_HR(hr_outline);

                    // bottom
                    horiz.y = br.y;
                    hr_outline = draw_rectangle(horiz, viewport);
                    if(is_device_lost(hr_outline)) {
                        return recover_from_device_lost(hr_outline);
                    }
                    CHK_HR(hr_outline);

                    // left
                    rect_f vert{ tl.x - bw, tl.y, bw, br.y - tl.y };
                    hr_outline = draw_rectangle(vert, viewport);
                    if(is_device_lost(hr_outline)) {
                        return recover_from_device_lost(hr_outline);
                    }
                    CHK_HR(hr_outline);

                    // right
                    vert.x = br.x;
                    hr_outline = draw_rectangle(vert, viewport);
                    if(is_device_lost(hr_outline)) {
                        return recover_from_device_lost(hr_outline);
                    }
                    CHK_HR(hr_outline);
                }
            }

            // draw crosshairs

            if(crosshairs_active) {

                d3d_context->PSSetShader(stripe_shader.Get(), null, 0);
                d3d_context->OMSetBlendState(blend_state.Get(), null, 0xffffffff);

                shader.colors[0] = color_from_uint32(settings.crosshair_color1);
                shader.colors[1] = color_from_uint32(settings.crosshair_color2);

                shader.check_strip_size = 1.0f / settings.crosshair_dash_length;

                // NOTE: same dodgy fix for the stripe-near-zero problem

                shader.frame = fmodf(settings.crosshair_dash_anim_speed * frame_count / 10.0f,
                                     settings.crosshair_dash_length * -2.0f) +
                               settings.crosshair_dash_length * std::max(window_width, window_height);

                // get screen position of center of texel under cursor

                vec2 p = clamp_to_texture(screen_to_texture_pos(cur_mouse_pos));
                vec2 c = mul_point(texel_size(), { 0.5f, 0.5f });
                c = add_point(texture_to_screen_pos(p), c);

                float bw = static_cast<float>(settings.crosshair_width);
                float hbw = bw / 2.0f;

                // horizontal across the whole screen
                rect_f horiz{ 0, c.y - hbw, static_cast<float>(window_width), bw };
                HRESULT hr_xhair = draw_rectangle(horiz, viewport);
                if(is_device_lost(hr_xhair)) {
                    return recover_from_device_lost(hr_xhair);
                }
                CHK_HR(hr_xhair);

                // top vertical bit
                rect_f vert{ c.x - hbw, 0, bw, c.y - hbw };
                hr_xhair = draw_rectangle(vert, viewport);
                if(is_device_lost(hr_xhair)) {
                    return recover_from_device_lost(hr_xhair);
                }
                CHK_HR(hr_xhair);

                // bottom vertical bit
                vert.y = c.y + hbw;
                vert.h = window_height - vert.y;
                hr_xhair = draw_rectangle(vert, viewport);
                if(is_device_lost(hr_xhair)) {
                    return recover_from_device_lost(hr_xhair);
                }
                CHK_HR(hr_xhair);
            }
        }

        HRESULT text_hr = draw_text_overlays();
        if(is_device_lost(text_hr)) {
            return recover_from_device_lost(text_hr);
        }

#if IMAGEVIEW_AUTOMATION
        if(!capture_path.empty()) {
            capture_hr = capture_back_buffer(capture_path);
        }
#endif

        HRESULT hr = swap_chain->Present(1, 0);

#if IMAGEVIEW_AUTOMATION
        if(simulate_device_lost) {
            simulate_device_lost = false;
            hr = DXGI_ERROR_DEVICE_REMOVED;
        }
#endif

        if(is_device_lost(hr)) {
            return recover_from_device_lost(hr);
        }

        CHK_HR(hr);

        present_occluded = hr == DXGI_STATUS_OCCLUDED;

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // does something on screen need updating even if no messages arrive?

    // returns why, or null if nothing is animating

    char const *animating_reason()
    {
        // window is shown after the first image arrives or 1/4 second, whichever comes first
        if(!initial_show_done) {
            return "initial_show";
        }

        // zoom/pan lerp (lerp() snaps when close, so these become exactly equal)
        if(current_rect.x != target_rect.x || current_rect.y != target_rect.y || current_rect.w != target_rect.w ||
           current_rect.h != target_rect.h) {
            return "zoom_pan";
        }

        if(copy_flashing) {
            return "copy_flash";
        }

        // ready tiles are uploaded a few per frame
        if(big_tiles.upload_pending()) {
            return "tile_upload";
        }

        // banner message fading out (+ a little so the last, fully transparent, frame gets drawn)
        if(!current_message.empty() && message_fade_time > 0) {
            if(message_elapsed_seconds() < (message_fade_time + 0.1)) {
                return "message_fade";
            }
            current_message.clear();
        }

        // marching ants
        if((select_active || selecting) && settings.dash_anim_speed != 0) {
            return "selection_ants";
        }

        // crosshairs dashes (and polling the alt key in case it's released while we're not focused)
        if(crosshairs_active) {
            return "crosshairs";
        }

        // settings dialog sections expanding/contracting
        if(settings_ui::is_animating()) {
            return "settings_dialog";
        }

        return null;
    }

    bool is_animating()
    {
        return animating_reason() != null;
    }

    //////////////////////////////////////////////////////////////////////
    // call this repeatedly when there are no windows messages available

    HRESULT update()
    {
        // TODO (chs): allow crosshairs on another key
        crosshairs_active = current_file != null && app_active && (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;

        app_timer.update();

        // after an idle period the elapsed time is meaningless, use a nominal frame time
        float delta_t = timer_resync ? (1.0f / 60.0f) : static_cast<float>(std::min(app_timer.delta(), 0.1));
        timer_resync = false;

        // never overshoot, even if a frame took a long time
        float lerp_factor = std::min(1.0f, 20 * delta_t);

        auto lerp = [=](float &a, float &b) {
            float d = b - a;
            if(fabsf(d) <= 1.0f) {
                a = b;
            } else {
                a += d * lerp_factor;
            }
        };

        // update image position/zoom towards target

        lerp(current_rect.x, target_rect.x);
        lerp(current_rect.y, target_rect.y);
        lerp(current_rect.w, target_rect.w);
        lerp(current_rect.h, target_rect.h);

        // reset mouse to original click position in zoom mode

        if(get_mouse_buttons(settings.zoom_button)) {

            POINT click_pos = mouse_click[settings.zoom_button];
            ClientToScreen(window, &click_pos);
            SetCursorPos(click_pos.x, click_pos.y);
        }

        memset(mouse_offset, 0, sizeof(mouse_offset));

        // delay showing window until file is loaded (or 1/4 second, whichever comes first)

        if(!initial_show_done && frame_count > 0 && (app_timer.wall_time() > 0.25 || image_texture.Get() != null)) {

            initial_show_done = true;

            if(!IsWindowVisible(window)) {

                // don't use saved window placement if it wasn't loaded from saved settings
                // (or its in fullscreen mode)

                if(settings.first_run || settings.fullscreen) {
                    ShowWindow(window, SW_SHOW);
                    settings.first_run = false;
                } else if(!settings.fullscreen) {
                    SetWindowPlacement(window, &settings.window_placement);
                }
            }
        }

        if(rendertarget_view.Get() != null || device_retry_pending) {
            CHK_HR(render());
        }

        settings_ui::update();

        frame_count += 1;

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // if the image was too big to keep at full resolution, saving would lose resolution

    bool confirm_save_downscaled(image::image_file const *f = current_file)
    {
        if(f == null || !f->downscaled_on_load) {
            return true;
        }
        // TODO (chs): localize
        std::wstring msg = std::format(L"This image was too large to keep at full resolution ({}x{}), "
                                       L"it was reduced to {}x{} when loaded.\r\n\r\nSave the reduced image?",
                                       f->source_width,
                                       f->source_height,
                                       f->img.width,
                                       f->img.height);
        return message_box(window, msg, MB_YESNO | MB_ICONQUESTION) == IDYES;
    }

    //////////////////////////////////////////////////////////////////////
    // a file was written: anything cached from it is out of date

    void forget_cached_file(std::wstring const &filename)
    {

        for(auto it = loaded_files.begin(); it != loaded_files.end(); ++it) {
            bool differ = true;
            if(FAILED(file::paths_are_different(it->first, filename, differ)) || differ) {
                continue;
            }
            prefetch_sizes.erase(it->first);
            image::image_file *f = it->second;
            if(f == current_file || f == pinned_save_file) {
                // still showing or saving it, drop it when it isn't needed
                f->stale = true;
            } else {
                LOG_DEBUG(L"Dropping cached {} (saved over)", f->filename);
                cache_in_use -= f->total_size();
                loaded_files.erase(it);
                delete f;
            }
            return;
        }
    }

    //////////////////////////////////////////////////////////////////////
    // save a specific image_file (with a captured flip/rotate mapping)

    HRESULT save_image_file(image::image_file const *f, image::pixel_mapping const &m, std::wstring const &filename)
    {
        if(f == null) {
            return E_NOT_VALID_STATE;
        }
        // where the pixels came from a file (not the clipboard or a crop) copy what metadata we can
        std::vector<byte> const *source = f->bytes.empty() ? null : &f->bytes;

        CHK_HR(image::save(filename, f->img, m, source));

        forget_cached_file(filename);

        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        recent_files::add(filename, now);
        set_message(std::format(L"{} {}", localize(IDS_SAVED_FILE), filename), 5);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // save the current image (with current flip/rotate applied)

    HRESULT save_current_image(std::wstring const &filename)
    {
        if(current_file == null) {
            return E_NOT_VALID_STATE;
        }
        return save_image_file(current_file, display_mapping(), filename);
    }

    //////////////////////////////////////////////////////////////////////
    // send new settings to the settings dialog if it's active...

    void OnCommand(HWND hwnd, int id, HWND hwndCtl, UINT codeNotify)
    {
        switch(id) {

        case ID_VIEW_FULLSCREEN:
            toggle_fullscreen();
            break;

        case ID_PASTE:
            on_paste();
            break;

        case ID_COPY:
            on_copy();
            break;

        case ID_COPY_RGB: {
            vec2 pos{};
            if(current_file != null && sample_cursor_pixel(pos, rgb_pixel_text) &&
               SUCCEEDED(copy_string_to_clipboard(rgb_pixel_text))) {
                set_message(std::format(L"{} {}", localize(IDS_COPIED), rgb_pixel_text), 3);
            }
        } break;

        case ID_ZOOM_RESET:
            reset_zoom(settings.zoom_mode);
            break;

        case ID_ZOOM_CENTER:
            center_in_window();
            break;

        case ID_SELECT_CROP: {
            HRESULT hr = crop_to_selection();
            if(FAILED(hr) && hr != E_NOT_VALID_STATE) {
                set_message(std::format(L"{}: {}", localize(IDS_ERROR), windows_error_message(hr)), 5);
            }
        } break;

        case ID_SELECT_ALL:
            select_all();
            break;

        case ID_SELECT_NONE:
            clear_selection();
            break;

        case ID_VIEW_ALPHA:
            settings.checkerboard_enabled = !settings.checkerboard_enabled;
            settings_ui::new_settings_update();
            break;

        case ID_VIEW_FIXEDGRID:
            settings.fixed_checkerboard = !settings.fixed_checkerboard;
            settings_ui::new_settings_update();
            break;

        case ID_VIEW_GRIDSIZE:
            settings.grid_multiplier = (settings.grid_multiplier + 1) & 7;
            settings_ui::new_settings_update();
            break;

        case ID_VIEW_SETBACKGROUNDCOLOR:
            if(SUCCEEDED(dialog::select_color(
                   window, settings.background_color, localize(IDS_SETTING_NAME_BACKGROUND_COLOR).c_str()))) {
                settings_ui::new_settings_update();
            }
            break;

        case ID_VIEW_SETBORDERCOLOR:
            if(SUCCEEDED(dialog::select_color(
                   window, settings.border_color, localize(IDS_SETTING_NAME_BORDER_COLOR).c_str()))) {
                settings_ui::new_settings_update();
            }
            break;

        case ID_ROTATE_CLOCKWISE:
            rotate(1);
            break;

        case ID_ROTATE_COUNTER_CLOCKWISE:
            rotate(-1);
            break;

        case ID_FLIP_HORIZONTAL:
            flip(flip_horizontal);
            break;

        case ID_FLIP_VERTICAL:
            flip(flip_vertical);
            break;

        case ID_RESET_TRANSFORM:
            reset_transform();
            break;

        case ID_ZOOM_1:
            settings.zoom_mode = zoom_mode_t::one_to_one;
            reset_zoom(settings.zoom_mode);
            settings_ui::new_settings_update();
            break;

        case ID_ZOOM_FIT:
            settings.zoom_mode = zoom_mode_t::fit_to_window;
            reset_zoom(settings.zoom_mode);
            settings_ui::new_settings_update();
            break;

        case ID_ZOOM_SHRINKTOFIT:
            settings.zoom_mode = zoom_mode_t::shrink_to_fit;
            reset_zoom(settings.zoom_mode);
            settings_ui::new_settings_update();
            break;

        case ID_ZOOM_SELECTION:
            zoom_to_selection();
            break;

        case ID_FILE_PREV:
            move_file_cursor(-1);
            break;

        case ID_FILE_NEXT:
            move_file_cursor(1);
            break;

        case ID_FILE_OPEN: {
            std::wstring selected_filename;
            if(SUCCEEDED(dialog::open_file(window, selected_filename))) {
                load_image(selected_filename, true);
            }
        } break;

        case ID_FILE_SAVE: {

            if(current_file != null && pinned_save_file == null) {
                // pin the target image + its display transform so async loads arriving while
                // the modal Save dialog is open cannot swap or evict it mid-save
                image::image_file *target = current_file;
                image::pixel_mapping mapping = display_mapping();
                pinned_save_file = target;
                pinned_save_file_orphaned = false;
                DEFER({
                    image::image_file *to_delete = null;
                    if(pinned_save_file_orphaned && pinned_save_file != &clipboard_image_file) {
                        to_delete = pinned_save_file;
                    }
                    pinned_save_file = null;
                    pinned_save_file_orphaned = false;
                    delete to_delete;
                });

                std::wstring filename;
                if(!target->is_clipboard) {
                    filename = target->filename;
                }
                std::wstring chosen_filename;
                if(SUCCEEDED(dialog::save_file(window, filename, chosen_filename)) &&
                   confirm_save_downscaled(target)) {

                    HRESULT hr = save_image_file(target, mapping, chosen_filename);
                    if(FAILED(hr)) {
                        std::wstring msg = std::format(L"{}\r\n\r\n{}\r\n\r\n{}",
                                                       localize(IDS_CANT_SAVE_FILE),
                                                       chosen_filename,
                                                       windows_error_message(hr));
                        message_box(window, msg, MB_ICONEXCLAMATION);
                    }
                }
            }
        } break;

        case ID_FILE_SETTINGS_EXPLORER:
            settings_ui::show_settings_dialog(window, IDD_DIALOG_SETTINGS_EXPLORER);
            break;

        case ID_FILE_SETTINGS:
            settings_ui::show_settings_dialog(window, IDD_DIALOG_SETTINGS_SETTINGS);
            break;

        case ID_EXIT:
            DestroyWindow(window);
            break;
        }

        if(id >= ID_RECENT_FILE_00 && id <= ID_RECENT_FILE_19) {
            uint index = id - ID_RECENT_FILE_00;
            if(index < recent_files_list.size()) {
                load_image_file(recent_files_list[index]);
            }
        }
    }

    //////////////////////////////////////////////////////////////////////

    void OnGetMinMaxInfo(HWND hwnd, LPMINMAXINFO lpMinMaxInfo)
    {
        lpMinMaxInfo->ptMinTrackSize = { 320, 200 };
    }

    //////////////////////////////////////////////////////////////////////

    LRESULT OnNCCreate(HWND hwnd, LPCREATESTRUCT lpCreateStruct)
    {
        // the default handling sets the window text (and more), do it first
        if(!FORWARD_WM_NCCREATE(hwnd, lpCreateStruct, DefWindowProcW)) {
            return FALSE;
        }

        window = hwnd;

        // if we have a saved windowplacement and we're not in fullscreen mode

        if(!settings.first_run && !settings.fullscreen) {

            if(settings.window_placement.showCmd == SW_SHOWMINIMIZED ||
               settings.window_placement.showCmd == SW_MINIMIZE ||
               settings.window_placement.showCmd == SW_HIDE) {
                settings.window_placement.showCmd =
                    (settings.window_placement.flags & WPF_RESTORETOMAXIMIZED) ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
            }

            // set the window placement but keep the window hidden

            WINDOWPLACEMENT hidden = settings.window_placement;
            hidden.length = sizeof(WINDOWPLACEMENT);
            hidden.flags = 0;
            hidden.showCmd = SW_HIDE;
            SetWindowPlacement(window, &hidden);
        }

        // notify that the window is created

        SetEvent(window_created_event);

        file_dropper.InitializeDragDropHelper(window);

        setup_window_text();
        return TRUE;
    }

    //////////////////////////////////////////////////////////////////////

    void OnClose(HWND hwnd)
    {
        DestroyWindow(hwnd);
    }

    //////////////////////////////////////////////////////////////////////
    // WM_NCCALCSIZE happens before any visual update to the window so resize
    // backbuffer before any drawing to avoid flicker
    //
    // BUT minimize/maximize...

    UINT OnNCCalcSize(HWND hwnd, BOOL fCalcValidRects, NCCALCSIZE_PARAMS *lpcsp)
    {
        FORWARD_WM_NCCALCSIZE(hwnd, fCalcValidRects, lpcsp, DefWindowProcW);

        RECT const &new_client_rect = lpcsp->rgrc[0];

        // if starting window maximized, ignore the first wm_nccalcsize, it's got bogus dimensions

        if(!(frame_count == 0 && !settings.fullscreen && settings.window_placement.showCmd == SW_SHOWMAXIMIZED)) {

            int new_width = rect_width(new_client_rect);
            int new_height = rect_height(new_client_rect);
            WINDOWPLACEMENT wp;
            wp.length = sizeof(wp);
            GetWindowPlacement(window, &wp);

            if(wp.showCmd == SW_SHOWMINIMIZED || wp.showCmd == SW_MINIMIZE) {
                return S_OK;
            }

            window_width = std::max(new_width, 1);
            window_height = std::max(new_height, 1);

            if(FAILED(create_resources())) {
                // Hmmm
            }

            // recenter the 'middle' texel on the new size
            // i.e. the texel in the middle of the window
            // this is ok if [0 <= texel < texture_size]
            // because there will actually be a texel there
            // but not so great otherwise... hmmm
            current_rect.x = window_width / 2.0f - (old_window_width / 2.0f - current_rect.x);
            current_rect.y = window_height / 2.0f - (old_window_height / 2.0f - current_rect.y);

            target_rect = current_rect;

            old_window_width = window_width;
            old_window_height = window_height;

            if(!has_been_zoomed_or_dragged) {
                reset_zoom(last_zoom_mode);
                current_rect = target_rect;
            }
        }
        return 0;
    }

    //////////////////////////////////////////////////////////////////////

    BOOL OnEraseBkgnd(HWND hwnd, HDC hdc)
    {
        return TRUE;
    }

    //////////////////////////////////////////////////////////////////////

    void OnPaint(HWND hwnd)
    {
        PAINTSTRUCT ps;
        (void)BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        if(s_in_sizemove) {
            update();
        }
    }

    //////////////////////////////////////////////////////////////////////
    // in single instance mode, we can get sent a new command line
    // this is how the other instance sends it to us

    void OnCopyData(HWND hwnd, HWND from, PCOPYDATASTRUCT c)
    {
        if(c != null) {

            switch((copydata_t)c->dwData) {

            case copydata_t::commandline: {

                if(s_minimized || IsIconic(hwnd)) {
                    ShowWindow(hwnd, SW_RESTORE);
                }
                SetForegroundWindow(hwnd);
                SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
                SwitchToThisWindow(window, true);

                // must copy the data before returning from this message handler
                if(c->lpData != null && c->cbData >= sizeof(wchar)) {
                    std::wstring cmd_line(reinterpret_cast<wchar const *>(c->lpData), c->cbData / sizeof(wchar));
                    while(!cmd_line.empty() && cmd_line.back() == L'\0') {
                        cmd_line.pop_back();
                    }
                    on_command_line(cmd_line);
                }

            } break;

            default:
                break;
            }
        }
    }

    //////////////////////////////////////////////////////////////////////

    BOOL OnSetCursor(HWND hwnd, HWND hwndCursor, UINT codeHitTest, UINT msg)
    {
        if(codeHitTest == HTCLIENT) {
            SetCursor(current_mouse_cursor);
            return TRUE;
        }
        return FORWARD_WM_SETCURSOR(hwnd, hwndCursor, codeHitTest, msg, DefWindowProcW);
    }

    //////////////////////////////////////////////////////////////////////

    void OnSize(HWND hwnd, UINT state, int cx, int cy)
    {
        if(state == SIZE_MINIMIZED) {
            if(!s_minimized) {
                s_minimized = true;
                s_in_suspend = true;
            }
        } else {
            if(s_minimized) {
                s_minimized = false;
                if(s_in_suspend) {
                    timer_resync = true;
                }
                s_in_suspend = false;
            }
        }
    }

    //////////////////////////////////////////////////////////////////////

    void OnLButtonDown(HWND hwnd, BOOL fDoubleClick, int x, int y, UINT keyFlags)
    {
        on_mouse_button_down({ x, y }, btn_left);
    }

    void OnRButtonDown(HWND hwnd, BOOL fDoubleClick, int x, int y, UINT keyFlags)
    {
        on_mouse_button_down({ x, y }, btn_right);
    }

    void OnMButtonDown(HWND hwnd, BOOL fDoubleClick, int x, int y, UINT keyFlags)
    {
        on_mouse_button_down({ x, y }, btn_middle);
    }

    void OnLButtonUp(HWND hwnd, int x, int y, UINT keyFlags)
    {
        on_mouse_button_up({ x, y }, btn_left);
    }

    void OnRButtonUp(HWND hwnd, int x, int y, UINT keyFlags)
    {
        on_mouse_button_up({ x, y }, btn_right);
    }

    void OnMButtonUp(HWND hwnd, int x, int y, UINT keyFlags)
    {
        on_mouse_button_up({ x, y }, btn_middle);
    }

    //////////////////////////////////////////////////////////////////////

    void OnMouseMove(HWND hwnd, int mx, int my, UINT keyFlags)
    {
        POINT pos{ mx, my };

        if(!get_mouse_buttons(settings.zoom_button)) {
            cur_mouse_pos = pos;
        }

        if(snap_mode == snap_mode_t::axis) {

            switch(snap_axis) {

            case shift_snap_axis_t::none: {
                int xd = cur_mouse_pos.x - shift_mouse_pos.x;
                int yd = cur_mouse_pos.y - shift_mouse_pos.y;
                float distance = sqrtf((float)(xd * xd + yd * yd));
                if(distance > dpi_scale(axis_snap_radius)) {
                    snap_axis = (std::abs(xd) > std::abs(yd)) ? shift_snap_axis_t::y : shift_snap_axis_t::x;
                }
            } break;

            case shift_snap_axis_t::x:
                cur_mouse_pos.x = shift_mouse_pos.x;
                break;
            case shift_snap_axis_t::y:
                cur_mouse_pos.y = shift_mouse_pos.y;
                break;
            }
        }

        for(uint i = btn_min; i < btn_count; ++i) {

            mouse_button_t btn = static_cast<mouse_button_t>(i);

            if(get_mouse_buttons(btn)) {

                mouse_offset[i] = add_point(mouse_offset[i], sub_point(cur_mouse_pos, mouse_pos[i]));
                mouse_pos[i] = cur_mouse_pos;
            }
        }

        if(grabbing_selection) {

            vec2 diff = vec2(sub_point(mouse_click[settings.select_button], pos));
            float len = vec2::length(diff);
            if(len > dpi_scale(settings.select_start_distance)) {
                drag_selection = true;
                grabbing_selection = false;
            }
        }

        if(selecting) {
            vec2 diff = vec2(sub_point(mouse_click[settings.select_button], pos));
            float len = vec2::length(diff);
            if(len > dpi_scale(settings.select_start_distance)) {
                select_active = true;
            }
        }

        if(get_mouse_buttons(settings.drag_button) && !get_mouse_buttons(settings.zoom_button)) {
            current_rect.x += mouse_offset[settings.drag_button].x;
            current_rect.y += mouse_offset[settings.drag_button].y;
            target_rect = current_rect;
            has_been_zoomed_or_dragged = true;
        }

        selecting = get_mouse_buttons(settings.select_button) && image_texture.Get() != null && !grabbing_selection;

        if(selecting && !get_mouse_buttons(settings.zoom_button)) {

            if(drag_selection) {

                vec2 mouse{ cur_mouse_pos };

                // texel mouse is over right now
                vec2 cur_texel_pos = vec2::floor(screen_to_texture_pos(mouse));

                // distance moved in texels since last frame
                vec2 diff = sub_point(cur_texel_pos, drag_select_pos);

                // so, we have a delta, but what to drag?
                // could be a corner, could be an edge, could be the whole selection

                float *x = &select_anchor.x;
                float *y = &select_anchor.y;

                vec2 max = sub_point(texture_size(), { 1, 1 });
                vec2 min{ 0, 0 };

                if(selection_hover == sel_hover_inside) {

                    min = { 0, 0 };
                    vec2 ts = sub_point(texture_size(), { 1, 1 });
                    max = sub_point(ts, selection_size);

                } else {

                    if(selection_hover & sel_hover_left) {

                        x = &select_anchor.x;
                        max.y = min.y = select_anchor.y;
                    } else if(selection_hover & sel_hover_right) {

                        x = &select_current.x;
                        max.y = min.y = select_anchor.y;
                    }

                    if(selection_hover & sel_hover_top) {

                        y = &select_anchor.y;
                        max.x = min.x = select_anchor.x;

                    } else if(selection_hover & sel_hover_bottom) {

                        y = &select_current.y;
                        max.x = min.x = select_anchor.x;
                    }
                }
                // get actual movement
                vec2 old{ *x, *y };

                vec2 np = vec2::clamp(min, add_point(old, diff), max);

                // actual distance moved after clamp
                vec2 delta = sub_point(np, old);

                if(x != null) {
                    *x = np.x;
                }
                if(y != null) {
                    *y = np.y;
                }

                if(selection_hover == sel_hover_inside) {
                    select_current = add_point(select_anchor, selection_size);
                }

                // remember texel coordinate for next frame
                drag_select_pos = add_point(drag_select_pos, delta);

            } else if(image_texture.Get() != null) {

                select_current = clamp_to_texture(screen_to_texture_pos(cur_mouse_pos));

                // force the selection to be square if ctrl is held
                if(snap_mode == snap_mode_t::square) {

                    // selection dimensions
                    vec2 d = sub_point(select_current, select_anchor);

                    // biggest axis
                    float m = std::max(fabsf(d.x), fabsf(d.y));

                    // in the right quadrant
                    vec2 s{ m, m };
                    if(d.x < 0) {
                        s.x = -s.x;
                    }
                    if(d.y < 0) {
                        s.y = -s.y;
                    }

                    // now clamp to texture
                    vec2 n = sub_point(select_anchor, clamp_to_texture(add_point(s, select_anchor)));

                    // and get new clamped dimensions
                    d = sub_point(select_current, select_anchor);

                    // this time snap to the smallest axis
                    m = std::min(fabsf(n.x), fabsf(n.y));

                    // in the right quadrant
                    s = vec2{ m, m };
                    if(d.x < 0) {
                        s.x = -s.x;
                    }
                    if(d.y < 0) {
                        s.y = -s.y;
                    }
                    select_current = add_point(s, select_anchor);
                }
            }
        }

        if(!get_mouse_buttons(settings.select_button) && select_active) {
            check_selection_hover(vec2(POINT{ mx, my }));
        } else if(selection_hover == selection_hover_t::sel_hover_outside) {
            set_mouse_cursor(null);
        }
    }

    //////////////////////////////////////////////////////////////////////

    void OnMouseWheel(HWND hwnd, int xPos, int yPos, int zDelta, UINT fwKeys)
    {
        POINT pos{ xPos, yPos };
        ScreenToClient(hwnd, &pos);
        do_zoom(pos, zDelta * 10.0f / WHEEL_DELTA);
    }

    //////////////////////////////////////////////////////////////////////

    void OnKeyDown(HWND hwnd, UINT vk, BOOL fDown, int cRepeat, UINT flags)
    {
        switch(vk) {

        case VK_SHIFT:
            if((flags & 0x4000) == 0) {
                shift_mouse_pos = cur_mouse_pos;
                snap_mode = snap_mode_t::axis;
                snap_axis = shift_snap_axis_t::none;
            }
            break;

        case VK_CONTROL:
            snap_mode = snap_mode_t::square;
            break;
        }
    }

    //////////////////////////////////////////////////////////////////////

    void OnKeyUp(HWND hwnd, UINT vk, BOOL fDown, int cRepeat, UINT flags)
    {
        switch(vk) {
        case VK_SHIFT: {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(window, &p);
            snap_mode = snap_mode_t::none;
            OnMouseMove(hwnd, p.x, p.y, 0);
        } break;
        case VK_CONTROL:
            snap_mode = snap_mode_t::none;
            break;
        }
    }

    //////////////////////////////////////////////////////////////////////

    //////////////////////////////////////////////////////////////////////
    // lost the mouse (capture taken away, app deactivated) while buttons were down:
    // the button up messages won't arrive, so tidy up as if they had

    void abandon_mouse_buttons()
    {
        if(mouse_grab != 0) {
            LOG_DEBUG(L"Mouse buttons abandoned ({:x})", mouse_grab);
        }
        if(get_mouse_buttons(settings.select_button)) {
            selecting = false;
            drag_selection = false;
            grabbing_selection = false;
            normalize_selection();
        }
        mouse_grab = 0;
        restore_cursor();
    }

    //////////////////////////////////////////////////////////////////////

    void OnActivateApp(HWND hwnd, BOOL fActivate, DWORD dwThreadId)
    {
        app_active = fActivate != FALSE;
        if(fActivate) {
            snap_mode = snap_mode_t::none;
        } else {
            crosshairs_active = false;
            abandon_mouse_buttons();
            if(GetCapture() == window) {
                ReleaseCapture();
            }
        }
    }

    //////////////////////////////////////////////////////////////////////

    void OnDestroy(HWND hwnd)
    {
        automation::on_window_destroyed();

        set_raw_mouse_input(false);

        // tile workers read the current image's pixels
        big_tiles.shutdown();

        // must be revoked before the window goes away
        file_dropper.TerminateDragDropHelper();

        if(!settings.fullscreen) {
            settings.window_placement.length = sizeof(WINDOWPLACEMENT);
            GetWindowPlacement(window, &settings.window_placement);
            if(settings.window_placement.showCmd == SW_SHOWMINIMIZED ||
               settings.window_placement.showCmd == SW_MINIMIZE ||
               settings.window_placement.showCmd == SW_HIDE) {
                settings.window_placement.showCmd =
                    (settings.window_placement.flags & WPF_RESTORETOMAXIMIZED) ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
            }
        }
        MSG m;
        while(PeekMessageW(&m, hwnd, app::WM_NEW_SETTINGS, app::WM_NEW_SETTINGS, PM_REMOVE)) {
            delete reinterpret_cast<settings_t *>(m.lParam);
        }

        PostQuitMessage(0);
    }

    //////////////////////////////////////////////////////////////////////

    DWORD OnMenuChar(HWND hwnd, UINT ch, UINT flags, HMENU hmenu)
    {
        return MAKELRESULT(0, MNC_CLOSE);
    }

    //////////////////////////////////////////////////////////////////////

    void OnDpiChanged(HWND hwnd, UINT xdpi, UINT ydpi, RECT const *new_rect)
    {
        set_max_zoom(new_rect);

        if(!ignore_dpi_for_a_moment) {

            // the window is resized by the same ratio (new_rect), so everything in window pixels scales
            // target_rect too, else an animation in progress heads for where the image was at the old dpi
            float ratio = static_cast<float>(xdpi) / dpi;

            // scale about the window centre: the resize (OnNCCalcSize) then keeps the
            // image's offset from the centre, so the point in the middle stays in the middle
            float cx = window_width / 2.0f;
            float cy = window_height / 2.0f;
            for(rect_f *r : { &current_rect, &target_rect }) {
                r->x = cx - (cx - r->x) * ratio;
                r->y = cy - (cy - r->y) * ratio;
                r->w *= ratio;
                r->h *= ratio;
            }

            dpi = static_cast<float>(xdpi);

            HRESULT hr = create_text_formats();
            if(FAILED(hr)) {
                LOG_ERROR(L"Can't create text formats for dpi {}: {}", xdpi, windows_error_message(hr));
            }

            MoveWindow(window, new_rect->left, new_rect->top, rect_width(*new_rect), rect_height(*new_rect), true);
        }
    }

    //////////////////////////////////////////////////////////////////////

    void OnInput(HWND hwnd, HRAWINPUT input)
    {
        UINT dwSize = sizeof(RAWINPUT);
        BYTE lpb[sizeof(RAWINPUT)]{};
        if(GetRawInputData(input, RID_INPUT, lpb, &dwSize, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) {
            return;
        }
        RAWINPUT *raw = reinterpret_cast<RAWINPUT *>(lpb);
        if(raw->header.dwType == RIM_TYPEMOUSE && (raw->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0 &&
           get_mouse_buttons(settings.zoom_button) && !popup_menu_active) {
            int delta_y = static_cast<int>(raw->data.mouse.lLastY);
            if(delta_y != 0) {
                do_zoom(mouse_click[settings.zoom_button], static_cast<float>(std::clamp(-delta_y, -4, 4)));
                redraw_requested = true;
            }
        }
    }

    //////////////////////////////////////////////////////////////////////

    void OnEnterSizeMove(HWND hwnd)
    {
        s_in_sizemove = true;
    }

    //////////////////////////////////////////////////////////////////////

    void OnExitSizeMove(HWND hwnd)
    {
        s_in_sizemove = false;
    }

    //////////////////////////////////////////////////////////////////////
    // NOTE: new_setting only valid if setting == PBT_POWERSETTINGCHANGE

    UINT OnPowerBroadcast(HWND hwnd, UINT setting, PPOWERBROADCAST_SETTING new_setting)
    {
        switch(setting) {

        case PBT_APMQUERYSUSPEND:
            s_in_suspend = true;
            return TRUE;

        case PBT_APMRESUMESUSPEND:
            if(!s_minimized) {
                if(s_in_suspend) {
                    timer_resync = true;
                }
                s_in_suspend = false;
            }
            return TRUE;
        }
        return FALSE;
    }

    //////////////////////////////////////////////////////////////////////

    void OnShowWindow(HWND hwnd, BOOL fShow, UINT status)
    {
        // first time being shown?
        if(window_show_count == 0) {

            // init max zoom
            RECT wr;
            GetWindowRect(hwnd, &wr);
            set_max_zoom(&wr);

            // and pop the settings app to the explorer page if running elevated
            if(app::is_elevated) {
                PostMessage(hwnd, WM_COMMAND, ID_FILE_SETTINGS_EXPLORER, (LPARAM)hwnd);
            }
        }
        window_show_count += 1;
    }

    //////////////////////////////////////////////////////////////////////

    void OnSysCommand(HWND hwnd, UINT cmd, int x, int y)
    {
        if((cmd & 0xFFF0) != SC_KEYMENU || x > 0) {
            FORWARD_WM_SYSCOMMAND(hwnd, cmd, x, y, DefWindowProcW);
        }
    }

#if IMAGEVIEW_AUTOMATION

    //////////////////////////////////////////////////////////////////////
    // test automation - requests which must run on the UI thread
    // see automation.h, tools/ivctl.py

    namespace automation_ui
    {
        using automation::error_response;
        using automation::json_array;
        using automation::json_object;
        using automation::json_string;
        using automation::ok_response;

        //////////////////////////////////////////////////////////////////////

        struct named_command_t
        {
            wchar_t const *name;
            uint id;
        };

        named_command_t const named_commands[] = {
            { L"next", ID_FILE_NEXT },
            { L"prev", ID_FILE_PREV },
            { L"open", ID_FILE_OPEN },
            { L"save", ID_FILE_SAVE },
            { L"settings", ID_FILE_SETTINGS },
            { L"settings_explorer", ID_FILE_SETTINGS_EXPLORER },
            { L"exit", ID_EXIT },
            { L"copy", ID_COPY },
            { L"copy_rgb", ID_COPY_RGB },
            { L"paste", ID_PASTE },
            { L"select_all", ID_SELECT_ALL },
            { L"select_none", ID_SELECT_NONE },
            { L"crop", ID_SELECT_CROP },
            { L"alpha", ID_VIEW_ALPHA },
            { L"fixed_grid", ID_VIEW_FIXEDGRID },
            { L"grid_size", ID_VIEW_GRIDSIZE },
            { L"fullscreen", ID_VIEW_FULLSCREEN },
            { L"background_color", ID_VIEW_SETBACKGROUNDCOLOR },
            { L"border_color", ID_VIEW_SETBORDERCOLOR },
            { L"rotate_cw", ID_ROTATE_CLOCKWISE },
            { L"rotate_ccw", ID_ROTATE_COUNTER_CLOCKWISE },
            { L"flip_h", ID_FLIP_HORIZONTAL },
            { L"flip_v", ID_FLIP_VERTICAL },
            { L"reset_transform", ID_RESET_TRANSFORM },
            { L"zoom_1", ID_ZOOM_1 },
            { L"zoom_fit", ID_ZOOM_FIT },
            { L"zoom_shrink", ID_ZOOM_SHRINKTOFIT },
            { L"zoom_reset", ID_ZOOM_RESET },
            { L"zoom_center", ID_ZOOM_CENTER },
            { L"zoom_selection", ID_ZOOM_SELECTION },
        };

        //////////////////////////////////////////////////////////////////////

        bool parse_int(std::wstring const &s, int &v)
        {
            wchar_t *end = null;
            long n = wcstol(s.c_str(), &end, 0);
            if(s.empty() || end == s.c_str() || *end != 0) {
                return false;
            }
            v = static_cast<int>(n);
            return true;
        }

        bool parse_float(std::wstring const &s, float &v)
        {
            wchar_t *end = null;
            double n = wcstod(s.c_str(), &end);
            if(s.empty() || end == s.c_str() || *end != 0) {
                return false;
            }
            v = static_cast<float>(n);
            return true;
        }

        //////////////////////////////////////////////////////////////////////

        bool lookup_command(std::wstring const &s, uint &id)
        {
            int n;
            if(parse_int(s, n)) {
                id = static_cast<uint>(n);
                return true;
            }
            for(auto const &c : named_commands) {
                if(_wcsicmp(c.name, s.c_str()) == 0) {
                    id = c.id;
                    return true;
                }
            }
            return false;
        }

        //////////////////////////////////////////////////////////////////////

        bool lookup_key(std::wstring const &s, UINT &vk)
        {
            static const struct
            {
                wchar_t const *name;
                UINT vk;
            } keys[] = {
                { L"left", VK_LEFT },     { L"right", VK_RIGHT },   { L"up", VK_UP },
                { L"down", VK_DOWN },     { L"escape", VK_ESCAPE }, { L"esc", VK_ESCAPE },
                { L"space", VK_SPACE },   { L"enter", VK_RETURN },  { L"return", VK_RETURN },
                { L"tab", VK_TAB },       { L"pageup", VK_PRIOR },  { L"pagedown", VK_NEXT },
                { L"home", VK_HOME },     { L"end", VK_END },       { L"delete", VK_DELETE },
                { L"insert", VK_INSERT }, { L"shift", VK_SHIFT },   { L"ctrl", VK_CONTROL },
                { L"control", VK_CONTROL }, { L"alt", VK_MENU },    { L"backspace", VK_BACK },
            };
            for(auto const &k : keys) {
                if(_wcsicmp(k.name, s.c_str()) == 0) {
                    vk = k.vk;
                    return true;
                }
            }
            if(s.size() == 1 && iswalnum(s[0])) {
                vk = static_cast<UINT>(towupper(s[0]));
                return true;
            }
            if(s.size() >= 2 && (s[0] == L'f' || s[0] == L'F')) {
                int n;
                if(parse_int(s.substr(1), n) && n >= 1 && n <= 24) {
                    vk = static_cast<UINT>(VK_F1 + n - 1);
                    return true;
                }
            }
            if(s.starts_with(L"vk:")) {
                int n;
                if(parse_int(s.substr(3), n)) {
                    vk = static_cast<UINT>(n);
                    return true;
                }
            }
            return false;
        }

        //////////////////////////////////////////////////////////////////////

        bool lookup_button(std::wstring const &s, mouse_button_t &b)
        {
            if(_wcsicmp(s.c_str(), L"left") == 0) {
                b = btn_left;
            } else if(_wcsicmp(s.c_str(), L"middle") == 0) {
                b = btn_middle;
            } else if(_wcsicmp(s.c_str(), L"right") == 0) {
                b = btn_right;
            } else {
                return false;
            }
            return true;
        }

        //////////////////////////////////////////////////////////////////////

        std::string rect_json(rect_f const &r)
        {
            return json_object{}.add("x", r.x).add("y", r.y).add("w", r.w).add("h", r.h).str();
        }

        std::string vec2_json(vec2 const &v)
        {
            return json_object{}.add("x", v.x).add("y", v.y).str();
        }

        std::string image_file_json(image::image_file const *f)
        {
            if(f == null) {
                return "null";
            }
            return json_object{}
                .add("filename", f->filename)
                .add("is_clipboard", f->is_clipboard)
                .add("is_cache_load", f->is_cache_load)
                .add("index", f->index)
                .add("view_count", f->view_count)
                .add("hresult", std::format("0x{:08X}", static_cast<uint32>(f->hresult)))
                .add("decoded", f->is_decoded())
                .add("width", f->img.width)
                .add("height", f->img.height)
                .add("source_width", f->source_width)
                .add("source_height", f->source_height)
                .add("downscaled_on_load", f->downscaled_on_load)
                .add("file_bytes", static_cast<uint64>(f->bytes.size()))
                .add("total_size", static_cast<uint64>(f->total_size()))
                .str();
        }

        //////////////////////////////////////////////////////////////////////

        bool folder_scan_pending()
        {
            return !current_folder.empty() && current_folder_scan == null;
        }

        bool rect_settled()
        {
            auto close = [](float a, float b) { return fabsf(a - b) < 0.5f; };
            return close(current_rect.x, target_rect.x) && close(current_rect.y, target_rect.y) &&
                   close(current_rect.w, target_rect.w) && close(current_rect.h, target_rect.h);
        }

        std::string idle_json()
        {
            bool idle = loading_files.empty() && !folder_scan_pending() && rect_settled() && !copy_flashing &&
                        IsWindowVisible(window) && !device_retry_pending && !big_tiles.loading();
            return ok_response(json_object{}
                                   .add("idle", idle)
                                   .add("loading", static_cast<uint64>(loading_files.size()))
                                   .add("prefetch_queued", thread_pool.queued_work_count())
                                   .add("prefetch_running", thread_pool.running_work_count())
                                   .add("scan_pending", folder_scan_pending())
                                   .add("rect_settled", rect_settled())
                                   .add("copy_flashing", copy_flashing)
                                   .add("visible", IsWindowVisible(window) != FALSE)
                                   .add("animating", is_animating())
                                   .add("animating_reason", animating_reason() ? animating_reason() : "")
                                   .add("redraw_requested", redraw_requested)
                                   .add("present_occluded", present_occluded)
                                   .add("device_retry_pending", device_retry_pending)
                                   .add("tiles_loading", big_tiles.loading()));
        }

        //////////////////////////////////////////////////////////////////////

        std::string state_json()
        {
            RECT wr{};
            GetWindowRect(window, &wr);
            std::wstring title;
            (void)get_window_text(window, title);

            CURSORINFO ci{};
            ci.cbSize = sizeof(ci);
            GetCursorInfo(&ci);

            json_object win;
            win.add("hwnd", std::format("0x{:X}", reinterpret_cast<uintptr_t>(window)))
                .add("title", title)
                .add("visible", IsWindowVisible(window) != FALSE)
                .add("minimized", IsIconic(window) != FALSE)
                .add("maximized", IsZoomed(window) != FALSE)
                .add("foreground", GetForegroundWindow() == window)
                .add("fullscreen", settings.fullscreen)
                .add("client_width", window_width)
                .add("client_height", window_height)
                .add_raw("window_rect",
                         json_object{}
                             .add("left", wr.left)
                             .add("top", wr.top)
                             .add("right", wr.right)
                             .add("bottom", wr.bottom)
                             .str())
                .add("dpi", dpi)
                .add("frame_count", frame_count)
                .add("in_sizemove", s_in_sizemove);

            json_object view;
            view.add("image_width", image_width)
                .add("image_height", image_height)
                .add("texture_width", texture_width)
                .add("texture_height", texture_height)
                .add("actual_texture_width", actual_texture_width)
                .add("actual_texture_height", actual_texture_height)
                .add("display_scale_percent", display_scale_percent())
                .add("has_texture", image_texture.Get() != null)
                .add("rotation_degrees", static_cast<int>(rotation) * 90)
                .add("flip_h", flip_horiz)
                .add("flip_v", flip_vert)
                .add_raw("current_rect", rect_json(current_rect))
                .add_raw("target_rect", rect_json(target_rect))
                .add("zoom", texture_width > 0 ? current_rect.w / texture_width : 0.0f)
                .add("zoom_mode", static_cast<uint32>(settings.zoom_mode))
                .add("last_zoom_mode", static_cast<uint32>(last_zoom_mode))
                .add("has_been_zoomed_or_dragged", has_been_zoomed_or_dragged)
                .add("min_zoom", min_zoom)
                .add("max_zoom", max_zoom);

            json_object sel;
            sel.add("active", select_active)
                .add("selecting", selecting)
                .add("drag_selection", drag_selection)
                .add("grabbing_selection", grabbing_selection)
                .add_raw("anchor", vec2_json(select_anchor))
                .add_raw("current", vec2_json(select_current))
                .add("hover", static_cast<uint32>(selection_hover));

            json_object folder;
            folder.add("current_folder", current_folder)
                .add("scan_pending", folder_scan_pending())
                .add("scan_path", current_folder_scan ? current_folder_scan->path : std::wstring{})
                .add("file_count", current_folder_scan ? static_cast<uint64>(current_folder_scan->files.size()) : 0llu)
                .add("cursor", current_file_cursor);

            std::vector<std::string> loaded;
            for(auto const &f : loaded_files) {
                loaded.push_back(json_object{}
                                     .add("filename", f.first)
                                     .add("index", f.second->index)
                                     .add("total_size", static_cast<uint64>(f.second->total_size()))
                                     .str());
            }
            std::vector<std::string> loading;
            for(auto const &f : loading_files) {
                loading.push_back(json_object{}
                                      .add("filename", f.first)
                                      .add("is_cache_load", f.second->is_cache_load)
                                      .str());
            }

            // the app's recent list (Explorer's Recent isn't touched under automation)
            std::vector<std::string> recent;
            {
                std::vector<std::wstring> recent_names;
                if(SUCCEEDED(recent_files::get_files(recent_names))) {
                    for(auto const &name : recent_names) {
                        recent.push_back(json_string(name));
                    }
                }
            }

            json_object cache;
            cache.add("in_use_bytes", cache_in_use)
                .add_raw("recent", json_array(recent))
                .add("recent_pending", recent_pending)
                .add("size_mb", settings.cache_size_mb)
                .add_raw("loaded", json_array(loaded))
                .add_raw("loading", json_array(loading))
                .add_raw("requested_file", requested_file ? json_string(requested_file->filename) : "null");

            double message_age = current_message.empty() ? 0.0 : message_elapsed_seconds();
            json_object msg;
            msg.add("text", current_message).add("fade_time", message_fade_time).add("age_s", message_age);

            json_object input;
            input.add("mouse_grab", mouse_grab)
                .add("capture_is_main_window", GetCapture() == window)
                .add("crosshairs_active", crosshairs_active)
                .add("snap_mode", static_cast<int>(snap_mode))
                .add("popup_menu_active", popup_menu_active)
                .add("cursor_showing", (ci.flags & CURSOR_SHOWING) != 0)
                .add("cursor_display_count", cursor_display_count())
                .add_raw("cursor_pos", json_object{}.add("x", cur_mouse_pos.x).add("y", cur_mouse_pos.y).str());

            json_object d3d;
            d3d.add("device", d3d_device.Get() != null)
                .add("swap_chain", swap_chain.Get() != null)
                .add("rendertarget", rendertarget_view.Get() != null);
            if(d3d_device.Get() != null) {
                d3d.add("device_removed_reason",
                        std::format("0x{:08X}", static_cast<uint32>(d3d_device->GetDeviceRemovedReason())));
            }

            return ok_response(json_object{}
                                   .add_raw("window", win.str())
                                   .add_raw("current_file", image_file_json(current_file))
                                   .add_raw("tiles", [&]() {
                    tiles::stats_t t = big_tiles.stats();
                    return json_object{}
                        .add("level", t.level)
                        .add("visible", t.visible)
                        .add("visible_resident", t.visible_resident)
                        .add("resident", t.resident)
                        .add("queued", t.queued)
                        .add("in_flight", t.in_flight)
                        .add("ready", t.ready)
                        .add("drawn", t.drawn)
                        .add("vram_bytes", t.vram_bytes)
                        .add("vram_budget", t.vram_budget)
                        .add("uploads", t.uploads)
                        .add("evictions", t.evictions)
                        .add("discarded", t.discarded)
                        .add("loading", big_tiles.loading())
                        .str();
                }())
                .add_raw("view", view.str())
                                   .add_raw("selection", sel.str())
                                   .add_raw("folder", folder.str())
                                   .add_raw("cache", cache.str())
                                   .add_raw("message", msg.str())
                                   .add_raw("input", input.str())
                                   .add("copy_flashing", copy_flashing)
                                   .add_raw("d3d", d3d.str())
                                   .add("files_loaded", files_loaded));
        }

        //////////////////////////////////////////////////////////////////////

        LPARAM client_lparam(int x, int y)
        {
            return MAKELPARAM(static_cast<WORD>(static_cast<short>(x)), static_cast<WORD>(static_cast<short>(y)));
        }

        WPARAM mouse_key_state()
        {
            WPARAM w = 0;
            if(get_mouse_buttons(btn_left)) {
                w |= MK_LBUTTON;
            }
            if(get_mouse_buttons(btn_middle)) {
                w |= MK_MBUTTON;
            }
            if(get_mouse_buttons(btn_right)) {
                w |= MK_RBUTTON;
            }
            return w;
        }

        void send_mouse(UINT msg, int x, int y)
        {
            SendMessageW(window, msg, mouse_key_state(), client_lparam(x, y));
        }

        UINT button_down_msg(mouse_button_t b)
        {
            return b == btn_left ? WM_LBUTTONDOWN : (b == btn_middle ? WM_MBUTTONDOWN : WM_RBUTTONDOWN);
        }

        UINT button_up_msg(mouse_button_t b)
        {
            return b == btn_left ? WM_LBUTTONUP : (b == btn_middle ? WM_MBUTTONUP : WM_RBUTTONUP);
        }

        //////////////////////////////////////////////////////////////////////
        // press a key: if it matches an accelerator, send that WM_COMMAND (like
        // TranslateAccelerator would), else send WM_KEYDOWN/WM_KEYUP

        //////////////////////////////////////////////////////////////////////
        // which window has the keyboard focus (on this thread)

        json_object focus_info()
        {
            HWND f = GetFocus();
            json_object o;
            if(f == null) {
                return o.add("focus", false);
            }
            wchar class_name[64]{};
            GetClassNameW(f, class_name, _countof(class_name));
            wchar text[128]{};
            GetWindowTextW(f, text, _countof(text));
            // if it's a control in a setting row, the row's label is more useful
            std::wstring label;
            HWND parent = GetParent(f);
            if(parent != null) {
                HWND name = GetDlgItem(parent, IDC_STATIC_SETTING_NAME);
                if(name != null && name != f) {
                    wchar l[128]{};
                    GetWindowTextW(name, l, _countof(l));
                    label = l;
                }
            }
            HWND top = GetAncestor(f, GA_ROOT);
            return o.add("focus", true)
                .add("class", class_name)
                .add("id", GetDlgCtrlID(f))
                .add("text", text)
                .add("row_label", label.substr(0, label.find(L'\r')))
                .add("visible", IsWindowVisible(f) != FALSE)
                .add("in_main_window", top == window)
                .add("in_settings_dialog", top != null && top != window);
        }

        std::string press_key(std::vector<std::wstring> const &args, bool down, bool up)
        {
            if(args.size() < 2) {
                return error_response("usage: key <key> [ctrl] [shift] [alt]");
            }
            UINT vk;
            if(!lookup_key(args[1], vk)) {
                return error_response("unknown key");
            }
            BYTE mods = 0;
            for(size_t i = 2; i < args.size(); ++i) {
                if(_wcsicmp(args[i].c_str(), L"ctrl") == 0 || _wcsicmp(args[i].c_str(), L"control") == 0) {
                    mods = static_cast<BYTE>(mods | FCONTROL);
                } else if(_wcsicmp(args[i].c_str(), L"shift") == 0) {
                    mods = static_cast<BYTE>(mods | FSHIFT);
                } else if(_wcsicmp(args[i].c_str(), L"alt") == 0) {
                    mods = static_cast<BYTE>(mods | FALT);
                } else {
                    return error_response("unknown modifier");
                }
            }
            if(down) {
                for(auto const &a : hotkeys::accelerator_table) {
                    BYTE a_mods = static_cast<BYTE>(a.fVirt & (FCONTROL | FSHIFT | FALT));
                    if((a.fVirt & FVIRTKEY) != 0 && a.key == vk && a_mods == mods) {
                        SendMessageW(window, WM_COMMAND, MAKEWPARAM(a.cmd, 1), 0);
                        return ok_response(json_object{}.add("accelerator", static_cast<uint32>(a.cmd)));
                    }
                }
            }
            UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
            if(down) {
                SendMessageW(window, (mods & FALT) ? WM_SYSKEYDOWN : WM_KEYDOWN, vk, 1 | (scan << 16));
            }
            if(up) {
                SendMessageW(window, (mods & FALT) ? WM_SYSKEYUP : WM_KEYUP, vk, 1 | (scan << 16) | 0xC0000000);
            }
            return ok_response(json_object{}.add("accelerator", false));
        }

        //////////////////////////////////////////////////////////////////////

        std::string handle(std::vector<std::wstring> const &args)
        {
            std::wstring const &cmd = args[0];
            size_t argc = args.size();

            auto need = [&](size_t n, char const *usage) -> bool {
                if(argc < n + 1) {
                    return false;
                }
                (void)usage;
                return true;
            };

            if(cmd == L"state") {
                return state_json();
            }

            if(cmd == L"idle") {
                return idle_json();
            }

            if(cmd == L"load") {
                if(!need(1, "")) {
                    return error_response("usage: load <path>");
                }
                HRESULT hr = load_image_file(args[1]);
                if(FAILED(hr)) {
                    return error_response(hr, "load");
                }
                return ok_response();
            }

            if(cmd == L"paste") {
                HRESULT hr = on_paste();
                if(FAILED(hr)) {
                    return error_response(hr, "paste");
                }
                return ok_response();
            }

            if(cmd == L"save") {
                if(!need(1, "")) {
                    return error_response("usage: save <path>");
                }
                HRESULT hr = save_current_image(args[1]);
                if(FAILED(hr)) {
                    return error_response(hr, "save");
                }
                return ok_response();
            }

            if(cmd == L"commands") {
                std::vector<std::string> items;
                for(auto const &c : named_commands) {
                    items.push_back(json_object{}.add("name", c.name).add("id", c.id).str());
                }
                return ok_response(json_object{}.add_raw("commands", json_array(items)));
            }

            if(cmd == L"command" || cmd == L"post") {
                uint id;
                if(!need(1, "") || !lookup_command(args[1], id)) {
                    return error_response("usage: command|post <name|id> (see 'commands')");
                }
                if(cmd == L"command") {
                    SendMessageW(window, WM_COMMAND, MAKEWPARAM(id, 0), 0);
                } else {
                    PostMessageW(window, WM_COMMAND, MAKEWPARAM(id, 0), 0);
                }
                return ok_response(json_object{}.add("id", id));
            }

            if(cmd == L"key") {
                return press_key(args, true, true);
            }
            if(cmd == L"key_down") {
                return press_key(args, true, false);
            }
            if(cmd == L"key_up") {
                return press_key(args, false, true);
            }

            if(cmd == L"mouse_move" || cmd == L"mouse_down" || cmd == L"mouse_up" || cmd == L"click") {
                int x, y;
                if(!need(2, "") || !parse_int(args[1], x) || !parse_int(args[2], y)) {
                    return error_response("usage: <mouse_cmd> <x> <y> [left|middle|right]");
                }
                mouse_button_t b = btn_left;
                if(argc > 3 && !lookup_button(args[3], b)) {
                    return error_response("bad button");
                }
                if(cmd == L"mouse_move") {
                    send_mouse(WM_MOUSEMOVE, x, y);
                } else if(cmd == L"mouse_down") {
                    send_mouse(button_down_msg(b), x, y);
                } else if(cmd == L"mouse_up") {
                    send_mouse(button_up_msg(b), x, y);
                } else {
                    send_mouse(WM_MOUSEMOVE, x, y);
                    send_mouse(button_down_msg(b), x, y);
                    send_mouse(button_up_msg(b), x, y);
                }
                return ok_response();
            }

            if(cmd == L"drag") {
                int x0, y0, x1, y1;
                if(!need(4, "") || !parse_int(args[1], x0) || !parse_int(args[2], y0) || !parse_int(args[3], x1) ||
                   !parse_int(args[4], y1)) {
                    return error_response("usage: drag <x0> <y0> <x1> <y1> [button] [steps]");
                }
                mouse_button_t b = btn_left;
                if(argc > 5 && !lookup_button(args[5], b)) {
                    return error_response("bad button");
                }
                int steps = 10;
                if(argc > 6 && (!parse_int(args[6], steps) || steps < 1)) {
                    return error_response("bad steps");
                }
                send_mouse(WM_MOUSEMOVE, x0, y0);
                send_mouse(button_down_msg(b), x0, y0);
                for(int i = 1; i <= steps; ++i) {
                    int x = x0 + (x1 - x0) * i / steps;
                    int y = y0 + (y1 - y0) * i / steps;
                    send_mouse(WM_MOUSEMOVE, x, y);
                }
                send_mouse(button_up_msg(b), x1, y1);
                return ok_response();
            }

            if(cmd == L"wheel") {
                int x, y, delta;
                if(!need(3, "") || !parse_int(args[1], x) || !parse_int(args[2], y) || !parse_int(args[3], delta)) {
                    return error_response("usage: wheel <x> <y> <delta> (client coords, 120 = one notch)");
                }
                POINT p{ x, y };
                ClientToScreen(window, &p);
                SendMessageW(window,
                             WM_MOUSEWHEEL,
                             MAKEWPARAM(static_cast<WORD>(mouse_key_state()), static_cast<WORD>(static_cast<short>(delta))),
                             client_lparam(p.x, p.y));
                return ok_response();
            }

            if(cmd == L"select") {
                float x0, y0, x1, y1;
                if(!need(4, "") || !parse_float(args[1], x0) || !parse_float(args[2], y0) ||
                   !parse_float(args[3], x1) || !parse_float(args[4], y1)) {
                    return error_response("usage: select <x0> <y0> <x1> <y1> (texels, inclusive)");
                }
                if(image_texture.Get() == null) {
                    return error_response("no image");
                }
                select_anchor = clamp_to_texture({ x0, y0 });
                select_current = clamp_to_texture({ x1, y1 });
                select_active = true;
                selecting = false;
                drag_selection = false;
                grabbing_selection = false;
                normalize_selection();
                return ok_response(json_object{}
                                       .add_raw("anchor", vec2_json(select_anchor))
                                       .add_raw("current", vec2_json(select_current)));
            }

            if(cmd == L"window") {
                int x, y, w, h;
                if(!need(4, "") || !parse_int(args[1], x) || !parse_int(args[2], y) || !parse_int(args[3], w) ||
                   !parse_int(args[4], h)) {
                    return error_response("usage: window <x> <y> <w> <h>");
                }
                if(!SetWindowPos(window, null, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE)) {
                    return error_response(HRESULT_FROM_WIN32(GetLastError()), "SetWindowPos");
                }
                return ok_response();
            }

            if(cmd == L"show") {
                if(!need(1, "")) {
                    return error_response("usage: show <normal|min|max|restore|hide>");
                }
                static const struct
                {
                    wchar_t const *name;
                    int cmd;
                } shows[] = {
                    { L"normal", SW_SHOWNORMAL },  { L"min", SW_MINIMIZE }, { L"max", SW_MAXIMIZE },
                    { L"restore", SW_RESTORE },    { L"hide", SW_HIDE },    { L"show", SW_SHOW },
                    { L"noactivate", SW_SHOWNOACTIVATE },
                };
                for(auto const &s : shows) {
                    if(_wcsicmp(s.name, args[1].c_str()) == 0) {
                        ShowWindow(window, s.cmd);
                        return ok_response();
                    }
                }
                return error_response("unknown show command");
            }

            if(cmd == L"screenshot") {
                if(!need(1, "")) {
                    return error_response("usage: screenshot <path.png>");
                }
                if(rendertarget_view.Get() == null) {
                    return error_response("nothing to capture (no render target)");
                }
                capture_path = args[1];
                capture_hr = E_PENDING;
                HRESULT hr = render();
                capture_path.clear();
                if(FAILED(capture_hr)) {
                    return error_response(capture_hr, "screenshot");
                }
                return ok_response(json_object{}
                                       .add("path", args[1])
                                       .add("width", window_width)
                                       .add("height", window_height)
                                       .add("render_hresult", std::format("0x{:08X}", static_cast<uint32>(hr))));
            }

            if(cmd == L"message_stats") {
                // counts of messages received by the main window since the last reset
                std::vector<std::string> items;
                for(auto const &m : message_counts) {
                    items.push_back(json_object{}
                                        .add("msg", std::format("0x{:04X}", m.first))
                                        .add("count", m.second)
                                        .str());
                }
                std::string result =
                    ok_response(json_object{}.add_raw("messages", json_array(items)).add("frame_count", frame_count));
                if(argc > 1 && args[1] == L"reset") {
                    message_counts.clear();
                }
                return result;
            }

            if(cmd == L"fail_next_texture") {
                fail_next_texture = true;
                return ok_response();
            }

            if(cmd == L"simulate_device_lost") {
                // next Present() reports DXGI_ERROR_DEVICE_REMOVED, exercising the recovery path
                // optional arg: fail N subsequent create_device() calls to test the retry loop
                simulate_device_fail_count = args.size() > 1 ? std::max(0, _wtoi(args[1].c_str())) : 0;
                simulate_device_lost = true;
                HRESULT hr = render();
                if(FAILED(hr)) {
                    return error_response(hr, "render after simulated device loss");
                }
                return ok_response(json_object{}
                                       .add("device", d3d_device.Get() != null)
                                       .add("has_texture", image_texture.Get() != null)
                                       .add("device_retry_pending", device_retry_pending));
            }

            if(cmd == L"settings") {
                std::vector<std::pair<std::wstring, std::wstring>> values;
                HRESULT hr = settings.get_all(values);
                if(FAILED(hr)) {
                    return error_response(hr, "settings");
                }
                json_object o;
                for(auto const &v : values) {
                    std::string key = utf8(v.first);
                    o.add(key.c_str(), v.second);
                }
                return ok_response(json_object{}.add_raw("settings", o.str()));
            }

            if(cmd == L"focus") {
                if(argc > 1) {
                    // activate the settings dialog like a click would (default control gets the focus)
                    if(_wcsicmp(args[1].c_str(), L"settings") != 0) {
                        return error_response("usage: focus [settings]");
                    }
                    HWND dlg = settings_ui::dialog_window();
                    if(dlg == null) {
                        return error_response("settings dialog isn't open");
                    }
                    SetActiveWindow(dlg);
                    if(GetFocus() == null || GetAncestor(GetFocus(), GA_ROOT) != dlg) {
                        SetFocus(dlg);
                    }
                }
                return ok_response(focus_info());
            }

            if(cmd == L"focus_key") {
                // a key to the focused window, through the main loop's message handling
                UINT vk;
                if(!need(1, "") || !lookup_key(args[1], vk)) {
                    return error_response("usage: focus_key <key> [shift] [ctrl]");
                }
                bool shift = false;
                bool ctrl = false;
                for(size_t a = 2; a < args.size(); ++a) {
                    shift |= _wcsicmp(args[a].c_str(), L"shift") == 0;
                    ctrl |= _wcsicmp(args[a].c_str(), L"ctrl") == 0;
                }
                HWND target = GetFocus();
                if(target == null) {
                    return error_response("nothing has the focus");
                }
                BYTE keys[256];
                if(!GetKeyboardState(keys)) {
                    return error_response(HRESULT_FROM_WIN32(GetLastError()), "GetKeyboardState");
                }
                BYTE saved_shift = keys[VK_SHIFT];
                BYTE saved_ctrl = keys[VK_CONTROL];
                if(shift || ctrl) {
                    keys[VK_SHIFT] = shift ? 0x80 : saved_shift;
                    keys[VK_CONTROL] = ctrl ? 0x80 : saved_ctrl;
                    SetKeyboardState(keys);
                }
                UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
                MSG m{ target, WM_KEYDOWN, vk, static_cast<LPARAM>(1 | (scan << 16)) };
                dispatch_message(m);
                // TranslateMessage may have posted WM_CHAR
                MSG c;
                while(PeekMessageW(&c, null, WM_CHAR, WM_DEADCHAR, PM_REMOVE)) {
                    dispatch_message(c);
                }
                m = MSG{ GetFocus() != null ? GetFocus() : target, WM_KEYUP, vk,
                         static_cast<LPARAM>(1 | (scan << 16) | 0xC0000000) };
                dispatch_message(m);
                if(shift || ctrl) {
                    keys[VK_SHIFT] = saved_shift;
                    keys[VK_CONTROL] = saved_ctrl;
                    SetKeyboardState(keys);
                }
                return ok_response(focus_info());
            }

            if(cmd == L"drop") {
                // drop a file (or text:<string>) on the window through the real IDropTarget
                if(!need(1, "")) {
                    return error_response("usage: drop <path> | drop text:<string>");
                }
                ComPtr<IDataObject> data;
                if(args[1].starts_with(L"text:")) {
                    std::wstring text = args[1].substr(5);
                    HRESULT hr = SHCreateDataObject(null, 0, null, null, IID_PPV_ARGS(&data));
                    if(FAILED(hr)) {
                        return error_response(hr, "SHCreateDataObject");
                    }
                    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
                    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
                    if(h == null) {
                        return error_response(E_OUTOFMEMORY, "GlobalAlloc");
                    }
                    void *p = GlobalLock(h);
                    if(p == null) {
                        GlobalFree(h);
                        return error_response(E_OUTOFMEMORY, "GlobalLock");
                    }
                    memcpy(p, text.c_str(), bytes);
                    GlobalUnlock(h);
                    FORMATETC f{ CF_UNICODETEXT, null, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
                    STGMEDIUM m{};
                    m.tymed = TYMED_HGLOBAL;
                    m.hGlobal = h;
                    hr = data->SetData(&f, &m, TRUE);
                    if(FAILED(hr)) {
                        GlobalFree(h);
                        return error_response(hr, "SetData");
                    }
                } else {
                    ComPtr<IShellItem> item;
                    HRESULT hr = SHCreateItemFromParsingName(args[1].c_str(), null, IID_PPV_ARGS(&item));
                    if(FAILED(hr)) {
                        return error_response(hr, "SHCreateItemFromParsingName");
                    }
                    hr = item->BindToHandler(null, BHID_DataObject, IID_PPV_ARGS(&data));
                    if(FAILED(hr)) {
                        return error_response(hr, "BindToHandler(BHID_DataObject)");
                    }
                }
                POINT p{ window_width / 2, window_height / 2 };
                ClientToScreen(window, &p);
                POINTL pt{ p.x, p.y };
                DWORD const offered = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
                DWORD enter_effect = offered;
                DWORD over_effect = offered;
                DWORD drop_effect = offered;
                file_dropper.DragEnter(data.Get(), MK_LBUTTON, pt, &enter_effect);
                file_dropper.DragOver(MK_LBUTTON, pt, &over_effect);
                file_dropper.Drop(data.Get(), MK_LBUTTON, pt, &drop_effect);
                return ok_response(json_object{}
                                       .add("offered", static_cast<uint32>(offered))
                                       .add("enter_effect", static_cast<uint32>(enter_effect))
                                       .add("over_effect", static_cast<uint32>(over_effect))
                                       .add("drop_effect", static_cast<uint32>(drop_effect)));
            }

            if(cmd == L"save_settings") {
                HRESULT hr = settings.save();
                if(FAILED(hr)) {
                    return error_response(hr, "save settings");
                }
                return ok_response();
            }

            if(cmd == L"setting") {
                if(!need(1, "")) {
                    return error_response("usage: setting <name> [value]");
                }
                if(argc > 2) {
                    settings_t old_settings = settings;
                    HRESULT hr = settings.set_value(args[1], args[2]);
                    if(FAILED(hr)) {
                        settings = old_settings;
                        return error_response(hr, "set setting");
                    }
                    on_new_settings(old_settings);
                    settings_ui::new_settings_update();
                }
                std::vector<std::pair<std::wstring, std::wstring>> values;
                (void)settings.get_all(values);
                for(auto const &v : values) {
                    if(_wcsicmp(v.first.c_str(), args[1].c_str()) == 0) {
                        return ok_response(json_object{}.add("name", v.first).add("value", v.second));
                    }
                }
                return error_response("unknown setting");
            }

            return error_response(std::format("unknown command '{}' (try 'help')", utf8(cmd)));
        }
    }

    //////////////////////////////////////////////////////////////////////

    void on_automation_request(automation::request_t *req)
    {
        if(req == null) {
            return;
        }
        if(req->args.empty()) {
            req->response = automation::error_response("empty request");
        } else {
            req->response = automation_ui::handle(req->args);
        }
        req->release();
    }

#endif

    //////////////////////////////////////////////////////////////////////

    LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        // render on demand: assume anything which reaches the window might change what's on screen
        // (this catches sent messages too, which never go through the main loop)
        // except raw mouse input, which arrives for all mouse movement, even when we're in the
        // background (RIDEV_INPUTSINK) - it only matters when zooming, and that animates anyway
        if(message != WM_INPUT) {
            redraw_requested = true;
        }

#if IMAGEVIEW_AUTOMATION
        message_counts[message] += 1;
#endif

#if defined(_DEBUG) && 0
        switch(message) {
        case WM_INPUT:
        // case WM_SETCURSOR:
        // case WM_NCHITTEST:
        case WM_NCMOUSEMOVE:
        case WM_MOUSEMOVE:
        case WM_ENTERIDLE:
            break;
        default:
            LOG_DEBUG(L"({:04x}) {} {:08x} {:08x}", message, get_wm_name(message), wParam, static_cast<uintptr_t>(lParam));
            break;
        }
#endif

        switch(message) {

            //////////////////////////////////////////////////////////////////////

            HANDLE_MSG(hwnd, WM_GETMINMAXINFO, OnGetMinMaxInfo);
            HANDLE_MSG(hwnd, WM_NCCREATE, OnNCCreate);
            HANDLE_MSG(hwnd, WM_CLOSE, OnClose);
            HANDLE_MSG(hwnd, WM_SHOWWINDOW, OnShowWindow);
            HANDLE_MSG(hwnd, WM_NCCALCSIZE, OnNCCalcSize);
            HANDLE_MSG(hwnd, WM_ERASEBKGND, OnEraseBkgnd);
            HANDLE_MSG(hwnd, WM_PAINT, OnPaint);
            HANDLE_MSG(hwnd, WM_COPYDATA, OnCopyData);
            HANDLE_MSG(hwnd, WM_SETCURSOR, OnSetCursor);
            HANDLE_MSG(hwnd, WM_SIZE, OnSize);
            HANDLE_MSG(hwnd, WM_LBUTTONDOWN, OnLButtonDown);
            HANDLE_MSG(hwnd, WM_RBUTTONDOWN, OnRButtonDown);
            HANDLE_MSG(hwnd, WM_MBUTTONDOWN, OnMButtonDown);
            HANDLE_MSG(hwnd, WM_LBUTTONUP, OnLButtonUp);
            HANDLE_MSG(hwnd, WM_RBUTTONUP, OnRButtonUp);
            HANDLE_MSG(hwnd, WM_MBUTTONUP, OnMButtonUp);
            HANDLE_MSG(hwnd, WM_MOUSEMOVE, OnMouseMove);
            HANDLE_MSG(hwnd, WM_MOUSEWHEEL, OnMouseWheel);
            HANDLE_MSG(hwnd, WM_KEYDOWN, OnKeyDown);
            HANDLE_MSG(hwnd, WM_KEYUP, OnKeyUp);
            HANDLE_MSG(hwnd, WM_COMMAND, OnCommand);
            HANDLE_MSG(hwnd, WM_ACTIVATEAPP, OnActivateApp);
            HANDLE_MSG(hwnd, WM_DESTROY, OnDestroy);
            HANDLE_MSG(hwnd, WM_MENUCHAR, OnMenuChar);
            HANDLE_MSG(hwnd, WM_DPICHANGED, OnDpiChanged);
        // capture taken away (or released by us, in which case mouse_grab is already 0)
        case WM_CAPTURECHANGED:
            if(reinterpret_cast<HWND>(lParam) != hwnd) {
                abandon_mouse_buttons();
            }
            break;

        // clipboard delayed rendering for the PNG format (see copy_selection)
        case WM_RENDERFORMAT:
            if(static_cast<UINT>(wParam) == png_clipboard_format()) {
                render_clipboard_png();
            }
            return 0;

        case WM_RENDERALLFORMATS:
            // we're exiting and still own the clipboard, render the PNG so it stays available
            if(SUCCEEDED(open_clipboard(hwnd))) {
                if(GetClipboardOwner() == hwnd) {
                    render_clipboard_png();
                }
                CloseClipboard();
            }
            return 0;

        case WM_DESTROYCLIPBOARD:
            // someone else owns the clipboard now, forget the PNG
            clipboard_png.reset();
            return 0;

        case WM_INPUT:
            // must call DefWindowProc for WM_INPUT so the system can clean up
            OnInput(hwnd, reinterpret_cast<HRAWINPUT>(lParam));
            return DefWindowProcW(hwnd, message, wParam, lParam);
            HANDLE_MSG(hwnd, WM_ENTERSIZEMOVE, OnEnterSizeMove);
            HANDLE_MSG(hwnd, WM_EXITSIZEMOVE, OnExitSizeMove);
            HANDLE_MSG(hwnd, WM_POWERBROADCAST, OnPowerBroadcast);
            HANDLE_MSG(hwnd, WM_SYSCOMMAND, OnSysCommand);

            //////////////////////////////////////////////////////////////////////

        case app::WM_FILE_LOAD_COMPLETE:
            on_file_load_complete(reinterpret_cast<image::image_file *>(lParam));
            break;

            //////////////////////////////////////////////////////////////////////

        case app::WM_FOLDER_SCAN_COMPLETE:
            on_folder_scanned(reinterpret_cast<file::folder_scan_result *>(lParam));
            break;

            //////////////////////////////////////////////////////////////////////

        case app::WM_NEW_SETTINGS: {
            settings_t *new_settings = reinterpret_cast<settings_t *>(lParam);
            settings_t old_settings = settings;
            settings = *new_settings;
            settings.fullscreen = old_settings.fullscreen;
            settings.window_placement = old_settings.window_placement;
            settings.fullscreen_rect = old_settings.fullscreen_rect;
            settings.first_run = old_settings.first_run;
            settings.last_file_loaded = old_settings.last_file_loaded;
            delete new_settings;
            on_new_settings(old_settings);
        } break;

        case app::WM_EXIF_PROMPT:
            on_exif_prompt();
            break;

        case app::WM_PREFETCH_SIZE:
            on_prefetch_size(reinterpret_cast<image::image_file *>(lParam));
            break;

        case app::WM_TILE_READY:
            redraw_requested = true;
            break;

        case app::WM_RELAUNCH_AS_ADMIN: {
            relaunch_as_admin = true;
            DestroyWindow(window);
        } break;

#if IMAGEVIEW_AUTOMATION
        case app::WM_AUTOMATION:
            on_automation_request(reinterpret_cast<automation::request_t *>(lParam));
            return 1;
#endif

            //////////////////////////////////////////////////////////////////////

        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }

        return 0;
    }

    //////////////////////////////////////////////////////////////////////
    // actually show an image

    // true while the EXIF prompt is up
    bool exif_prompt_active{ false };

    //////////////////////////////////////////////////////////////////////
    // "Can't load foo.png - reason"

    std::wstring load_error_message(std::wstring const &filename, HRESULT hr)
    {
        std::wstring err_str;

        // "Component not found" isn't meaningful for unknown file type, override it
        if(hr == WINCODEC_ERR_COMPONENTNOTFOUND) {
            err_str = localize(IDS_UNKNOWN_FILE_TYPE);
        } else {
            err_str = windows_error_message(hr);
        }

        std::wstring name;
        if(FAILED(file::get_filename(filename, name))) {
            name = filename;
        }
        return std::format(L"{} {} - {}", localize(IDS_CANT_LOAD_FILE), name, err_str);
    }

    //////////////////////////////////////////////////////////////////////
    // EXIF prompt mode: the current image has an orientation tag which hasn't been applied,
    // ask whether to apply it (on the UI thread, owned by the main window)

    void on_exif_prompt()
    {
        if(exif_prompt_active || current_file == null || !current_file->orientation_pending) {
            return;
        }

        // ask once per decode, whatever the answer
        current_file->orientation_pending = false;

        std::wstring const filename = current_file->filename;
        bool const is_clipboard = current_file->is_clipboard;

        exif_prompt_active = true;
        int answer = message_box(window, L"Apply EXIF orientation transform?", MB_YESNO | MB_ICONQUESTION);
        exif_prompt_active = false;

        if(!IsWindow(window)) {
            return;
        }

        if(answer == IDYES) {

            // the modal loop may have changed or freed things, so find the file again
            image::image_file *f = null;
            if(is_clipboard) {
                if(clipboard_image_file.filename == filename) {
                    f = &clipboard_image_file;
                }
            } else {
                auto found = loaded_files.find(filename);
                if(found != loaded_files.end()) {
                    f = found->second;
                }
            }

            if(f != null && f->is_decoded()) {
                if(f == current_file) {
                    big_tiles.clear();
                }
                HRESULT hr = image::apply_orientation(f);
                if(FAILED(hr)) {
                    LOG_ERROR(L"Can't apply EXIF orientation to {}: {}", filename, windows_error_message(hr));
                    if(f == current_file) {
                        big_tiles.set_image(f->img, actual_texture_width, actual_texture_height);
                    }
                } else if(f == current_file) {
                    (void)show_image(f);
                }
            }
        }

        // another image may have been shown while the prompt was up
        if(current_file != null && current_file->orientation_pending) {
            PostMessageW(window, app::WM_EXIF_PROMPT, 0, 0);
        }
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT show_image(image::image_file *f)
    {
        // the tile workers may be reading the old current image
        big_tiles.clear();

        FILETIME now;
        GetSystemTimeAsFileTime(&now);

        // hresult from load_file
        HRESULT hr = f->hresult;

        ComPtr<ID3D11Texture2D> new_texture;
        ComPtr<ID3D11ShaderResourceView> new_srv;

        if(SUCCEEDED(hr) && d3d_device.Get() == null) {
            hr = create_device();
        }

#if IMAGEVIEW_AUTOMATION
        // automation: exercise the failure path
        if(SUCCEEDED(hr) && fail_next_texture) {
            fail_next_texture = false;
            hr = E_OUTOFMEMORY;
        }
#endif

        // or hresult from create_texture
        if(SUCCEEDED(hr)) {
            hr = create_texture(d3d_device.Get(), d3d_context.Get(), &new_texture, &new_srv, f);
        }

        if(FAILED(hr)) {

            set_message(load_error_message(f->filename, hr), 3);

            if(current_file == f) {

                // its pixels changed (e.g. EXIF orientation applied) but can't be shown: show
                // nothing rather than a texture which doesn't match them
                image_texture.Reset();
                image_texture_view.Reset();
                current_file = null;
                image_width = image_height = 0;
                texture_width = texture_height = 0;
                actual_texture_width = actual_texture_height = 0;
                clear_selection();
                setup_window_text();

            } else if(current_file != null && current_file->is_decoded() && image_texture.Get() != null) {

                // carry on showing the current one
                big_tiles.set_image(current_file->img, actual_texture_width, actual_texture_height);
            }
            return hr;
        }

        // something saved over the previous image while it was shown, it's out of date
        image::image_file *previous = current_file;

        rotation = rotate_0;

        current_file = f;

        if(previous != null && previous != f && previous->stale && !previous->is_clipboard) {
            auto found = loaded_files.find(previous->filename);
            if(found != loaded_files.end() && found->second == previous) {
                cache_in_use -= previous->total_size();
                loaded_files.erase(found);
                if(previous == pinned_save_file) {
                    pinned_save_file_orphaned = true;
                } else {
                    delete previous;
                }
            }
        }

        // EXIF prompt mode: ask once it's on screen (see on_exif_prompt)
        // don't ask here: the message box's modal loop can re-enter show_image and free f
        if(f->orientation_pending) {
            PostMessageW(window, app::WM_EXIF_PROMPT, 0, 0);
        }

        // set texture as current
        {
            if(!f->is_clipboard) {
                settings.last_file_loaded = f->filename;
                settings_ui::new_settings_update();

                // only files the user opened go into Recent, not every one arrowed through
                bool add_to_recent = !recent_pending.empty() && _wcsicmp(recent_pending.c_str(), f->filename.c_str()) == 0;
                if(add_to_recent) {
                    recent_pending.clear();
                }

                // both touch the file system/shell (opening the file again, SHAddToRecentDocs
                // makes a shortcut) so do them in the background, best effort
                thread_pool.queue_work(null, [name = f->filename, now, add_to_recent]() {
                    HRESULT com_hr = CoInitializeEx(null, COINIT_APARTMENTTHREADED);
                    (void)file::set_access_time(name, now);
                    if(add_to_recent) {
                        recent_files::add(name, now);
                    }
                    if(SUCCEEDED(com_hr)) {
                        CoUninitialize();
                    }
                });
            }

            image_texture.Attach(new_texture.Detach());
            image_texture_view.Attach(new_srv.Detach());

            D3D_SET_NAME(image_texture);
            D3D_SET_NAME(image_texture_view);

            D3D11_TEXTURE2D_DESC image_texture_desc;
            image_texture->GetDesc(&image_texture_desc);

            actual_texture_width = image_texture_desc.Width;
            actual_texture_height = image_texture_desc.Height;

            // layout is in image pixels, the texture is just stretched over it (and tiles
            // drawn on top if it's smaller)
            image_width = static_cast<int>(f->img.width);
            image_height = static_cast<int>(f->img.height);

            big_tiles.set_image(f->img, actual_texture_width, actual_texture_height);

            texture_width = image_width;
            texture_height = image_height;

            reset_transform();

            timer_resync = true;

            setup_window_text();

            int fade_time;
            switch(settings.show_filename) {
            case show_filename_always:
                fade_time = 0;
                break;
            case show_filename_briefly:
                fade_time = 5;
                break;
            default:
            case show_filename_never:
                fade_time = -1;
                break;
            }

            if(fade_time >= 0) {
                std::wstring msg{ std::format(L"{} {}", f->filename, dims_text()) };
                set_message(msg, fade_time);
            }
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    //////////////////////////////////////////////////////////////////////
    // single instance mode: held by the running instance (see main)

    HANDLE instance_mutex{ null };

    //////////////////////////////////////////////////////////////////////
    // send our command line (which might be a filename to load) to the existing instance

    void forward_command_line(HWND existing_window, std::wstring const &cmd_line)
    {
        if(!cmd_line.empty()) {
            std::wstring msg_to_send = cmd_line;
            int argc = 0;
            wchar **argv = CommandLineToArgvW(cmd_line.c_str(), &argc);
            if(argv != null) {
                DEFER(LocalFree(argv));
                if(argc > 1 && argv[1] != null) {
                    std::wstring fullpath;
                    if(SUCCEEDED(file::get_full_path(argv[1], fullpath))) {
                        msg_to_send = std::format(L"\"{}\" \"{}\"", argv[0], fullpath);
                    }
                }
            }

            COPYDATASTRUCT c;
            c.cbData = static_cast<DWORD>((msg_to_send.size() + 1) * sizeof(wchar));
            c.lpData = reinterpret_cast<void *>(msg_to_send.data());
            c.dwData = static_cast<DWORD>(copydata_t::commandline);
            SendMessageW(existing_window, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&c));
        }

        // Some confusion about whether this is legit but
        // BringWindowToFront doesn't work for top level windows.

        // The target instance also calls this, maybe one of them will work?

        SwitchToThisWindow(existing_window, TRUE);
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT main()
    {
        stopwatch main_stopwatch(L"main");

        app::instance = GetModuleHandle(null);

        // test automation: capture log lines from the start (settings load etc)
        automation::capture_log();

        // check for required CPU support (for DirectXMath SIMD)

        if(!XMVerifyCPUSupport()) {
            message_box(null, localize(IDS_OldCpu).c_str(), MB_ICONEXCLAMATION);
            return 0;
        }

        main_stopwatch.report(L"initial");

        // com

        // OLE (rather than just COM) for drag and drop
        CHK_HR(OleInitialize(null));
        DEFER({
            OleUninitialize();
            if(instance_mutex != null) {
                ReleaseMutex(instance_mutex);
                CloseHandle(instance_mutex);
                instance_mutex = null;
            }
        });
        DEFER(automation::stop());

        CHK_HR(imageview::get_is_process_elevated(app::is_elevated));

        CHK_HR(image::init_filetypes());

        main_stopwatch.report(L"init_filetypes");

        // in debug builds, hold middle mouse button at startup to reset settings to defaults
        {
            HRESULT hr = S_OK;
#if defined(_DEBUG)
            if((GetAsyncKeyState(VK_MBUTTON) & 0x8000) == 0)
#endif
                hr = settings.load();

            if(FAILED(hr)) {
                message_box(null,
                            std::format(L"{}\r\n{}", localize(IDS_FAILED_TO_LOAD_SETTINGS), windows_error_message(hr)),
                            MB_ICONEXCLAMATION);
                settings = default_settings;
            }
        }

        std::wstring cmd_line{ GetCommandLineW() };

        main_stopwatch.report(L"GetCommandLine");

        // test automation instances use their own window class (see automation.h)
        window_class += automation::window_class_suffix();

        // if single window mode

        if(settings.reuse_window) {

            // the mutex decides which instance is the one (checking for the window alone is
            // racy: several instances started at once all find no window and all carry on)

            std::wstring mutex_name = std::format(L"Local\\{}_instance", window_class);
            instance_mutex = CreateMutexW(null, TRUE, mutex_name.c_str());
            bool primary = instance_mutex == null || GetLastError() != ERROR_ALREADY_EXISTS;

            // another instance owns it: wait for its window to appear (or for it to exit)
            ULONGLONG const give_up = GetTickCount64() + 10000;

            while(true) {

                HWND existing_window = FindWindowW(window_class.c_str(), null);
                if(existing_window != null) {
                    forward_command_line(existing_window, cmd_line);
                    return S_OK;
                }
                if(primary) {
                    break;
                }
                DWORD wait = WaitForSingleObject(instance_mutex, 50);
                if(wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
                    // it exited without making a window, we're the one now
                    break;
                }
                if(wait == WAIT_FAILED || GetTickCount64() > give_up) {
                    LOG_WARN(L"Other instance didn't create a window, running anyway");
                    break;
                }
            }
        }

        main_stopwatch.report(L"reuse_window");

        recent_files::init();
        DEFER(recent_files::wait_for_recent_files());

        main_stopwatch.report(L"recent_files::init");

        // report system memory for log

        uint64 system_memory_size_kb{ 0 };

        // this fails on some VMs (no/bad SMBIOS memory tables), so fall back to the usable amount
        if(!GetPhysicallyInstalledSystemMemory(&system_memory_size_kb)) {

            LOG_WARN(L"GetPhysicallyInstalledSystemMemory failed: {}", windows_error_message(GetLastError()));

            MEMORYSTATUSEX status{ sizeof(status) };
            if(GlobalMemoryStatusEx(&status)) {
                system_memory_size_kb = status.ullTotalPhys / 1024;
            }
        }

        app::system_memory_gb = system_memory_size_kb / 1048576;

        LOG_INFO(L"System has {}GB of memory", app::system_memory_gb);

        main_stopwatch.report(L"get system memory");

        // load/create/init some things

        CHK_NULL(window_created_event = CreateEventW(null, true, false, null));
        DEFER({
            CloseHandle(window_created_event);
            window_created_event = null;
        });

        current_mouse_cursor = LoadCursor(null, IDC_ARROW);

        CHK_NULL(quit_event = CreateEventW(null, true, false, null));
        DEFER({
            CloseHandle(quit_event);
            quit_event = null;
        });

        CHK_HR(thread_pool.init());
        DEFER({
            SetEvent(quit_event);
            thread_pool.cleanup();
        });

        CHK_HR(thread_pool.create_thread_with_message_pump(&scanner_thread_id, []() { scanner_function(); }));

        main_stopwatch.report(L"create some threads");

        // tee up a loadimage if specified on the command line

        CHK_HR(on_command_line(cmd_line));

        main_stopwatch.report(L"on_command_line");

        // right, register window class

        HICON icon = LoadIconW(app::instance, MAKEINTRESOURCEW(IDI_ICON_DEFAULT));
        HCURSOR cursor = LoadCursorW(null, IDC_ARROW);

        WNDCLASSEXW wcex;
        mem_clear(&wcex);
        wcex.cbSize = sizeof(WNDCLASSEXW);
        wcex.style = CS_HREDRAW | CS_VREDRAW;
        wcex.lpfnWndProc = WndProc;
        wcex.hInstance = app::instance;
        wcex.hIcon = icon;
        wcex.hCursor = cursor;
        wcex.lpszClassName = window_class.c_str();
        wcex.hIconSm = icon;
        wcex.hbrBackground = null;

        CHK_BOOL(RegisterClassExW(&wcex));

        // get window position from settings

        DWORD window_style;
        DWORD window_ex_style;
        RECT rc;
        CHK_HR(get_startup_rect_and_style(&rc, &window_style, &window_ex_style));

        // create the window

        HWND hwnd;
        CHK_NULL(hwnd = CreateWindowExW(window_ex_style,
                                        window_class.c_str(),
                                        localize(IDS_AppName).c_str(),
                                        window_style,
                                        rc.left,
                                        rc.top,
                                        rect_width(rc),
                                        rect_height(rc),
                                        null,
                                        null,
                                        app::instance,
                                        null));
        DEFER({
            if(window != null && IsWindow(window)) {
                DestroyWindow(window);
            }
        });

        CHK_HR(big_tiles.init(hwnd, app::WM_TILE_READY));

        CHK_HR(hotkeys::load());

        // test automation server (only if compiled in and IMAGEVIEW_AUTOMATION env var is set)
        if(FAILED(automation::start(hwnd))) {
            LOG_ERROR(L"Failed to start automation server");
        }

        if(requested_file == null) {

            UINT cf_png = RegisterClipboardFormatW(L"PNG");
            if(settings.auto_paste && (IsClipboardFormatAvailable(cf_png) || IsClipboardFormatAvailable(CF_DIB) ||
                                       IsClipboardFormatAvailable(CF_DIBV5))) {

                on_paste();

            } else if(settings.reload_last_file && !settings.last_file_loaded.empty()) {

                load_image(settings.last_file_loaded);
            }
        }

        // main loop: process all pending messages, then draw a frame if anything changed or
        // is animating, else sleep until a message arrives
        // when occluded (e.g. minimized) Present() returns immediately, so animations are
        // throttled rather than spinning

        MSG msg{};
        bool quit = false;

        while(!quit) {

            while(PeekMessageW(&msg, null, 0, 0, PM_REMOVE)) {

                if(msg.message == WM_QUIT) {
                    quit = true;
                    break;
                }

                dispatch_message(msg);
            }

            if(quit) {
                break;
            }

            bool animating = is_animating();

            DWORD wait_ms = 0;

            if(device_retry_pending) {
                uint64 now = GetTickCount64();
                if(now < device_retry_after_ms) {
                    wait_ms = static_cast<DWORD>(std::min<uint64>(device_retry_after_ms - now, 250));
                } else {
                    wait_ms = 0;
                }
            } else if(!redraw_requested) {
                if(!animating) {
                    wait_ms = INFINITE;
                } else if(present_occluded) {
                    wait_ms = initial_show_done ? 100 : 10;
                }
            }

            if(wait_ms != 0) {

                DWORD wait_result = MsgWaitForMultipleObjectsEx(0, null, wait_ms, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

                if(wait_ms == INFINITE || !animating) {
                    timer_resync = true;
                }

                // messages arrived - process them first
                if(wait_result != WAIT_TIMEOUT) {
                    continue;
                }
            }

            redraw_requested = false;

            HRESULT hr = update();
            if(FAILED(hr)) {

                error_message_box(localize(IDS_FATAL_ERROR), hr);
                break;
            }
        }

        // ensure the window is destroyed before saving settings / tearing down OLE & threads
        if(window != null && IsWindow(window)) {
            DestroyWindow(window);
        }

        if(!settings_purged) {

            // carry on cleaning up even if this fails
            HRESULT save_hr = settings.save();
            if(FAILED(save_hr)) {
                LOG_ERROR(L"Can't save settings: {}", windows_error_message(save_hr));
            }
        }

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    void maybe_relaunch_as_admin()
    {
        if(relaunch_as_admin) {
            std::wstring exe_path;
            if(FAILED(get_app_filename(exe_path)) || exe_path.empty()) {
                return;
            }
            std::wstring args;
            int argc = 0;
            LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
            if(argv != null) {
                DEFER(LocalFree(argv));
                for(int i = 1; i < argc; ++i) {
                    if(!args.empty()) {
                        args += L" ";
                    }
                    args += std::format(L"\"{}\"", argv[i]);
                }
            }
            ShellExecuteW(null, L"runas", exe_path.c_str(), args.c_str(), 0, SW_SHOWNORMAL);
        }
    }
}

//////////////////////////////////////////////////////////////////////

int WINAPI WinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance, _In_ LPSTR lpCmdLine, _In_ int nShowCmd)
{
    (void)main();
    maybe_relaunch_as_admin();
    return 0;
}
