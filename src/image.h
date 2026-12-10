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

        // pixels are straight (not premultiplied) alpha. false if every alpha is 255 (so the GPU
        // upload needn't premultiply), true if there might be transparency
        bool has_alpha{ true };

        size_t size() const
        {
            return static_cast<size_t>(row_pitch) * height;
        }

        HRESULT get_pixel(uint x, uint y, byte const *&pixel) const
        {
            if(x >= width || y >= height) {
                return HRESULT_FROM_WIN32(ERROR_BAD_ARGUMENTS);
            }
            pixel = pixels + static_cast<size_t>(row_pitch) * y + static_cast<size_t>(x) * 4;
            return S_OK;
        }
    };

    //////////////////////////////////////////////////////////////////////
    // maps output pixel (x, y) to source pixel (x0 + xx * x + xy * y, y0 + yx * x + yy * y)
    // where each of xx, xy, yx, yy is -1, 0 or 1 (an axis aligned flip/rotate, maybe offset for a crop)

    // straight alpha to premultiplied, rounded: (c * a) / 255
    inline byte premultiply(uint c, uint a)
    {
        uint t = c * a + 128;
        return static_cast<byte>((t + (t >> 8)) >> 8);
    }

    struct pixel_mapping
    {
        int64 x0{ 0 };
        int64 y0{ 0 };
        int xx{ 1 };
        int xy{ 0 };
        int yx{ 0 };
        int yy{ 1 };
        uint width{ 0 };     // output width
        uint height{ 0 };    // output height

        static pixel_mapping identity(uint w, uint h)
        {
            pixel_mapping m;
            m.width = w;
            m.height = h;
            return m;
        }

        // the mapping for displaying a stored image with this EXIF orientation (1..8)
        static pixel_mapping from_exif(uint src_w, uint src_h, uint16 orientation);

        // the same mapping restricted to output rect (x, y, w, h)
        pixel_mapping sub_rect(uint x, uint y, uint w, uint h) const
        {
            pixel_mapping m = *this;
            m.x0 = x0 + xx * static_cast<int64>(x) + xy * static_cast<int64>(y);
            m.y0 = y0 + yx * static_cast<int64>(x) + yy * static_cast<int64>(y);
            m.width = w;
            m.height = h;
            return m;
        }

        bool is_identity() const
        {
            return x0 == 0 && y0 == 0 && xx == 1 && xy == 0 && yx == 0 && yy == 1;
        }
    };

    // copy output rect (x, y, w, h) of mapping m applied to src into dst (BGRA)
    // m must only reference pixels inside src (not checked per pixel)
    void copy_mapped(image_t const &src, pixel_mapping const &m, uint x, uint y, uint w, uint h, byte *dst, size_t dst_pitch);

    // check that a mapping only references pixels inside an image of size src_w * src_h
    bool mapping_in_bounds(pixel_mapping const &m, uint src_w, uint src_h);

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
        bool stale{ false };             // the file was saved over while this was current: drop it from the cache when it isn't

        // what to do with EXIF orientation - copied from settings by the UI thread when the
        // image_file is created, so decode() (on a worker thread) doesn't read settings
        exif_option rotation_option{ static_cast<exif_option>(1) };    // exif_option_apply
        uint64 load_generation{ 0 };                                   // invalidated if rotation_option changes mid-load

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

        // if img is too big for a GPU texture, a downscaled copy which isn't (see make_overview)
        std::vector<byte> overview_pixels;
        image_t overview{};

        bool is_decoded() const
        {
            return img.pixels != null;
        }

        size_t total_size() const
        {
            if(!is_decoded()) {
                return 0;
            }
            return bytes.size() + img.size() + overview_pixels.size();
        }
    };

    //////////////////////////////////////////////////////////////////////

    // create a texture for file->overview if there is one, else file->img (making an overview first if it's too big)
    HRESULT create_texture(ID3D11Device *d3d_device,
                           ID3D11DeviceContext *d3d_context,
                           ID3D11Texture2D **texture,
                           ID3D11ShaderResourceView **srv,
                           image_file const *file);

    // largest texture dimension (d3d11 feature level 11 hardware limit)
    uint constexpr max_texture_size = 16384;

    // if file->img is bigger than max_texture_size, make file->overview (an area-averaged
    // copy which fits), else clear it
    HRESULT make_overview(image_file *file);

    // area-averaging downscale of BGRA pixels
    HRESULT downscale_pixels(image_t const &src, uint dst_w, uint dst_h, std::vector<byte> &dst, uint &dst_pitch);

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

    // save mapping m of src (e.g. with the current flip/rotate) to a file, the format is from the extension
    // source_file (optional): the original file's bytes, to copy its resolution and (JPEG to JPEG) EXIF from
    // the file is written to a temp file and then replaces the target, so a failed save leaves it alone
    HRESULT save(std::wstring const &filename,
                 image_t const &src,
                 pixel_mapping const &m,
                 std::vector<byte> const *source_file = null);

    // image transforms

}
