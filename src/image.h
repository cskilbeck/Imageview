//////////////////////////////////////////////////////////////////////

#pragma once

//////////////////////////////////////////////////////////////////////

namespace imageview
{
    // defined in settings.h (opaque declaration, underlying type is fixed)
    enum exif_option : uint;
}

namespace imageview::image
{
    //////////////////////////////////////////////////////////////////////

    struct filetypes
    {
        // file extension -> container format GUID
        std::map<std::wstring, GUID> container_formats;

        // file type friendly name -> filter spec (e.g. "BMP Files" -> "*.bmp;*.dib")
        std::map<std::wstring, std::wstring> filter_specs;

        // filter_specs for load/save dialogs
        std::vector<COMDLG_FILTERSPEC> comdlg_filterspecs;

        std::wstring all_extensions;

        // default file type (PNG)
        uint default_index;
    };

    extern filetypes save_filetypes;
    extern filetypes load_filetypes;

    //////////////////////////////////////////////////////////////////////
    // a raw BGRA32 decoded image

    struct image_t
    {
        byte const *pixels;    // points at image_file::pixels vector or GlobalAlloc'ed buffer (copy/crop), just use it
        uint width;            // width in pixels
        uint height;           // height in pixels
        uint row_pitch;        // row_pitch of buffer, almost certainly redundant

        size_t size() const
        {
            return static_cast<size_t>(row_pitch) * height;
        }

        HRESULT get_pixel(uint x, uint y, byte const *&pixel) const
        {
            if(x >= width || y >= height) {
                return HRESULT_FROM_WIN32(ERROR_BAD_ARGUMENTS);
            }
            pixel = pixels + row_pitch * y + x * 4llu;
            return S_OK;
        }
    };

    //////////////////////////////////////////////////////////////////////
    // an image file that has maybe been loaded, successfully or not

    struct image_file
    {
        std::wstring filename;           // file path, use this as key for map
        std::vector<byte> bytes;         // file contents, once it has been loaded
        HRESULT hresult{ E_PENDING };    // error code or S_OK from load_file()
        int index{ -1 };                 // position in the list of files
        int view_count{ 0 };             // how many times this has been viewed since being loaded
        bool is_cache_load{ false };     // true if being loaded just for cache (don't call warm_cache when it arrives)
        std::vector<byte> pixels;        // decoded pixels from the file, format is always BGRA32
        bool is_clipboard{ false };      // is it the dummy clipboard image_file?

        // what to do with EXIF orientation - copied from settings by the UI thread when the
        // image_file is created, so decode() (on a worker thread) doesn't read settings
        exif_option rotation_option{ static_cast<exif_option>(1) };    // exif_option_apply

        // dimensions of the image in the file (after EXIF orientation), img may be smaller if
        // the image was too big to keep at full resolution (see downscaled_on_load)
        uint source_width{ 0 };
        uint source_height{ 0 };
        bool downscaled_on_load{ false };

        uint64 estimated_size{ 0 };    // prefetch: file size + decoded size, from the headers (0 = can't load)
        uint64 reserved_size{ 0 };     // prefetch: cache space reserved for this while it loads

        uint16 exif_orientation{ 1 };      // EXIF orientation tag (1 = normal) found by decode()
        bool orientation_pending{ false };  // prompt mode: pixels not transformed yet, ask the user when shown

        image_t img{};

        bool is_decoded() const
        {
            return img.pixels != null;
        }

        size_t total_size() const
        {
            if(!is_decoded()) {
                return 0;
            }
            return bytes.size() + img.size();
        }
    };

    //////////////////////////////////////////////////////////////////////

    HRESULT create_texture(ID3D11Device *d3d_device,
                           ID3D11DeviceContext *d3d_context,
                           ID3D11Texture2D **texture,
                           ID3D11ShaderResourceView **srv,
                           image_t &image);

    //////////////////////////////////////////////////////////////////////

    HRESULT can_load_file_extension(std::wstring const &extension, bool &is_supported);

    HRESULT init_filetypes();

    HRESULT get_size(std::wstring const &filename, uint32 &width, uint32 &height, uint64 &total_size);

    HRESULT decode(image_file *file);

    // transform decoded pixels according to file->exif_orientation (for prompt mode, after the user says yes)
    HRESULT apply_orientation(image_file *file);

    // encode 32bpp BGRA pixels as a PNG in a GMEM_MOVEABLE HGLOBAL (e.g. for the clipboard)
    // caller owns *result
    HRESULT encode_png_to_hglobal(byte const *pixels, uint w, uint h, HGLOBAL *result);

    HRESULT save(std::wstring const &filename,
                 byte const *bytes,
                 uint width,
                 uint height,
                 uint pitch,
                 bool flip_h,
                 bool flip_v,
                 rotation_angle_t rotation);

    // image transforms

    HRESULT image_flip_horizontal(image_t &image);
    HRESULT image_flip_vertical(image_t &image);
    HRESULT image_rotate_clockwise(image_t &image);
    HRESULT image_rotate_counter_clockwise(image_t &image);
}
