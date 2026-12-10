//////////////////////////////////////////////////////////////////////
// full resolution tiles for images bigger than the GPU's max texture size, see tiles.h

#include "pch.h"

LOG_CONTEXT("tiles");

//////////////////////////////////////////////////////////////////////

namespace
{
    using imageview::image::image_t;
    using imageview::tiles::tile_gutter;
    using imageview::tiles::tile_mip_levels;
    using imageview::tiles::tile_size;
    using imageview::tiles::tile_texture_size;

    //////////////////////////////////////////////////////////////////////
    // tile id: level, column, row

    using key_t = uint64;

    key_t make_key(int level, uint tx, uint ty)
    {
        return (static_cast<uint64>(level) << 56) | (static_cast<uint64>(tx) << 28) | ty;
    }

    int key_level(key_t k)
    {
        return static_cast<int>(k >> 56);
    }

    uint key_x(key_t k)
    {
        return static_cast<uint>((k >> 28) & 0xfffffff);
    }

    uint key_y(key_t k)
    {
        return static_cast<uint>(k & 0xfffffff);
    }

    //////////////////////////////////////////////////////////////////////
    // VRAM used by a tile texture (with its mips)

    uint64 constexpr tile_bytes = static_cast<uint64>(tile_texture_size) * tile_texture_size * 4 * 4 / 3;

    //////////////////////////////////////////////////////////////////////
    // a 2x2 + translation affine map in doubles (row vector convention, like the shader)

    struct affine
    {
        double m11, m12, m21, m22, tx, ty;

        static affine from(matrix const &m)
        {
            XMFLOAT4X4 f;
            XMStoreFloat4x4(&f, m);
            return { f._11, f._12, f._21, f._22, f._41, f._42 };
        }

        void apply(double x, double y, double &ox, double &oy) const
        {
            ox = x * m11 + y * m21 + tx;
            oy = x * m12 + y * m22 + ty;
        }

        affine inverse() const
        {
            double det = m11 * m22 - m12 * m21;
            if(fabs(det) < 1e-12) {
                det = 1;
            }
            affine r{ m22 / det, -m12 / det, -m21 / det, m11 / det, 0, 0 };
            r.tx = -(tx * r.m11 + ty * r.m21);
            r.ty = -(tx * r.m12 + ty * r.m22);
            return r;
        }
    };
}

//////////////////////////////////////////////////////////////////////

namespace imageview::tiles
{
    //////////////////////////////////////////////////////////////////////

    struct tile_renderer::impl
    {
        HWND window{ null };
        UINT message{ 0 };

        //////////////////////////////////////////////////////////////////////
        // shared with the workers, protected by mutex

        std::mutex mutex;
        std::condition_variable work_cv;    // workers wait on this for work
        std::condition_variable idle_cv;    // clear() waits on this for workers to finish

        bool quit{ false };
        uint64 generation{ 0 };    // bumped when the image changes, stale work is discarded
        image_t img{};
        bool active{ false };      // image is big enough to need tiles

        std::deque<key_t> queue;
        std::unordered_set<key_t> in_flight;
        std::unordered_set<key_t> failed;

        struct ready_t
        {
            key_t key;
            std::vector<byte> pixels;
        };

        std::deque<ready_t> ready;

        uint64 discarded{ 0 };

        // so workers can check if they should give up without taking the lock
        std::atomic<uint64> current_generation{ 0 };

        std::vector<std::thread> workers;

        //////////////////////////////////////////////////////////////////////
        // UI thread only

        struct tile_t
        {
            ComPtr<ID3D11Texture2D> texture;
            ComPtr<ID3D11ShaderResourceView> srv;
            uint64 last_used{ 0 };
        };

        std::unordered_map<key_t, tile_t> resident;
        std::vector<tile_t> spare;    // textures from dropped tiles, for reuse

        uint64 frame{ 0 };
        uint overview_width{ 0 };
        uint overview_height{ 0 };

        stats_t st;

