//////////////////////////////////////////////////////////////////////
// full resolution tiles for images bigger than the GPU's max texture size (16384)
//
// The whole image is always drawn from the overview texture (a downscaled copy which fits),
// when it's shown bigger than the overview this draws tiles over it:
//
// - level L tiles are the image downscaled by 2^L (box filter), L chosen so a level texel is
//   between 1 and 2 screen pixels (or exactly 1 image pixel when zoomed in past 1:1)
// - each tile is tile_size texels square plus a gutter of tile_gutter texels all round
//   (copied from the neighbours, edge pixels replicated outside the image), so linear
//   filtering and the few mip levels each tile has are seamless across tile edges
// - tiles are made on worker threads from the image pixels and uploaded on the UI thread,
//   at most a few per frame. Visible tiles first (nearest the middle first), then a ring
//   around them if there's room
// - textures are kept up to a VRAM budget, least recently drawn are dropped first (but
//   never ones which are on screen)

#pragma once

namespace imageview::tiles
{
    //////////////////////////////////////////////////////////////////////

    uint constexpr tile_size = 2048;
    uint constexpr tile_gutter = 16;
    uint constexpr tile_texture_size = tile_size + tile_gutter * 2;
    uint constexpr tile_mip_levels = 4;
    uint64 constexpr default_vram_budget = 512llu << 20;
    int constexpr max_uploads_per_frame = 4;

    //////////////////////////////////////////////////////////////////////
    // where the image is being drawn

    struct view_t
    {
        rect_f image_rect;           // screen rect the whole (flipped/rotated) image is drawn in
        float viewport_width;        // screen size
        float viewport_height;
        matrix texture_transform;    // display uv -> image uv (as used by the vertex shader)
        bool rotated;                // rotated 90/270 (display width is image height)
    };

    //////////////////////////////////////////////////////////////////////
    // draw this texture in this screen rect with this texture_transform (unit quad -> tile uv)

    struct draw_item_t
    {
        ID3D11ShaderResourceView *srv;
        rect_f screen_rect;
        matrix texture_transform;
    };

    //////////////////////////////////////////////////////////////////////

    struct stats_t
    {
        int level{ -1 };               // level being drawn, -1 if not using tiles
        int visible{ 0 };              // tiles needed to cover the screen at that level
        int visible_resident{ 0 };     // ... of which are ready
        int resident{ 0 };             // textures in VRAM
        int queued{ 0 };               // waiting for a worker
        int in_flight{ 0 };            // being made by a worker
        int ready{ 0 };                // made, waiting to be uploaded
        int drawn{ 0 };                // drawn in the last frame
        uint64 vram_bytes{ 0 };
        uint64 vram_budget{ 0 };
        uint64 uploads{ 0 };           // total since set_image
        uint64 evictions{ 0 };         // total since set_image
        uint64 discarded{ 0 };         // made but not wanted by the time they arrived
    };

    //////////////////////////////////////////////////////////////////////

    struct tile_renderer
    {
        // notify_window gets notify_message posted when a tile is ready to upload
        HRESULT init(HWND notify_window, UINT notify_message);

        // stop the workers (call clear() first)
        void shutdown();

        // tile this image (img.pixels must stay valid until clear() or set_image() again)
        // does nothing (no tiles) if it fits in a texture
        void set_image(image::image_t const &img, uint overview_width, uint overview_height);

        // forget the image: cancels queued work and waits for any running work to finish, so
        // the pixels can be freed/changed as soon as it returns
        void clear();

        // device lost: drop all textures (they'll be remade when needed)
        void release_gpu();

        // upload some ready tiles, work out what's needed for this view and ask for it, and
        // get the list of things to draw (in order)
        HRESULT update(ID3D11Device *device,
                       ID3D11DeviceContext *context,
                       view_t const &view,
                       std::vector<draw_item_t> &draw_list);

        // ready tiles are waiting to be uploaded (so keep rendering frames)
        bool upload_pending();

        // anything visible still being made or waiting to be uploaded
        bool loading();

        stats_t stats();

        uint64 vram_budget{ default_vram_budget };

        ~tile_renderer();

    private:
        struct impl;
        impl *p{ null };
    };
}
