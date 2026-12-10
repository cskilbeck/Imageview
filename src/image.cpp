//////////////////////////////////////////////////////////////////////
// Always decodes to 32 bit BGRA
// Handles exif rotate transforms
// Doesn't create D3D texture, just gets the pixels (create texture in main thread)
// Using D3D Feature Level 11 allows non-square, non-power-of-2 texture sizes up to 16384

#include "pch.h"

LOG_CONTEXT("image_decoder");

//////////////////////////////////////////////////////////////////////

namespace
{
    using imageview::image::filetypes;
    using imageview::localize;

    //////////////////////////////////////////////////////////////////////

    using imageview::image::max_texture_size;

    // output format is fixed so this is too

    uint64 constexpr bits_per_pixel = 32llu;

    GUID const default_container_format = GUID_ContainerFormatPng;

    //////////////////////////////////////////////////////////////////////
    // EXIF orientation -> WIC transform which makes it display correctly
    // note PHOTO_ORIENTATION_ROTATExxx names are counter clockwise, WIC is clockwise, so 90/270 swapped
    // transpose/transverse are a flip + rotate (WIC flips first, then rotates - checked with
    // build/test_images/exif and tools/check_exif.py)

    struct exif_transform_translator_t
    {
        WICBitmapTransformOptions opt;
        uint32 orientation;
    };