        //////////////////////////////////////////////////////////////////////
        // make a tile's pixels (worker thread)
        // texel (c, r) of level L tile (tx, ty) is the average of the 2^L * 2^L block of image
        // maximum mip level (2^8 = 256x downscale; keeps xs <= 1 MiB and avoids shift/overflow)
        static int constexpr max_tile_level = 8;

        // pixels at ((tx * tile_size - gutter + c) * 2^L, ...), clamped to the image edges

        bool build_tile(image_t const &im, key_t k, uint64 gen, std::vector<byte> &out)
        {
            uint const S = tile_texture_size;
            int const level = key_level(k);
            if(level < 0 || level > max_tile_level || im.pixels == null || im.width == 0 || im.height == 0) {
                return false;
            }
            uint const scale = 1u << level;

            if(FAILED(resize_buffer(out, static_cast<uint64>(S) * S * 4))) {
                LOG_ERROR(L"Can't allocate tile buffer");
                return false;
            }

            int64 const ox = static_cast<int64>(key_x(k)) * tile_size - tile_gutter;
            int64 const oy = static_cast<int64>(key_y(k)) * tile_size - tile_gutter;

            int64 const max_x = static_cast<int64>(im.width) - 1;
            int64 const max_y = static_cast<int64>(im.height) - 1;

            // byte offset in a row of each source column
            std::vector<size_t> xs(static_cast<size_t>(S) * scale);
            for(uint c = 0; c < S; ++c) {
                for(uint j = 0; j < scale; ++j) {
                    int64 sx = std::clamp<int64>((ox + c) * scale + j, 0, max_x);
                    xs[static_cast<size_t>(c) * scale + j] = static_cast<size_t>(sx) * 4;
                }
            }

            std::vector<uint64> acc;
            if(scale > 1) {
                acc.resize(static_cast<size_t>(S) * 4);
            }

            uint const shift = static_cast<uint>(level) * 2;
            uint64 const round = (1llu << shift) >> 1;

            for(uint r = 0; r < S; ++r) {

                if((r & 31) == 0 && current_generation.load(std::memory_order_relaxed) != gen) {
                    return false;
                }

                byte *d = out.data() + static_cast<size_t>(S) * 4 * r;
                int64 const ly = oy + r;

                if(scale == 1) {
                    byte const *row = im.pixels + static_cast<size_t>(std::clamp<int64>(ly, 0, max_y)) * im.row_pitch;
                    if(!im.has_alpha) {
                        uint32 *d32 = reinterpret_cast<uint32 *>(d);
                        for(uint c = 0; c < S; ++c) {
                            d32[c] = *reinterpret_cast<uint32 const *>(row + xs[c]);
                        }
                    } else {
                        for(uint c = 0; c < S; ++c) {
                            byte const *px = row + xs[c];
                            uint const a = px[3];
                            *d++ = image::premultiply(px[0], a);
                            *d++ = image::premultiply(px[1], a);
                            *d++ = image::premultiply(px[2], a);
                            *d++ = static_cast<byte>(a);
                        }
                    }
                    continue;
                }

                std::fill(acc.begin(), acc.end(), 0llu);

                for(uint j = 0; j < scale; ++j) {
                    int64 sy = std::clamp<int64>(ly * scale + j, 0, max_y);
                    byte const *row = im.pixels + static_cast<size_t>(sy) * im.row_pitch;
                    size_t const *x = xs.data();
                    uint64 *a = acc.data();
                    if(!im.has_alpha) {
                        for(uint c = 0; c < S; ++c) {
                            for(uint i = 0; i < scale; ++i) {
                                byte const *px = row + *x++;
                                a[0] += px[0];
                                a[1] += px[1];
                                a[2] += px[2];
                                a[3] += px[3];
                            }
                            a += 4;
                        }
                    } else {
                        // premultiplied sums: colour * alpha (64-bit accumulator cannot overflow)
                        for(uint c = 0; c < S; ++c) {
                            for(uint i = 0; i < scale; ++i) {
                                byte const *px = row + *x++;
                                uint64 const al = px[3];
                                a[0] += static_cast<uint64>(px[0]) * al;
                                a[1] += static_cast<uint64>(px[1]) * al;
                                a[2] += static_cast<uint64>(px[2]) * al;
                                a[3] += al;
                            }
                            a += 4;
                        }
                    }
                }
                if(!im.has_alpha) {
                    for(size_t i = 0; i < acc.size(); ++i) {
                        d[i] = static_cast<byte>((acc[i] + round) >> shift);
                    }
                } else {
                    uint64 const div = 255llu << shift;
                    for(size_t i = 0; i < acc.size(); i += 4) {
                        d[i + 0] = static_cast<byte>((acc[i + 0] + div / 2) / div);
                        d[i + 1] = static_cast<byte>((acc[i + 1] + div / 2) / div);
                        d[i + 2] = static_cast<byte>((acc[i + 2] + div / 2) / div);
                        d[i + 3] = static_cast<byte>((acc[i + 3] + round) >> shift);
                    }
                }
            }
            return true;
        }

        //////////////////////////////////////////////////////////////////////

        void worker()
        {
            std::unique_lock lock(mutex);

            while(true) {

                work_cv.wait(lock, [&]() { return quit || !queue.empty(); });

                if(quit) {
                    return;
                }

                key_t k = queue.front();
                queue.pop_front();

                uint64 gen = generation;
                image_t im = img;
                in_flight.insert(k);

                lock.unlock();

                std::vector<byte> pixels;
                bool ok = build_tile(im, k, gen, pixels);

                lock.lock();

                in_flight.erase(k);

                if(gen == generation) {
                    if(ok) {
                        ready.push_back({ k, std::move(pixels) });
                        PostMessageW(window, message, 0, 0);
                    } else {
                        failed.insert(k);
                    }
                }

                idle_cv.notify_all();
            }
        }

        //////////////////////////////////////////////////////////////////////
        // put a tile's texture back in the spare pile

        void drop_tile(tile_t &&t)
        {
            if(spare.size() < 8) {
                spare.push_back(std::move(t));
            }
        }

        //////////////////////////////////////////////////////////////////////

        HRESULT upload(ID3D11Device *device, ID3D11DeviceContext *context, ready_t const &r)
        {
            tile_t t;

            if(!spare.empty()) {
                t = std::move(spare.back());
                spare.pop_back();
            } else {
                CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_B8G8R8A8_UNORM,
                                           tile_texture_size,
                                           tile_texture_size,
                                           1,
                                           tile_mip_levels,
                                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                                           D3D11_USAGE_DEFAULT,
                                           0,
                                           1,
                                           0,
                                           D3D11_RESOURCE_MISC_GENERATE_MIPS);
                CHK_HR(device->CreateTexture2D(&desc, null, &t.texture));
                CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, desc.Format);
                CHK_HR(device->CreateShaderResourceView(t.texture.Get(), &srv_desc, &t.srv));
            }

            context->UpdateSubresource(t.texture.Get(), 0, null, r.pixels.data(), tile_texture_size * 4, 0);
            context->GenerateMips(t.srv.Get());