    exif_transform_translator_t exif_transform_translation[] = {
        //
        { WICBitmapTransformRotate0, PHOTO_ORIENTATION_NORMAL },
        { WICBitmapTransformRotate90, PHOTO_ORIENTATION_ROTATE270 },
        { WICBitmapTransformRotate180, PHOTO_ORIENTATION_ROTATE180 },
        { WICBitmapTransformRotate270, PHOTO_ORIENTATION_ROTATE90 },
        { WICBitmapTransformFlipHorizontal, PHOTO_ORIENTATION_FLIPHORIZONTAL },
        { WICBitmapTransformFlipVertical, PHOTO_ORIENTATION_FLIPVERTICAL },
        { static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal),
          PHOTO_ORIENTATION_TRANSPOSE },
        { static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal),
          PHOTO_ORIENTATION_TRANSVERSE },
    };

    WICBitmapTransformOptions convert_exif_to_wic_transform(uint32 exif)
    {
        for(auto const &t : exif_transform_translation) {
            if(t.orientation == exif) {
                return t.opt;
            }
        }
        return WICBitmapTransformRotate0;
    }

    //////////////////////////////////////////////////////////////////////
    // wic factory admin: create a fresh apartment-local factory per call (STA-safe, no leak)

    ComPtr<IWICImagingFactory> get_wic() noexcept
    {
        ComPtr<IWICImagingFactory> factory;
        if(FAILED(CoCreateInstance(CLSID_WICImagingFactory, null, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
            return null;
        }
        return factory;
    }

    //////////////////////////////////////////////////////////////////////
    // assumes pitch can be byte aligned? probably doesn't matter in
    // this case because bpp == 32 so will be dword aligned which probly fine

    uint64 bytes_per_row(uint width)
    {
        return (width * bits_per_pixel + 7u) / 8u;
    }

    //////////////////////////////////////////////////////////////////////
    // get new width and height where neither exceeds max_texture_size

    SIZE constrain_dimensions(SIZE const &s)
    {
        float f = std::min(1.0f, (float)max_texture_size / std::max(s.cx, s.cy));
        return { std::max(1L, static_cast<LONG>(s.cx * f)), std::max(1L, static_cast<LONG>(s.cy * f)) };
    }

    //////////////////////////////////////////////////////////////////////
    // images are kept at full resolution (so save, copy etc are lossless) unless the decoded
    // pixels would be bigger than half the physical memory (at least 1GB), in which case
    // they're downscaled just enough to fit when loaded

    uint64 max_full_res_bytes()
    {
        static uint64 const limit = []() {
            uint64 const min_limit = 1llu << 30;
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            if(!GlobalMemoryStatusEx(&ms)) {
                return min_limit;
            }
            return std::max(min_limit, ms.ullTotalPhys / 2);
        }();
        return limit;
    }

    SIZE decoded_dimensions(uint width, uint height)
    {
        uint64 bytes = bytes_per_row(width) * static_cast<uint64>(height);
        uint64 limit = max_full_res_bytes();
        if(bytes <= limit) {
            return { static_cast<LONG>(width), static_cast<LONG>(height) };
        }
        double f = sqrt(static_cast<double>(limit) / static_cast<double>(bytes));
        return { std::max(1L, static_cast<LONG>(width * f)), std::max(1L, static_cast<LONG>(height * f)) };
    }

    SIZE decoded_dimensions(SIZE const &s)
    {
        return decoded_dimensions(static_cast<uint>(std::max<LONG>(0, s.cx)),
                                  static_cast<uint>(std::max<LONG>(0, s.cy)));
    }

    //////////////////////////////////////////////////////////////////////
    // size of the overview (see make_overview) for an image this big, 0 if it doesn't need one

    uint64 overview_bytes(SIZE const &s)
    {
        if(static_cast<uint>(s.cx) <= max_texture_size && static_cast<uint>(s.cy) <= max_texture_size) {
            return 0;
        }
        SIZE o = constrain_dimensions(s);
        return bytes_per_row(o.cx) * o.cy;
    }

    //////////////////////////////////////////////////////////////////////
    // decode/encode in strips of about this many bytes (WIC's CopyPixels can't do more than 4GB in one go)

    uint64 constexpr strip_bytes = 256llu << 20;

    uint rows_per_strip(uint64 pitch, uint height)
    {
        return static_cast<uint>(std::clamp<uint64>(strip_bytes / std::max(pitch, 1llu), 1, std::max(height, 1u)));
    }

    //////////////////////////////////////////////////////////////////////
    // is any pixel not fully opaque?

    bool any_transparency(imageview::image::image_t const &img)
    {
        for(uint y = 0; y < img.height; ++y) {
            byte const *p = img.pixels + static_cast<size_t>(img.row_pitch) * y + 3;
            for(uint x = 0; x < img.width; ++x) {
                if(*p != 0xff) {
                    return true;
                }
                p += 4;
            }
        }
        return false;
    }

    //////////////////////////////////////////////////////////////////////
    // does an ICC profile describe itself as sRGB? (the 'desc' tag: v2 ascii or v4 utf-16be)
    // converting sRGB to sRGB is a waste of time, and most profiles are sRGB

    bool is_srgb_profile(std::vector<byte> const &icc)
    {
        auto be32 = [&](size_t o) -> uint32 {
            return (uint32(icc[o]) << 24) | (uint32(icc[o + 1]) << 16) | (uint32(icc[o + 2]) << 8) | icc[o + 3];
        };
        if(icc.size() < 132) {
            return false;
        }
        // ICC header bytes 16..19: data colour space must be 'RGB ' (rejects Gray, CMYK, Lab, etc.)
        if(be32(16) != 'RGB ') {
            return false;
        }

        bool desc_is_srgb = false;
        bool rxyz_is_srgb = false;
        bool rtrc_is_srgb = false;

        uint32 const count = be32(128);
        for(uint32 i = 0; i < count && 132 + (i + 1) * 12llu <= icc.size(); ++i) {
            size_t const e = 132 + i * 12llu;
            uint32 const sig = be32(e);
            size_t const offset = be32(e + 4);
            size_t const size = be32(e + 8);
            if(offset > icc.size() || size > icc.size() - offset) {
                return false;
            }
            if(sig == 'desc') {
                std::string_view tag(reinterpret_cast<char const *>(icc.data() + offset), size);
                using namespace std::string_view_literals;
                bool has_srgb =
                    tag.find("sRGB"sv) != std::string_view::npos || tag.find("\0s\0R\0G\0B"sv) != std::string_view::npos;
                bool has_non_srgb = tag.find("Linear"sv) != std::string_view::npos ||
                                    tag.find("linear"sv) != std::string_view::npos ||
                                    tag.find("\0L\0i\0n\0e\0a\0r"sv) != std::string_view::npos ||
                                    tag.find("scRGB"sv) != std::string_view::npos ||
                                    tag.find("P3"sv) != std::string_view::npos;
                desc_is_srgb = has_srgb && !has_non_srgb;
            } else if(sig == 'rXYZ' && size >= 20 && be32(offset) == 'XYZ ') {
                // D50-adapted sRGB red primary X is ~0.4361 (0x00006FA2 in s15Fixed16);
                // Display P3 is ~0.5151, Adobe RGB is ~0.6097, ProPhoto is ~0.7977
                int32 const rx = static_cast<int32>(be32(offset + 8));
                rxyz_is_srgb = rx >= 27500 && rx <= 29600;
            } else if(sig == 'rTRC' && size >= 12) {
                uint32 const type = be32(offset);
                if(type == 'curv') {
                    // count == 0 is linear identity, count == 1 is pure gamma (sRGB is piecewise)
                    uint32 const entries = be32(offset + 8);
                    rtrc_is_srgb = entries > 1;
                } else if(type == 'para' && size >= 16) {
                    // parametric sRGB curve has gamma >= 2.0 (s15Fixed16)
                    int32 const g = static_cast<int32>(be32(offset + 12));
                    rtrc_is_srgb = g >= 0x00020000;
                }
            }
        }
        return desc_is_srgb && rxyz_is_srgb && rtrc_is_srgb;
    }

    //////////////////////////////////////////////////////////////////////
    // if the frame has a colour profile which isn't sRGB, wrap src in a transform to sRGB 32bppBGRA
    // S_OK: transformed, S_FALSE: nothing to do (no profile, or it's sRGB already)
    // TODO (chs): transform to the display's profile instead?

    HRESULT convert_to_srgb(IWICImagingFactory *wic, IWICBitmapFrameDecode *frame, ComPtr<IWICBitmapSource> &src)
    {
        UINT count = 0;
        if(FAILED(frame->GetColorContexts(0, null, &count)) || count == 0) {
            return S_FALSE;
        }

        std::vector<ComPtr<IWICColorContext>> contexts(count);
        std::vector<IWICColorContext *> raw(count);
        for(UINT i = 0; i < count; ++i) {
            CHK_HR(wic->CreateColorContext(&contexts[i]));
            raw[i] = contexts[i].Get();
        }
        CHK_HR(frame->GetColorContexts(count, raw.data(), &count));

        // Prefer an embedded ICC profile over the EXIF ColorSpace tag
        IWICColorContext *profile_ctx = null;
        IWICColorContext *exif_ctx = null;

        for(UINT i = 0; i < count; ++i) {
            WICColorContextType type;
            if(FAILED(raw[i]->GetType(&type))) {
                continue;
            }
            if(type == WICColorContextProfile && profile_ctx == null) {
                UINT size = 0;
                CHK_HR(raw[i]->GetProfileBytes(0, null, &size));
                std::vector<byte> icc;
                CHK_HR(imageview::resize_buffer(icc, size));
                CHK_HR(raw[i]->GetProfileBytes(size, icc.data(), &size));
                if(is_srgb_profile(icc)) {
                    return S_FALSE;
                }
                profile_ctx = raw[i];
            } else if(type == WICColorContextExifColorSpace && exif_ctx == null) {
                UINT colour_space = 0;
                // 1 = sRGB, 2 = Adobe RGB, 0xffff = uncalibrated
                if(SUCCEEDED(raw[i]->GetExifColorSpace(&colour_space)) && colour_space == 2) {
                    exif_ctx = raw[i];
                }
            }
        }

        IWICColorContext *source = profile_ctx != null ? profile_ctx : exif_ctx;
        if(source == null) {
            return S_FALSE;
        }

        ComPtr<IWICColorContext> srgb;
        CHK_HR(wic->CreateColorContext(&srgb));
        CHK_HR(srgb->InitializeFromExifColorSpace(1));

        ComPtr<IWICColorTransform> transform;
        CHK_HR(wic->CreateColorTransformer(&transform));

        WICPixelFormatGUID const dst_format = GUID_WICPixelFormat32bppBGRA;

        if(FAILED(transform->Initialize(src.Get(), source, srgb.Get(), dst_format))) {

            // it can't do every source format directly, try again from BGRA
            ComPtr<IWICFormatConverter> converter;
            CHK_HR(wic->CreateFormatConverter(&converter));
            CHK_HR(converter->Initialize(src.Get(), dst_format, WICBitmapDitherTypeNone, null, 0, WICBitmapPaletteTypeCustom));
            CHK_HR(transform->Initialize(converter.Get(), source, srgb.Get(), dst_format));
        }

        CHK_HR(transform.As(&src));
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // copy resolution, and EXIF if it's JPEG to JPEG (with the orientation reset because the
    // pixels are saved as they're shown) from the original file's bytes to a frame being encoded
    // the ICC profile isn't copied: the decoded pixels are converted to sRGB (see decode)

    HRESULT copy_metadata(IWICImagingFactory *wic,
                          std::vector<byte> const &source_file,
                          GUID const &container_format,
                          IWICBitmapFrameEncode *frame,
                          uint out_width,
                          uint out_height)
    {
        if(source_file.size() > UINT32_MAX) {
            return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        }

        ComPtr<IWICStream> stream;
        CHK_HR(wic->CreateStream(&stream));
        CHK_HR(stream->InitializeFromMemory(const_cast<byte *>(source_file.data()), static_cast<DWORD>(source_file.size())));

        ComPtr<IWICBitmapDecoder> decoder;
        CHK_HR(wic->CreateDecoderFromStream(stream.Get(), null, WICDecodeMetadataCacheOnDemand, &decoder));

        ComPtr<IWICBitmapFrameDecode> source_frame;
        CHK_HR(decoder->GetFrame(0, &source_frame));

        double dpi_x = 0;
        double dpi_y = 0;
        if(SUCCEEDED(source_frame->GetResolution(&dpi_x, &dpi_y)) && dpi_x > 0 && dpi_y > 0) {
            CHK_HR(frame->SetResolution(dpi_x, dpi_y));
        }

        GUID source_format;
        CHK_HR(decoder->GetContainerFormat(&source_format));

        if(source_format != GUID_ContainerFormatJpeg || container_format != GUID_ContainerFormatJpeg) {
            return S_OK;
        }

        ComPtr<IWICMetadataQueryReader> reader;
        CHK_HR(source_frame->GetMetadataQueryReader(&reader));

        PROPVARIANT app1;
        PropVariantInit(&app1);
        if(FAILED(reader->GetMetadataByName(L"/app1", &app1))) {
            return S_OK;    // no EXIF
        }

        ComPtr<IWICMetadataQueryReader> app1_reader;
        if(app1.vt == VT_UNKNOWN && app1.punkVal != null) {
            (void)app1.punkVal->QueryInterface(IID_PPV_ARGS(&app1_reader));
        }
        (void)PropVariantClear(&app1);

        if(app1_reader.Get() == null) {
            return S_OK;
        }

        ComPtr<IWICComponentFactory> component_factory;
        CHK_HR(wic->QueryInterface(IID_PPV_ARGS(&component_factory)));

        ComPtr<IWICMetadataQueryWriter> app1_writer;
        CHK_HR(component_factory->CreateQueryWriterFromReader(app1_reader.Get(), null, &app1_writer));

        // Strip embedded EXIF thumbnail (IFD1) so cropped/rotated JPEGs don't leak the original image
        (void)app1_writer->RemoveMetadataByName(L"/thumb");

        ComPtr<IWICMetadataQueryWriter> writer;
        CHK_HR(frame->GetMetadataQueryWriter(&writer));

        PROPVARIANT value;
        PropVariantInit(&value);
        value.vt = VT_UNKNOWN;
        value.punkVal = app1_writer.Get();
        CHK_HR(writer->SetMetadataByName(L"/app1", &value));
        (void)writer->RemoveMetadataByName(L"/app1/thumb");

        PROPVARIANT orientation;
        PropVariantInit(&orientation);
        orientation.vt = VT_UI2;
        orientation.uiVal = PHOTO_ORIENTATION_NORMAL;
        (void)writer->SetMetadataByName(L"/app1/ifd/{ushort=274}", &orientation);

        // Update EXIF PixelXDimension / PixelYDimension if an ExifIFD is present
        PROPVARIANT exif_ifd;
        PropVariantInit(&exif_ifd);
        if(SUCCEEDED(app1_reader->GetMetadataByName(L"/ifd/exif", &exif_ifd))) {
            (void)PropVariantClear(&exif_ifd);
            PROPVARIANT dim;
            PropVariantInit(&dim);
            dim.vt = VT_UI4;
            dim.ulVal = out_width;
            (void)writer->SetMetadataByName(L"/app1/ifd/exif/{ushort=40962}", &dim);
            dim.ulVal = out_height;
            (void)writer->SetMetadataByName(L"/app1/ifd/exif/{ushort=40963}", &dim);
        }

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // a WIC bitmap source which serves a pixel_mapping of an image_t (flipped/rotated/cropped)
    // without copying it, so the encoders can pull pixels from it in strips

    struct mapped_source : IWICBitmapSource
    {
        LONG refs{ 1 };
        imageview::image::image_t src;
        imageview::image::pixel_mapping m;

        mapped_source(imageview::image::image_t const &s, imageview::image::pixel_mapping const &mapping)
            : src(s), m(mapping)
        {
        }

        virtual ~mapped_source() = default;

        STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
        {
            if(ppv == null) {
                return E_POINTER;
            }
            if(riid == __uuidof(IUnknown) || riid == __uuidof(IWICBitmapSource)) {
                *ppv = static_cast<IWICBitmapSource *>(this);
                AddRef();
                return S_OK;
            }
            *ppv = null;
            return E_NOINTERFACE;
        }

        STDMETHODIMP_(ULONG) AddRef() override
        {
            return InterlockedIncrement(&refs);
        }

        STDMETHODIMP_(ULONG) Release() override
        {
            LONG r = InterlockedDecrement(&refs);
            if(r == 0) {
                delete this;
            }
            return r;
        }

        STDMETHODIMP GetSize(UINT *w, UINT *h) override
        {
            if(w == null || h == null) {
                return E_POINTER;
            }
            *w = m.width;
            *h = m.height;
            return S_OK;
        }

        STDMETHODIMP GetPixelFormat(WICPixelFormatGUID *format) override
        {
            if(format == null) {
                return E_POINTER;
            }
            *format = GUID_WICPixelFormat32bppBGRA;
            return S_OK;
        }

        STDMETHODIMP GetResolution(double *dpi_x, double *dpi_y) override
        {
            if(dpi_x == null || dpi_y == null) {
                return E_POINTER;
            }
            *dpi_x = 96;
            *dpi_y = 96;
            return S_OK;
        }

        STDMETHODIMP CopyPalette(IWICPalette *) override
        {
            return WINCODEC_ERR_PALETTEUNAVAILABLE;
        }

        STDMETHODIMP CopyPixels(WICRect const *rect, UINT stride, UINT buffer_size, BYTE *buffer) override
        {
            WICRect r{ 0, 0, static_cast<INT>(m.width), static_cast<INT>(m.height) };
            if(rect != null) {
                r = *rect;
            }
            if(buffer == null) {
                return E_INVALIDARG;
            }
            if(r.X < 0 || r.Y < 0 || r.Width <= 0 || r.Height <= 0 ||
               static_cast<uint64>(r.X) + r.Width > m.width || static_cast<uint64>(r.Y) + r.Height > m.height) {
                return E_INVALIDARG;
            }
            uint64 row_bytes = static_cast<uint64>(r.Width) * 4;
            if(stride < row_bytes || static_cast<uint64>(stride) * (r.Height - 1) + row_bytes > buffer_size) {
                return WINCODEC_ERR_INSUFFICIENTBUFFER;
            }
            imageview::image::copy_mapped(src, m, r.X, r.Y, r.Width, r.Height, buffer, stride);
            return S_OK;
        }
    };

    //////////////////////////////////////////////////////////////////////
    // scan WIC supported file types for Decode or Encode

    HRESULT enum_codecs(uint32 codec_type, filetypes &results)
    {
        auto wic = get_wic();

        if(wic == null) {
            return E_NOINTERFACE;
        }

        ComPtr<IEnumUnknown> enumerator;

        DWORD enumerate_options = WICComponentEnumerateDefault;

        CHK_HR(wic->CreateComponentEnumerator(codec_type, enumerate_options, &enumerator));

        ULONG fetched = 0;
        ComPtr<IUnknown> current = NULL;

        std::map<std::wstring, std::vector<std::wstring>> filters;

        while(enumerator->Next(1, &current, &fetched) == S_OK) {

            ComPtr<IWICBitmapCodecInfo> codecinfo;
            HRESULT codec_hr = current.As(&codecinfo);
            current.Reset();
            if(FAILED(codec_hr)) {
                continue;
            }

            // two step dance to get the len and then the text
            auto get_string = [](auto o, auto fn, std::wstring &str) {
                UINT str_len = 0;
                CHK_HR(fn(o, 0, null, &str_len));
                if(str_len == 0) {
                    str.clear();
                    return S_OK;
                }
                str.resize(str_len);
                CHK_HR(fn(o, str_len, str.data(), &str_len));
                if(!str.empty() && str.back() == L'\0') {
                    str.pop_back();    // remove null terminator
                }
                return S_OK;
            };

            std::wstring name;
            std::wstring extensions;
            GUID container_format;

            if(FAILED(get_string(codecinfo.Get(), std::mem_fn(&IWICBitmapCodecInfo::GetFriendlyName), name)) ||
               FAILED(get_string(codecinfo.Get(), std::mem_fn(&IWICBitmapCodecInfo::GetFileExtensions), extensions)) ||
               FAILED(codecinfo->GetContainerFormat(&container_format))) {
                continue;
            }

            // strip " Encoder" , " Decoder" from friendly name
            // TODO (chs): find a better way!
            name = name.substr(0, name.find_last_of(L' '));

            extensions = imageview::make_lowercase(extensions);

            std::vector<std::wstring> file_extensions;
            imageview::tokenize(
                extensions, file_extensions, localize(IDS_COMMA_SEPARATOR).c_str(), imageview::discard_empty);

            for(auto const &ext : file_extensions) {
                results.container_formats[ext] = container_format;
                filters[name].push_back(ext);
            }
        }

        // TODO (chs): default for loading and saving is PNG - hard code the container format GUID,
        // notice it in the enum and somehow... something

        // make map of file type -> extensions filter spec

        uint index = 0;
        uint default_index = 0;

        wchar const *sep_outer = L"";

        for(auto &n : filters) {
            std::wstring pattern;
            wchar const *sep = L"";
            for(auto &e : n.second) {

                results.all_extensions.append(std::format(L"{}*{}", sep_outer, e));
                sep_outer = L";";

                pattern.append(std::format(L"{}*{}", sep, e));
                sep = L";";

                // YUCK
                if(memcmp(&results.container_formats[e], &default_container_format, sizeof(GUID)) == 0) {
                    default_index = index + 1;
                }
            }
            std::wstring filetype = std::format(L"{} {}", n.first, localize(IDS_COMDLG_FILES));
            results.filter_specs[filetype] = pattern;
            index += 1;
        }

        // make COMDLG_FILTERSPEC vector for load/save dialogs

        for(auto const &r : results.filter_specs) {
            results.comdlg_filterspecs.emplace_back(COMDLG_FILTERSPEC{ r.first.c_str(), r.second.c_str() });
        }

        if(codec_type == WICDecoder) {
            // add in "All Files" (*.*)

            static std::wstring all_files = localize(IDS_ALL_FILES);

            results.comdlg_filterspecs.emplace_back(COMDLG_FILTERSPEC{ all_files.c_str(), L"*.*" });

            // add in "Image Files" (all supported extensions)

            static std::wstring image_files = localize(IDS_IMAGE_FILES);

            results.comdlg_filterspecs.emplace_back(
                COMDLG_FILTERSPEC{ image_files.c_str(), results.all_extensions.c_str() });

            results.default_index = static_cast<uint>(results.comdlg_filterspecs.size());
        } else {
            results.default_index = default_index != 0 ? default_index : 1;
        }

        return S_OK;
    }
}

namespace imageview::image
{
    filetypes save_filetypes;
    filetypes load_filetypes;

    //////////////////////////////////////////////////////////////////////

    //////////////////////////////////////////////////////////////////////

    pixel_mapping pixel_mapping::from_exif(uint w, uint h, uint16 orientation)
    {
        int64 const r = static_cast<int64>(w) - 1;    // rightmost column
        int64 const b = static_cast<int64>(h) - 1;    // bottom row

        pixel_mapping m = identity(w, h);

        switch(orientation) {
        case PHOTO_ORIENTATION_FLIPHORIZONTAL:    // 2: mirrored
            m.x0 = r;
            m.xx = -1;
            break;
        case PHOTO_ORIENTATION_ROTATE180:    // 3
            m.x0 = r;
            m.xx = -1;
            m.y0 = b;
            m.yy = -1;
            break;
        case PHOTO_ORIENTATION_FLIPVERTICAL:    // 4
            m.y0 = b;
            m.yy = -1;
            break;
        case PHOTO_ORIENTATION_TRANSPOSE:    // 5: out(x, y) = in(y, x)
            m = { 0, 0, 0, 1, 1, 0, h, w };
            break;
        case PHOTO_ORIENTATION_ROTATE270:    // 6: needs rotating 90 clockwise: out(x, y) = in(y, b - x)
            m = { 0, b, 0, 1, -1, 0, h, w };
            break;
        case PHOTO_ORIENTATION_TRANSVERSE:    // 7: out(x, y) = in(r - y, b - x)
            m = { r, b, 0, -1, -1, 0, h, w };
            break;
        case PHOTO_ORIENTATION_ROTATE90:    // 8: needs rotating 90 anticlockwise: out(x, y) = in(r - y, x)
            m = { r, 0, 0, -1, 1, 0, h, w };
            break;
        default:
            break;
        }
        return m;
    }

    //////////////////////////////////////////////////////////////////////

    bool mapping_in_bounds(pixel_mapping const &m, uint src_w, uint src_h)
    {
        if(m.width == 0 || m.height == 0) {
            return false;
        }
        int64 const ex = static_cast<int64>(m.width) - 1;
        int64 const ey = static_cast<int64>(m.height) - 1;
        int64 const corners[4][2] = { { 0, 0 }, { ex, 0 }, { 0, ey }, { ex, ey } };
        for(auto const &c : corners) {
            int64 sx = m.x0 + m.xx * c[0] + m.xy * c[1];
            int64 sy = m.y0 + m.yx * c[0] + m.yy * c[1];
            if(sx < 0 || sy < 0 || sx >= src_w || sy >= src_h) {
                return false;
            }
        }
        return true;
    }

    //////////////////////////////////////////////////////////////////////

    void copy_mapped(image_t const &src, pixel_mapping const &m, uint x, uint y, uint w, uint h, byte *dst, size_t dst_pitch)
    {
        int64 const pitch = src.row_pitch;

        auto source = [&](uint64 ox, uint64 oy) {
            int64 sx = m.x0 + m.xx * static_cast<int64>(ox) + m.xy * static_cast<int64>(oy);
            int64 sy = m.y0 + m.yx * static_cast<int64>(ox) + m.yy * static_cast<int64>(oy);
            return src.pixels + sy * pitch + sx * 4;
        };

        // rows of the output are rows of the source

        if(m.yx == 0 && m.xx == 1) {
            for(uint r = 0; r < h; ++r) {
                memcpy(dst + dst_pitch * r, source(x, y + r), w * 4llu);
            }
            return;
        }

        if(m.yx == 0 && m.xx == -1) {
            for(uint r = 0; r < h; ++r) {
                uint32 const *s = reinterpret_cast<uint32 const *>(source(x, y + r));
                uint32 *d = reinterpret_cast<uint32 *>(dst + dst_pitch * r);
                for(uint i = 0; i < w; ++i) {
                    *d++ = *s--;
                }
            }
            return;
        }

        // rows of the output are columns of the source: do it in blocks to be kind to the cache

        int64 const step = m.xx * 4 + m.yx * pitch;

        uint constexpr block = 64;

        for(uint by = 0; by < h; by += block) {
            uint bh = std::min(block, h - by);
            for(uint bx = 0; bx < w; bx += block) {
                uint bw = std::min(block, w - bx);
                for(uint r = 0; r < bh; ++r) {
                    byte const *s = source(x + bx, y + by + r);
                    uint32 *d = reinterpret_cast<uint32 *>(dst + dst_pitch * (by + r)) + bx;
                    for(uint i = 0; i < bw; ++i) {
                        *d++ = *reinterpret_cast<uint32 const *>(s);
                        s += step;
                    }
                }
            }
        }
    }

    //////////////////////////////////////////////////////////////////////
    // area-averaging downscale of BGRA pixels (separable: sum source rows into a float row,
    // then sum spans of that)

    HRESULT downscale_pixels(image_t const &src, uint dst_w, uint dst_h, std::vector<byte> &dst, uint &dst_pitch)
    {
        if(dst_w == 0 || dst_h == 0 || dst_w > src.width || dst_h > src.height) {
            return E_INVALIDARG;
        }

        dst_pitch = static_cast<uint>(bytes_per_row(dst_w));
        CHK_HR(resize_buffer(dst, static_cast<uint64>(dst_pitch) * dst_h));

        size_t const acc_len = static_cast<size_t>(src.width) * 4llu;
        CHK_HR(check_can_allocate(acc_len * sizeof(float)));
        std::unique_ptr<float[]> acc(new(std::nothrow) float[acc_len]);
        if(!acc) {
            return E_OUTOFMEMORY;
        }

        double const sx = static_cast<double>(src.width) / dst_w;
        double const sy = static_cast<double>(src.height) / dst_h;

        for(uint dy = 0; dy < dst_h; ++dy) {

            double const y0 = dy * sy;
            double const y1 = std::min<double>(src.height, (dy + 1) * sy);

            std::fill_n(acc.get(), acc_len, 0.0f);
            float total_y = 0;

            for(uint y = static_cast<uint>(y0); y < y1; ++y) {
                float wy = static_cast<float>(std::min<double>(y + 1, y1) - std::max<double>(y, y0));
                if(wy <= 0) {
                    continue;
                }
                byte const *row = src.pixels + static_cast<size_t>(src.row_pitch) * y;
                float *a = acc.get();
                if(!src.has_alpha) {
                    size_t const n = src.width * 4llu;
                    for(size_t i = 0; i < n; ++i) {
                        a[i] += wy * row[i];
                    }
                } else {
                    // colour weighted by alpha
                    for(uint x = 0; x < src.width; ++x) {
                        float const wa = wy * row[3];
                        a[0] += wa * row[0];
                        a[1] += wa * row[1];
                        a[2] += wa * row[2];
                        a[3] += wy * row[3];
                        a += 4;
                        row += 4;
                    }
                }
                total_y += wy;
            }

            byte *out = dst.data() + static_cast<size_t>(dst_pitch) * dy;

            for(uint dx = 0; dx < dst_w; ++dx) {

                double const x0 = dx * sx;
                double const x1 = std::min<double>(src.width, (dx + 1) * sx);

                float sum[4]{};
                float total_x = 0;

                for(uint x = static_cast<uint>(x0); x < x1; ++x) {
                    float wx = static_cast<float>(std::min<double>(x + 1, x1) - std::max<double>(x, x0));
                    if(wx <= 0) {
                        continue;
                    }
                    float const *a = acc.get() + x * 4llu;
                    for(int c = 0; c < 4; ++c) {
                        sum[c] += wx * a[c];
                    }
                    total_x += wx;
                }
                float scale = 1.0f / std::max(total_x * total_y, 1e-9f);
                if(src.has_alpha) {
                    // back to straight: divide the weighted colour by the total alpha
                    float const colour_scale = sum[3] > 0 ? 1.0f / sum[3] : 0.0f;
                    for(int c = 0; c < 3; ++c) {
                        *out++ = static_cast<byte>(std::clamp(sum[c] * colour_scale + 0.5f, 0.0f, 255.0f));
                    }
                    *out++ = static_cast<byte>(std::clamp(sum[3] * scale + 0.5f, 0.0f, 255.0f));
                    continue;
                }
                for(int c = 0; c < 4; ++c) {
                    *out++ = static_cast<byte>(std::clamp(sum[c] * scale + 0.5f, 0.0f, 255.0f));
                }
            }
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT make_overview(image_file *file)
    {
        if(file == null || !file->is_decoded()) {
            return E_INVALIDARG;
        }
        image_t const &img = file->img;

        file->overview_pixels.clear();
        file->overview_pixels.shrink_to_fit();
        file->overview = {};

        if(img.width <= max_texture_size && img.height <= max_texture_size) {
            return S_OK;
        }

        SIZE s = constrain_dimensions(SIZE{ static_cast<LONG>(img.width), static_cast<LONG>(img.height) });

        LOG_INFO(L"Overview of {} is {}x{} ({}x{})", file->filename, s.cx, s.cy, img.width, img.height);

        image_t o{};
        o.width = s.cx;
        o.height = s.cy;
        o.has_alpha = img.has_alpha;
        CHK_HR(downscale_pixels(img, o.width, o.height, file->overview_pixels, o.row_pitch));
        o.pixels = file->overview_pixels.data();
        file->overview = o;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT init_filetypes()
    {
        CHK_HR(enum_codecs(WICEncoder, save_filetypes));
        CHK_HR(enum_codecs(WICDecoder, load_filetypes));

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // get width, height in pixels and size of output in bytes for an image file

    HRESULT get_size(std::wstring const &filename, uint32 &width, uint32 &height, uint64 &total_size)
    {
        auto wic = get_wic();

        if(wic == null) {
            return E_NOINTERFACE;
        }

        // open the handle ourselves so we can suppress LastAccessTime updates during prefetch probes
        DWORD const share_mode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        HANDLE file_handle = CreateFileW(
            filename.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, share_mode, null, OPEN_EXISTING, 0, null);
        if(file_handle == INVALID_HANDLE_VALUE) {
            file_handle = CreateFileW(filename.c_str(), GENERIC_READ, share_mode, null, OPEN_EXISTING, 0, null);
        }
        if(file_handle == INVALID_HANDLE_VALUE) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        DEFER(CloseHandle(file_handle));

        FILETIME no_access_update{ 0xffffffffu, 0xffffffffu };
        (void)SetFileTime(file_handle, null, &no_access_update, null);

        ComPtr<IWICBitmapDecoder> decoder;
        CHK_HR(wic->CreateDecoderFromFileHandle(
            reinterpret_cast<ULONG_PTR>(file_handle), null, WICDecodeMetadataCacheOnDemand, &decoder));

        // assumption here is that GetFrame() does _NOT_ actually decode the pixels...
        // that's what the docs seem to say, but... well, here's hoping

        ComPtr<IWICBitmapFrameDecode> frame;
        CHK_HR(decoder->GetFrame(0, &frame));

        uint w, h;

        CHK_HR(frame->GetSize(&w, &h));

        SIZE s = decoded_dimensions(w, h);

        width = static_cast<uint32>(s.cx);
        height = static_cast<uint32>(s.cy);

        total_size = bytes_per_row(width) * static_cast<uint64>(height) + overview_bytes(s);

        return S_OK;
    }

    /////////////////////////////////////////////////////////////////////
    // copy image as a png to the clipboard

    HRESULT encode_png_to_hglobal(byte const *pixels, uint w, uint h, HGLOBAL *result)
    {
        if(pixels == null || result == null || w == 0 || h == 0) {
            return E_INVALIDARG;
        }
        *result = null;

        auto wic = get_wic();

        if(wic == null) {
            return E_NOINTERFACE;
        }

        ComPtr<IWICBitmapEncoder> png_encoder;
        CHK_HR(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, png_encoder.GetAddressOf()));

        ComPtr<IStream> stream;

        stream.Attach(SHCreateMemStream(nullptr, 0));

        if(!stream) {
            return E_OUTOFMEMORY;
        }

        CHK_HR(png_encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache));

        ComPtr<IPropertyBag2> property_bag;
        ComPtr<IWICBitmapFrameEncode> frame;

        CHK_HR(png_encoder->CreateNewFrame(frame.GetAddressOf(), property_bag.GetAddressOf()));

        CHK_HR(frame->Initialize(property_bag.Get()));

        CHK_HR(frame->SetSize(w, h));

        auto format = GUID_WICPixelFormat32bppBGRA;
        auto requested_format = format;

        // encoder sets format to the best one it can manage
        CHK_HR(frame->SetPixelFormat(&format));

        if(format != requested_format) {
            LOG_ERROR(L"Can't encode as PNG, format not supported");
            return E_FAIL;
        }

        uint64 const total = bytes_per_row(w) * h;
        if(total > UINT32_MAX) {
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        }
        UINT stride = static_cast<UINT>(bytes_per_row(w));
        UINT img_size = static_cast<UINT>(total);
        CHK_HR(frame->WritePixels(h, stride, img_size, const_cast<BYTE *>(pixels)));

        CHK_HR(frame->Commit());
        CHK_HR(png_encoder->Commit());

        uint64_t stream_size;

        CHK_HR(stream->Seek({ 0 }, STREAM_SEEK_END, reinterpret_cast<ULARGE_INTEGER *>(&stream_size)));
        CHK_HR(stream->Seek({ 0 }, STREAM_SEEK_SET, nullptr));

        if(stream_size > UINT32_MAX) {
            return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        }

        HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, static_cast<SIZE_T>(stream_size));

        if(data == null) {
            return E_OUTOFMEMORY;
        }

        byte *buffer = reinterpret_cast<byte *>(GlobalLock(data));

        if(buffer == null) {
            HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
            GlobalFree(data);
            return hr;
        }

        ULONG got = 0;
        HRESULT hr = stream->Read(buffer, static_cast<ULONG>(stream_size), &got);

        GlobalUnlock(data);

        if(SUCCEEDED(hr) && got != stream_size) {
            hr = E_FAIL;
        }
        if(FAILED(hr)) {
            GlobalFree(data);
            return hr;
        }

        *result = data;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // Decode an image into a pixel buffer and get dimensions

    HRESULT decode(image_file *file)
    {
        LOG_DEBUG(L"DECODE {}", file->filename);

        byte const *bytes = file->bytes.data();
        size_t file_size = file->bytes.size();

        if(file_size == 0) {
            return HRESULT_FROM_WIN32(ERROR_FILE_CORRUPT);
        }

        if(bytes == null) {
            return E_INVALIDARG;
        }

        // WIC can't open anything bigger than 4GB (IWICStream::InitializeFromMemory takes a DWORD)
        if(file_size > UINT32_MAX) {
            return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        }

        auto wic = get_wic();

        if(!wic) {
            return E_NOINTERFACE;
        }

        // get frame decoder

        ComPtr<IWICStream> stream;
        CHK_HR(wic->CreateStream(&stream));

        CHK_HR(stream->InitializeFromMemory(const_cast<byte *>(bytes), (DWORD)file_size));

        ComPtr<IWICBitmapDecoder> decoder;
        WICDecodeOptions options = WICDecodeMetadataCacheOnDemand;
        CHK_HR(wic->CreateDecoderFromStream(stream.Get(), null, options, &decoder));

        ComPtr<IWICBitmapFrameDecode> frame;
        CHK_HR(decoder->GetFrame(0, &frame));

        // get EXIF tag for image orientation

        bool apply_exif = false;

        file->exif_orientation = PHOTO_ORIENTATION_NORMAL;
        file->orientation_pending = false;

        if(file->rotation_option != exif_option::exif_option_ignore) {

            ComPtr<IWICMetadataQueryReader> mqr;
            if(SUCCEEDED(frame->GetMetadataQueryReader(&mqr))) {

                // System.Photo.Orientation works across JPEG, TIFF, HEIF, WebP, JXR, PNG eXIf, RAW;
                // fall back to JPEG APP1 IFD tag 274 if needed
                PROPVARIANT var;
                PropVariantInit(&var);

                HRESULT orient_hr = mqr->GetMetadataByName(L"System.Photo.Orientation", &var);
                if(FAILED(orient_hr)) {
                    orient_hr = mqr->GetMetadataByName(L"/app1/ifd/{ushort=274}", &var);
                }

                if(SUCCEEDED(orient_hr)) {
                    if(var.vt == VT_UI2) {
                        file->exif_orientation = var.uiVal;
                        LOG_DEBUG(L"EXIF orientation for {} is {} (WIC transform {}, setting={})",
                                  file->filename,
                                  var.uiVal,
                                  (uint)convert_exif_to_wic_transform(var.uiVal),
                                  (uint)file->rotation_option);
                    }
                    (void)PropVariantClear(&var);
                }
            }

            if(convert_exif_to_wic_transform(file->exif_orientation) != WICBitmapTransformRotate0) {
                if(file->rotation_option == exif_option::exif_option_prompt) {
                    // decode as-is, the UI thread asks when (if) it's shown, see apply_orientation()
                    file->orientation_pending = true;
                } else {
                    apply_exif = true;
                }
            }
        }

        // line up any necessary transforms:

        // first upcast frame decoder to a bitmap source

        ComPtr<IWICBitmapSource> bmp_src;
        CHK_HR(frame.As(&bmp_src));

        // can it have transparency at all? if not, don't bother looking
        bool might_have_alpha = true;
        {
            WICPixelFormatGUID frame_format;
            ComPtr<IWICComponentInfo> info;
            ComPtr<IWICPixelFormatInfo2> format_info;
            BOOL transparency = TRUE;
            if(SUCCEEDED(frame->GetPixelFormat(&frame_format)) && SUCCEEDED(wic->CreateComponentInfo(frame_format, &info)) &&
               SUCCEEDED(info.As(&format_info)) && SUCCEEDED(format_info->SupportsTransparency(&transparency))) {
                might_have_alpha = transparency != FALSE;
            }
        }

        // 1. rescale if the decoded image would be too big to keep in memory

        uint w, h;

        CHK_HR(bmp_src->GetSize(&w, &h));

        SIZE src_size{ static_cast<LONG>(w), static_cast<LONG>(h) };
        SIZE dst_size = decoded_dimensions(src_size);

        file->source_width = w;
        file->source_height = h;
        file->downscaled_on_load = dst_size.cx != src_size.cx || dst_size.cy != src_size.cy;

        if(file->downscaled_on_load) {

            LOG_INFO(L"Rescaling {} from {}x{} to {}x{} (too big to keep at full resolution)",
                     file->filename,
                     src_size.cx,
                     src_size.cy,
                     dst_size.cx,
                     dst_size.cy);

            ComPtr<IWICBitmapScaler> scaler;
            CHK_HR(wic->CreateBitmapScaler(&scaler));

            WICBitmapInterpolationMode interp_mode = WICBitmapInterpolationModeFant;
            CHK_HR(scaler->Initialize(bmp_src.Get(), dst_size.cx, dst_size.cy, interp_mode));

            bmp_src.Attach(scaler.Detach());
        }

        // 2. colour management: embedded profile to sRGB (best effort, else as-is)

        {
            HRESULT hr = convert_to_srgb(wic.Get(), frame.Get(), bmp_src);
            if(FAILED(hr)) {
                LOG_WARN(L"Colour profile of {} not applied: {}", file->filename, windows_error_message(hr));
            } else if(hr == S_OK) {
                LOG_DEBUG(L"Colour profile of {} applied", file->filename);
            }
        }

        // 3. convert pixel format if necessary

        // Force 32 bpp BGRA dest format
        WICPixelFormatGUID dst_format = GUID_WICPixelFormat32bppBGRA;

        // get source pixel format
        WICPixelFormatGUID src_format;
        CHK_HR(bmp_src->GetPixelFormat(&src_format));

        if(dst_format != src_format) {

            ComPtr<IWICFormatConverter> fmt_converter;
            CHK_HR(wic->CreateFormatConverter(&fmt_converter));

            // some formats have > 4 channels, in which case we're out of luck

            BOOL can_convert = FALSE;
            CHK_HR(fmt_converter->CanConvert(src_format, dst_format, &can_convert));
            if(!can_convert) {
                return HRESULT_FROM_WIN32(ERROR_UNSUPPORTED_TYPE);
            }

            WICBitmapDitherType dither = WICBitmapDitherTypeErrorDiffusion;
            WICBitmapPaletteType palette = WICBitmapPaletteTypeMedianCut;
            CHK_HR(fmt_converter->Initialize(bmp_src.Get(), dst_format, dither, null, 0, palette));

            bmp_src.Attach(fmt_converter.Detach());
        }

        CHK_HR(bmp_src->GetSize(&w, &h));

        if(w == 0 || h == 0) {
            return E_UNEXPECTED;
        }

        // allocate output buffer

        uint64 t_row_pitch = bytes_per_row(w);
        uint64 total_bytes = t_row_pitch * h;

        if(t_row_pitch > UINT32_MAX) {
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        }

        CHK_HR(resize_buffer(file->pixels, total_bytes));

        // if anything fails, free the buffer on exit

        auto release_pixels = defer::deferred([&]() {
            file->pixels.clear();
            file->pixels.shrink_to_fit();
            file->img = {};
        });

        // actually get the pixels, in strips because CopyPixels can't do more than 4GB at once

        uint const strip_rows = rows_per_strip(t_row_pitch, h);

        LOG_DEBUG(L"DECODE {} {}x{} in strips of {} rows", file->filename, w, h, strip_rows);

        for(uint y = 0; y < h; y += strip_rows) {
            uint rows = std::min(strip_rows, h - y);
            WICRect r{ 0, static_cast<INT>(y), static_cast<INT>(w), static_cast<INT>(rows) };
            CHK_HR(bmp_src->CopyPixels(&r,
                                       static_cast<uint>(t_row_pitch),
                                       static_cast<uint>(t_row_pitch * rows),
                                       file->pixels.data() + t_row_pitch * y));
        }

        file->img.width = w;
        file->img.height = h;
        file->img.row_pitch = static_cast<uint>(t_row_pitch);
        file->img.pixels = file->pixels.data();
        file->img.has_alpha = might_have_alpha && any_transparency(file->img);

        // 4. apply exif orientation if necessary (done here rather than with a WIC flip rotator,
        // which is per-pixel slow without buffering and can't do more than 4GB)

        if(apply_exif) {

            pixel_mapping m = pixel_mapping::from_exif(w, h, file->exif_orientation);

            uint64 out_pitch = bytes_per_row(m.width);
            if(out_pitch > UINT32_MAX) {
                return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
            }
            std::vector<byte> oriented;
            CHK_HR(resize_buffer(oriented, out_pitch * m.height));

            copy_mapped(file->img, m, 0, 0, m.width, m.height, oriented.data(), out_pitch);

            file->pixels = std::move(oriented);
            file->img.width = m.width;
            file->img.height = m.height;
            file->img.row_pitch = static_cast<uint>(out_pitch);
            file->img.pixels = file->pixels.data();

            // source dimensions as displayed (rotated by 90/270?)
            if(m.xx == 0) {
                std::swap(file->source_width, file->source_height);
            }
        }

        CHK_HR(make_overview(file));

        // don't free the buffer now, it's full of good stuff

        release_pixels.cancel();

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // apply the EXIF orientation to already decoded pixels (prompt mode, user said yes)

    HRESULT apply_orientation(image_file *file)
    {
        if(file == null || !file->is_decoded()) {
            return E_INVALIDARG;
        }

        file->orientation_pending = false;

        if(convert_exif_to_wic_transform(file->exif_orientation) == WICBitmapTransformRotate0) {
            return S_OK;
        }

        image_t const &img = file->img;

        pixel_mapping m = pixel_mapping::from_exif(img.width, img.height, file->exif_orientation);

        uint64 row_pitch = bytes_per_row(m.width);
        if(row_pitch > UINT32_MAX) {
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        }

        std::vector<byte> pixels;
        CHK_HR(resize_buffer(pixels, row_pitch * m.height));

        copy_mapped(img, m, 0, 0, m.width, m.height, pixels.data(), row_pitch);

        if(m.xx == 0) {
            std::swap(file->source_width, file->source_height);
        }

        file->pixels = std::move(pixels);
        file->img.pixels = file->pixels.data();
        file->img.width = m.width;
        file->img.height = m.height;
        file->img.row_pitch = static_cast<uint>(row_pitch);

        // an overview is a downscale of the whole image, it's as quick to make a new one as transform it
        return make_overview(file);
    }

    //////////////////////////////////////////////////////////////////////
    // the encoder pulls the (flipped/rotated/cropped) pixels from a mapped_source, through a
    // format converter if the encoder wants a different format, in strips (one WriteSource
    // would ask for the whole image in one CopyPixels, which can't be more than 4GB)

    HRESULT encode_file(std::wstring const &filename,
                        GUID const &container_format,
                        image_t const &src,
                        pixel_mapping const &m,
                        std::vector<byte> const *source_file)
    {
        auto wic = get_wic();

        if(wic == null) {
            return E_NOINTERFACE;
        }

        ComPtr<IWICBitmapSource> bmp_src;
        bmp_src.Attach(new(std::nothrow) mapped_source(src, m));
        if(bmp_src.Get() == null) {
            return E_OUTOFMEMORY;
        }

        ComPtr<IWICStream> file_stream;
        CHK_HR(wic->CreateStream(&file_stream));
        CHK_HR(file_stream->InitializeFromFilename(filename.c_str(), GENERIC_WRITE));

        ComPtr<IWICBitmapEncoder> encoder;
        CHK_HR(wic->CreateEncoder(container_format, NULL, &encoder));
        CHK_HR(encoder->Initialize(file_stream.Get(), WICBitmapEncoderNoCache));

        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> property_bag;
        CHK_HR(encoder->CreateNewFrame(&frame, &property_bag));
        CHK_HR(frame->Initialize(NULL));

        CHK_HR(frame->SetSize(m.width, m.height));

        // best effort: copy resolution and (JPEG to JPEG) EXIF from the original file
        if(source_file != null && !source_file->empty()) {
            HRESULT hr = copy_metadata(wic.Get(), *source_file, container_format, frame.Get(), m.width, m.height);
            if(FAILED(hr)) {
                LOG_INFO(L"Metadata not copied to {}: {}", filename, windows_error_message(hr));
            }
        }

        WICPixelFormatGUID pixel_format = GUID_WICPixelFormat32bppBGRA;

        CHK_HR(frame->SetPixelFormat(&pixel_format));

        if(pixel_format != GUID_WICPixelFormat32bppBGRA) {

            ComPtr<IWICFormatConverter> format_converter;
            CHK_HR(wic->CreateFormatConverter(&format_converter));

            ComPtr<IWICPalette> palette;
            WICBitmapPaletteType palette_type = WICBitmapPaletteTypeCustom;
            WICBitmapDitherType dither_type = WICBitmapDitherTypeNone;
            double alpha_threshold = 0.0;

            bool is_indexed = false;
            ComPtr<IWICComponentInfo> comp_info;
            if(SUCCEEDED(wic->CreateComponentInfo(pixel_format, &comp_info))) {
                ComPtr<IWICPixelFormatInfo2> fmt_info2;
                WICPixelFormatNumericRepresentation rep = WICPixelFormatNumericRepresentationUnspecified;
                if(SUCCEEDED(comp_info.As(&fmt_info2)) && SUCCEEDED(fmt_info2->GetNumericRepresentation(&rep))) {
                    is_indexed = (rep == WICPixelFormatNumericRepresentationIndexed);
                }
            }
            if(!is_indexed) {
                is_indexed = (pixel_format == GUID_WICPixelFormat8bppIndexed ||
                              pixel_format == GUID_WICPixelFormat4bppIndexed ||
                              pixel_format == GUID_WICPixelFormat2bppIndexed ||
                              pixel_format == GUID_WICPixelFormat1bppIndexed);
            }

            if(is_indexed) {
                uint max_colors = 256;
                if(pixel_format == GUID_WICPixelFormat4bppIndexed) {
                    max_colors = 16;
                } else if(pixel_format == GUID_WICPixelFormat2bppIndexed) {
                    max_colors = 4;
                } else if(pixel_format == GUID_WICPixelFormat1bppIndexed) {
                    max_colors = 2;
                }
                BOOL add_transparent = src.has_alpha ? TRUE : FALSE;
                CHK_HR(wic->CreatePalette(&palette));
                CHK_HR(palette->InitializeFromBitmap(bmp_src.Get(), max_colors, add_transparent));
                CHK_HR(frame->SetPalette(palette.Get()));
                dither_type = WICBitmapDitherTypeErrorDiffusion;
                alpha_threshold = add_transparent ? 50.0 : 0.0;
            }

            CHK_HR(format_converter->Initialize(
                bmp_src.Get(), pixel_format, dither_type, palette.Get(), alpha_threshold, palette_type));

            bmp_src.Attach(format_converter.Detach());
        }

        // successive WriteSource calls add successive rows

        uint const strip_rows = rows_per_strip(bytes_per_row(m.width), m.height);

        for(uint y = 0; y < m.height; y += strip_rows) {
            uint rows = std::min(strip_rows, m.height - y);
            WICRect r{ 0, static_cast<INT>(y), static_cast<INT>(m.width), static_cast<INT>(rows) };
            CHK_HR(frame->WriteSource(bmp_src.Get(), &r));
        }

        CHK_HR(frame->Commit());
        CHK_HR(encoder->Commit());

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // write to a temp file next to the target then swap it in, so a failed or interrupted
    // save doesn't destroy the original

    HRESULT save(std::wstring const &filename,
                 image_t const &src,
                 pixel_mapping const &m,
                 std::vector<byte> const *source_file)
    {
        if(src.pixels == null || !mapping_in_bounds(m, src.width, src.height)) {
            return E_INVALIDARG;
        }

        std::wstring extension;
        CHK_HR(file::get_extension(filename, extension));
        extension = make_lowercase(extension);

        auto f = save_filetypes.container_formats.find(extension);
        if(f == save_filetypes.container_formats.end()) {
            return WEB_E_UNSUPPORTED_FORMAT;    // unknown format
        }

        static std::atomic<uint64> save_seq{ 0 };
        uint64 seq = ++save_seq;
        DWORD pid = GetCurrentProcessId();

        std::wstring target_name;
        if(FAILED(file::get_full_path(filename, target_name))) {
            target_name = filename;
        }

        std::wstring temp_name = std::format(L"{}.{}.{}.ivtmp", target_name, pid, seq);
        if(temp_name.size() >= MAX_PATH - 4 && !target_name.starts_with(L"\\\\?\\")) {
            if(target_name.starts_with(L"\\\\")) {
                target_name = L"\\\\?\\UNC\\" + target_name.substr(2);
            } else {
                target_name = L"\\\\?\\" + target_name;
            }
            temp_name = std::format(L"{}.{}.{}.ivtmp", target_name, pid, seq);
        }

        HRESULT hr = encode_file(temp_name, f->second, src, m, source_file);

        if(SUCCEEDED(hr)) {
            if(GetFileAttributesW(target_name.c_str()) != INVALID_FILE_ATTRIBUTES) {
                // keeps the original's attributes, ACL, creation time etc; fall back to MoveFileExW
                // on filesystems (e.g. FAT/SMB) where ReplaceFileW isn't supported
                if(!ReplaceFileW(target_name.c_str(),
                                 temp_name.c_str(),
                                 null,
                                 REPLACEFILE_IGNORE_MERGE_ERRORS | REPLACEFILE_IGNORE_ACL_ERRORS,
                                 null,
                                 null)) {
                    DWORD rep_err = GetLastError();
                    if(!MoveFileExW(
                           temp_name.c_str(), target_name.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                        hr = HRESULT_FROM_WIN32(GetLastError());
                        LOG_ERROR(L"ReplaceFile ({}) and MoveFileEx {} failed: {}",
                                  rep_err,
                                  filename,
                                  windows_error_message(hr));
                    }
                }
            } else if(!MoveFileExW(temp_name.c_str(), target_name.c_str(), MOVEFILE_WRITE_THROUGH)) {
                hr = HRESULT_FROM_WIN32(GetLastError());
            }
        }

        if(FAILED(hr)) {
            DeleteFileW(temp_name.c_str());
        }
        return hr;
    }

    //////////////////////////////////////////////////////////////////////
    // create a d3d texture for an image

    HRESULT create_texture(ID3D11Device *d3d_device,
                           ID3D11DeviceContext *d3d_context,
                           ID3D11Texture2D **texture,
                           ID3D11ShaderResourceView **srv,
                           image_file const *file)
    {
        if(d3d_device == null || d3d_context == null || texture == null || srv == null || file == null) {
            return E_INVALIDARG;
        }

        image_t const &image = file->img;

        // object state
        if(image.pixels == null || image.width == 0 || image.height == 0 || image.row_pitch == 0) {
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;

        // See if format supports auto-gen mipmaps (varies by feature level, but guaranteed for
        // BGRA32/D3D11 which we're using so this is kind of redundant)

        bool autogen = false;
        UINT format_support = 0;
        if(SUCCEEDED(d3d_device->CheckFormatSupport(format, &format_support))) {
            if((format_support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN) != 0) {
                autogen = true;
            }
        }

        // too big for the GPU? use the overview (the renderer draws full resolution tiles over
        // it when zoomed in). decode() makes it, but if it's not there for some reason make a
        // temporary one

        std::vector<byte> scaled_pixels;
        image_t scaled{};
        image_t const *src = &image;

        if(image.width > max_texture_size || image.height > max_texture_size) {

            if(file->overview.pixels != null) {

                src = &file->overview;

            } else {

                SIZE s = constrain_dimensions(SIZE{ static_cast<LONG>(image.width), static_cast<LONG>(image.height) });

                LOG_INFO(L"Texture downscaled from {}x{} to {}x{}", image.width, image.height, s.cx, s.cy);

                scaled.width = s.cx;
                scaled.height = s.cy;
                scaled.has_alpha = image.has_alpha;
                CHK_HR(downscale_pixels(image, scaled.width, scaled.height, scaled_pixels, scaled.row_pitch));
                scaled.pixels = scaled_pixels.data();
                src = &scaled;
            }
        }

        // Create texture

        CD3D11_TEXTURE2D_DESC desc(format, src->width, src->height);

        CD3D11_SHADER_RESOURCE_VIEW_DESC SRVDesc(D3D11_SRV_DIMENSION_TEXTURE2D, desc.Format);

        D3D11_SUBRESOURCE_DATA initData;
        initData.pSysMem = src->pixels;
        initData.SysMemPitch = src->row_pitch;
        initData.SysMemSlicePitch = 0;

        D3D11_SUBRESOURCE_DATA *id = &initData;

        // the texture is premultiplied (see ps_texture.hlsl), so transparent images are uploaded
        // through a premultiplying strip buffer
        bool const premultiplied_upload = src->has_alpha;

        desc.MipLevels = 1;
        SRVDesc.Texture2D.MipLevels = 1;

        if(autogen) {
            desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
            desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            desc.MipLevels = 0u;
            SRVDesc.Texture2D.MipLevels = (uint)-1;
        }
        if(autogen || premultiplied_upload) {
            id = null;
        }

        ComPtr<ID3D11Texture2D> tex;
        CHK_HR(d3d_device->CreateTexture2D(&desc, id, &tex));

        ComPtr<ID3D11ShaderResourceView> texture_view;
        CHK_HR(d3d_device->CreateShaderResourceView(tex.Get(), &SRVDesc, &texture_view));

        if(premultiplied_upload) {
            uint const pitch = src->width * 4;
            uint const strip_rows = std::max(1u, (16u << 20) / pitch);
            std::vector<byte> strip;
            CHK_HR(resize_buffer(strip, static_cast<uint64>(pitch) * std::min(strip_rows, src->height)));
            for(uint y = 0; y < src->height; y += strip_rows) {
                uint const rows = std::min(strip_rows, src->height - y);
                for(uint r = 0; r < rows; ++r) {
                    byte const *s = src->pixels + static_cast<size_t>(src->row_pitch) * (y + r);
                    byte *d = strip.data() + static_cast<size_t>(pitch) * r;
                    for(uint x = 0; x < src->width; ++x) {
                        uint const a = s[3];
                        d[0] = premultiply(s[0], a);
                        d[1] = premultiply(s[1], a);
                        d[2] = premultiply(s[2], a);
                        d[3] = static_cast<byte>(a);
                        s += 4;
                        d += 4;
                    }
                }
                D3D11_BOX box{ 0, y, 0, src->width, y + rows, 1 };
                d3d_context->UpdateSubresource(tex.Get(), 0, &box, strip.data(), pitch, 0);
            }
        } else if(autogen) {
            d3d_context->UpdateSubresource(tex.Get(), 0, null, src->pixels, src->row_pitch, 0);
        }

        if(autogen) {
            d3d_context->GenerateMips(texture_view.Get());
        }

        *texture = tex.Detach();
        *srv = texture_view.Detach();

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT can_load_file_extension(std::wstring const &extension, bool &is_supported)
    {
        std::wstring ext = make_lowercase(extension);

        auto found = load_filetypes.container_formats.find(ext);
        is_supported = found != load_filetypes.container_formats.end();

        return S_OK;
    }
}