            t.last_used = frame;
            resident[r.key] = std::move(t);
            st.uploads += 1;
            return S_OK;
        }

        //////////////////////////////////////////////////////////////////////
        // image pixel rect covered by a tile (not including the gutter)

        void tile_image_rect(key_t k, double &x0, double &y0, double &x1, double &y1)
        {
            uint64 const span = static_cast<uint64>(tile_size) << key_level(k);
            x0 = static_cast<double>(key_x(k) * span);
            y0 = static_cast<double>(key_y(k) * span);
            x1 = static_cast<double>(std::min<uint64>((key_x(k) + 1) * span, img.width));
            y1 = static_cast<double>(std::min<uint64>((key_y(k) + 1) * span, img.height));
        }

        //////////////////////////////////////////////////////////////////////
        // where to draw a tile and how to map the unit quad to the tile texture

        draw_item_t make_draw_item(key_t k, tile_t const &t, view_t const &view, affine const &m, affine const &m_inv)
        {
            double x0, y0, x1, y1;
            tile_image_rect(k, x0, y0, x1, y1);

            double const W = img.width;
            double const H = img.height;

            // tile corners in display uv
            double dx[4], dy[4];
            m_inv.apply(x0 / W, y0 / H, dx[0], dy[0]);
            m_inv.apply(x1 / W, y0 / H, dx[1], dy[1]);
            m_inv.apply(x0 / W, y1 / H, dx[2], dy[2]);
            m_inv.apply(x1 / W, y1 / H, dx[3], dy[3]);

            double d0x = std::min({ dx[0], dx[1], dx[2], dx[3] });
            double d1x = std::max({ dx[0], dx[1], dx[2], dx[3] });
            double d0y = std::min({ dy[0], dy[1], dy[2], dy[3] });
            double d1y = std::max({ dy[0], dy[1], dy[2], dy[3] });

            rect_f const &r = view.image_rect;

            draw_item_t item;
            item.srv = t.srv.Get();
            item.screen_rect.x = static_cast<float>(r.x + d0x * r.w);
            item.screen_rect.y = static_cast<float>(r.y + d0y * r.h);
            item.screen_rect.w = static_cast<float>((d1x - d0x) * r.w);
            item.screen_rect.h = static_cast<float>((d1y - d0y) * r.h);

            // quad (qx, qy) -> display uv -> image uv -> image pixels -> level texels -> tile uv

            double const scale = static_cast<double>(1u << key_level(k));
            double const S = tile_texture_size;
            double const origin_x = static_cast<double>(key_x(k)) * tile_size - tile_gutter;
            double const origin_y = static_cast<double>(key_y(k)) * tile_size - tile_gutter;

            auto tile_uv = [&](double qx, double qy, double &u, double &v) {
                double iu, iv;
                m.apply(d0x + qx * (d1x - d0x), d0y + qy * (d1y - d0y), iu, iv);
                u = (iu * W / scale - origin_x) / S;
                v = (iv * H / scale - origin_y) / S;
            };

            double u00, v00, u10, v10, u01, v01;
            tile_uv(0, 0, u00, v00);
            tile_uv(1, 0, u10, v10);
            tile_uv(0, 1, u01, v01);

            item.texture_transform = XMMatrixSet(static_cast<float>(u10 - u00),
                                                 static_cast<float>(v10 - v00),
                                                 0,
                                                 0,
                                                 static_cast<float>(u01 - u00),
                                                 static_cast<float>(v01 - v00),
                                                 0,
                                                 0,
                                                 0,
                                                 0,
                                                 1,
                                                 0,
                                                 static_cast<float>(u00),
                                                 static_cast<float>(v00),
                                                 0,
                                                 1);
            return item;
        }

        //////////////////////////////////////////////////////////////////////

        HRESULT update(ID3D11Device *device,
                       ID3D11DeviceContext *context,
                       view_t const &view,
                       std::vector<draw_item_t> &draw_list)
        {
            draw_list.clear();
            frame += 1;

            st.level = -1;
            st.visible = 0;
            st.visible_resident = 0;
            st.drawn = 0;

            if(!active) {
                return S_OK;
            }

            // 1. upload some ready tiles

            for(int i = 0; i < max_uploads_per_frame; ++i) {
                ready_t r;
                {
                    std::lock_guard lock(mutex);
                    if(ready.empty()) {
                        break;
                    }
                    r = std::move(ready.front());
                    ready.pop_front();
                }
                CHK_HR(upload(device, context, r));
            }

            // 2. which level, which tiles are visible

            double const W = img.width;
            double const H = img.height;
            double const display_w = view.rotated ? H : W;

            rect_f const &r = view.image_rect;

            if(r.w <= 0 || r.h <= 0 || W <= 0 || H <= 0 || overview_width == 0 || overview_height == 0) {
                return S_OK;
            }

            double const s = r.w / display_w;    // screen pixels per image pixel
            double const overview_scale = std::min(overview_width / W, overview_height / H);

            int level = -1;
            if(s > overview_scale * 1.02) {
                int l = s >= 1 ? 0 : static_cast<int>(floor(log2(1.0 / s)));
                l = std::clamp(l, 0, max_tile_level);
                if(ldexp(1.0, -l) > overview_scale * 1.05) {
                    level = l;
                }
            }

            affine const m = affine::from(view.texture_transform);
            affine const m_inv = m.inverse();

            // visible part of the image in image pixels

            double vx0 = std::max<double>(r.x, 0);
            double vy0 = std::max<double>(r.y, 0);
            double vx1 = std::min<double>(r.x + r.w, view.viewport_width);
            double vy1 = std::min<double>(r.y + r.h, view.viewport_height);

            if(vx1 <= vx0 || vy1 <= vy0) {
                level = -1;
            }

            double ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
            {
                double cx[2] = { (vx0 - r.x) / r.w, (vx1 - r.x) / r.w };
                double cy[2] = { (vy0 - r.y) / r.h, (vy1 - r.y) / r.h };
                double u[4], v[4];
                for(int i = 0; i < 4; ++i) {
                    m.apply(cx[i & 1], cy[i >> 1], u[i], v[i]);
                }
                ix0 = std::clamp(std::min({ u[0], u[1], u[2], u[3] }) * W, 0.0, W);
                ix1 = std::clamp(std::max({ u[0], u[1], u[2], u[3] }) * W, 0.0, W);
                iy0 = std::clamp(std::min({ v[0], v[1], v[2], v[3] }) * H, 0.0, H);
                iy1 = std::clamp(std::max({ v[0], v[1], v[2], v[3] }) * H, 0.0, H);
            }

            std::vector<key_t> wanted;
            std::unordered_set<key_t> wanted_set;

            if(level >= 0) {

                st.level = level;

                double const span = static_cast<double>(static_cast<uint64>(tile_size) << level);
                int const ntx = static_cast<int>(ceil(W / span));
                int const nty = static_cast<int>(ceil(H / span));

                int tx0 = std::clamp(static_cast<int>(floor(ix0 / span)), 0, ntx - 1);
                int tx1 = std::clamp(static_cast<int>(ceil(ix1 / span)) - 1, 0, ntx - 1);
                int ty0 = std::clamp(static_cast<int>(floor(iy0 / span)), 0, nty - 1);
                int ty1 = std::clamp(static_cast<int>(ceil(iy1 / span)) - 1, 0, nty - 1);

                double const mid_x = (ix0 + ix1) / 2 / span;
                double const mid_y = (iy0 + iy1) / 2 / span;

                auto by_distance = [&](std::vector<key_t> &keys) {
                    std::sort(keys.begin(), keys.end(), [&](key_t a, key_t b) {
                        auto d = [&](key_t k) {
                            double x = key_x(k) + 0.5 - mid_x;
                            double y = key_y(k) + 0.5 - mid_y;
                            return x * x + y * y;
                        };
                        return d(a) < d(b);
                    });
                };

                std::vector<key_t> visible;
                for(int ty = ty0; ty <= ty1; ++ty) {
                    for(int tx = tx0; tx <= tx1; ++tx) {
                        visible.push_back(make_key(level, tx, ty));
                    }
                }
                by_distance(visible);

                // a ring round the visible ones, if there's room in the budget

                std::vector<key_t> ring;
                for(int ty = ty0 - 1; ty <= ty1 + 1; ++ty) {
                    for(int tx = tx0 - 1; tx <= tx1 + 1; ++tx) {
                        if(tx < 0 || ty < 0 || tx >= ntx || ty >= nty) {
                            continue;
                        }
                        if(tx >= tx0 && tx <= tx1 && ty >= ty0 && ty <= ty1) {
                            continue;
                        }
                        ring.push_back(make_key(level, tx, ty));
                    }
                }
                by_distance(ring);

                size_t const slots = static_cast<size_t>(std::max<uint64>(budget / tile_bytes, 1));

                wanted = visible;
                for(key_t k : ring) {
                    if(wanted.size() >= slots) {
                        break;
                    }
                    wanted.push_back(k);
                }
                wanted_set.insert(wanted.begin(), wanted.end());

                st.visible = static_cast<int>(visible.size());

                for(key_t k : visible) {
                    if(resident.contains(k)) {
                        st.visible_resident += 1;
                    }
                }
            }

            // 3. ask for the ones which aren't here or on their way (anything else queued
            // isn't wanted any more)

            {
                std::lock_guard lock(mutex);
                queue.clear();
                for(key_t k : wanted) {
                    if(resident.contains(k) || in_flight.contains(k) || failed.contains(k)) {
                        continue;
                    }
                    bool is_ready = false;
                    for(auto const &rd : ready) {
                        if(rd.key == k) {
                            is_ready = true;
                            break;
                        }
                    }
                    if(!is_ready) {
                        queue.push_back(k);
                    }
                }
                st.queued = static_cast<int>(queue.size());
                st.in_flight = static_cast<int>(in_flight.size());
                st.ready = static_cast<int>(ready.size());
                st.discarded = discarded;
            }
            work_cv.notify_all();

            // 4. touch wanted ones, drop least recently used unwanted ones if over budget

            for(key_t k : wanted) {
                auto f = resident.find(k);
                if(f != resident.end()) {
                    f->second.last_used = frame;
                }
            }

            while(!spare.empty() && (resident.size() + spare.size()) * tile_bytes > budget) {
                spare.pop_back();
            }

            while((resident.size() + spare.size()) * tile_bytes > budget) {
                auto victim = resident.end();
                for(auto it = resident.begin(); it != resident.end(); ++it) {
                    if(wanted_set.contains(it->first)) {
                        continue;
                    }
                    if(victim == resident.end() || it->second.last_used < victim->second.last_used) {
                        victim = it;
                    }
                }
                if(victim == resident.end()) {
                    break;
                }
                if((resident.size() + spare.size()) * tile_bytes <= budget) {
                    drop_tile(std::move(victim->second));
                }
                resident.erase(victim);
                st.evictions += 1;
            }

            st.resident = static_cast<int>(resident.size());
            st.vram_bytes = (resident.size() + spare.size()) * tile_bytes;
            st.vram_budget = budget;

            // 5. draw list: tiles from nearby levels which are still around (so zooming doesn't
            // drop back to the blurry overview while the new level arrives), coarsest first,
            // then the current level on top

            if(level < 0) {
                return S_OK;
            }

            std::vector<std::pair<key_t, tile_t const *>> to_draw;

            for(auto const &[k, t] : resident) {
                int l = key_level(k);
                if(l < level - 1 || l > level + 2) {
                    continue;
                }
                double x0, y0, x1, y1;
                tile_image_rect(k, x0, y0, x1, y1);
                if(x1 <= ix0 || x0 >= ix1 || y1 <= iy0 || y0 >= iy1) {
                    continue;
                }
                to_draw.push_back({ k, &t });
            }

            std::sort(to_draw.begin(), to_draw.end(), [&](auto const &a, auto const &b) {
                auto order = [&](key_t k) {
                    int l = key_level(k);
                    return l == level ? -1 : l;    // current level last
                };
                return order(a.first) > order(b.first);
            });

            for(auto const &[k, t] : to_draw) {
                draw_list.push_back(make_draw_item(k, *t, view, m, m_inv));
            }
            st.drawn = static_cast<int>(draw_list.size());
            return S_OK;
        }

        uint64 budget{ default_vram_budget };
    };

    //////////////////////////////////////////////////////////////////////

    HRESULT tile_renderer::init(HWND notify_window, UINT notify_message)
    {
        if(p != null) {
            return S_OK;
        }
        p = new(std::nothrow) impl();
        if(p == null) {
            return E_OUTOFMEMORY;
        }
        p->window = notify_window;
        p->message = notify_message;

        uint cores = std::max(1u, std::thread::hardware_concurrency());
        uint n = std::clamp(cores / 2, 2u, 4u);
        for(uint i = 0; i < n; ++i) {
            p->workers.emplace_back([this]() {
                LOG_CONTEXT("tile_worker");
                p->worker();
            });
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    void tile_renderer::shutdown()
    {
        if(p == null) {
            return;
        }
        clear();
        {
            std::lock_guard lock(p->mutex);
            p->quit = true;
        }
        p->work_cv.notify_all();
        for(auto &t : p->workers) {
            if(t.joinable()) {
                t.join();
            }
        }
        p->workers.clear();
    }

    //////////////////////////////////////////////////////////////////////

    tile_renderer::~tile_renderer()
    {
        shutdown();
        delete p;
        p = null;
    }

    //////////////////////////////////////////////////////////////////////

    void tile_renderer::clear()
    {
        if(p == null) {
            return;
        }
        {
            std::unique_lock lock(p->mutex);
            p->generation += 1;
            p->current_generation = p->generation;
            p->discarded = 0;
            p->queue.clear();
            p->ready.clear();
            p->failed.clear();
            p->img = {};
            p->active = false;
            p->idle_cv.wait(lock, [&]() { return p->in_flight.empty(); });
        }
        p->resident.clear();
        p->spare.clear();
        p->st = {};
    }

    //////////////////////////////////////////////////////////////////////

    void tile_renderer::set_image(image::image_t const &img, uint overview_width, uint overview_height)
    {
        if(p == null) {
            return;
        }
        clear();
        std::lock_guard lock(p->mutex);
        p->img = img;
        p->overview_width = overview_width;
        p->overview_height = overview_height;
        p->active = img.pixels != null && (img.width > image::max_texture_size || img.height > image::max_texture_size);
        if(p->active) {
            LOG_INFO(L"Using tiles for {}x{} image (overview {}x{})", img.width, img.height, overview_width, overview_height);
        }
    }

    //////////////////////////////////////////////////////////////////////

    void tile_renderer::release_gpu()
    {
        if(p == null) {
            return;
        }
        p->resident.clear();
        p->spare.clear();
        std::lock_guard lock(p->mutex);
        p->failed.clear();
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT tile_renderer::update(ID3D11Device *device,
                                  ID3D11DeviceContext *context,
                                  view_t const &view,
                                  std::vector<draw_item_t> &draw_list)
    {
        if(p == null) {
            draw_list.clear();
            return S_OK;
        }
        p->budget = vram_budget;
        return p->update(device, context, view, draw_list);
    }

    //////////////////////////////////////////////////////////////////////

    bool tile_renderer::upload_pending()
    {
        if(p == null) {
            return false;
        }
        std::lock_guard lock(p->mutex);
        return p->active && !p->ready.empty();
    }

    //////////////////////////////////////////////////////////////////////

    bool tile_renderer::loading()
    {
        if(p == null) {
            return false;
        }
        std::lock_guard lock(p->mutex);
        return p->active && (p->st.visible_resident < p->st.visible || !p->ready.empty() || !p->queue.empty() ||
                             !p->in_flight.empty());
    }

    //////////////////////////////////////////////////////////////////////

    stats_t tile_renderer::stats()
    {
        if(p == null) {
            return {};
        }
        std::lock_guard lock(p->mutex);
        stats_t s = p->st;
        s.queued = static_cast<int>(p->queue.size());
        s.in_flight = static_cast<int>(p->in_flight.size());
        s.ready = static_cast<int>(p->ready.size());
        s.discarded = p->discarded;
        return s;
    }
}
