#include "ui/text/atlas.hpp"

#include "core/log.hpp"

#include <algorithm>
#include <climits>
#include <ranges>
#include <cmath>
#include <cstring>
#include <utility>

namespace ui::text {

auto ShelfPacker::insert(int w, int h, std::uint64_t frame) -> std::optional<Slot> {
    if (w > width_ || h > height_ || w <= 0 || h <= 0) {
        return std::nullopt;
    }
    const int shelf_height = (h + 3) & ~3;
    const int tolerance = std::max(4, h / 4);

    int chosen = -1;
    int best_waste = INT_MAX;
    for (int i = 0; i < static_cast<int>(shelves_.size()); ++i) {
        const Shelf& s = shelves_[static_cast<std::size_t>(i)];
        const int waste = s.height - h;
        if (waste >= 0 && waste <= tolerance && width_ - s.used >= w && waste < best_waste) {
            chosen = i;
            best_waste = waste;
        }
    }
    if (chosen < 0 && next_y_ + shelf_height <= height_) {
        shelves_.push_back({next_y_, shelf_height, 0, frame});
        next_y_ += shelf_height;
        chosen = static_cast<int>(shelves_.size()) - 1;
    }
    if (chosen < 0) { // full: reuse the least recently used shelf not used in this frame
        for (int i = 0; i < static_cast<int>(shelves_.size()); ++i) {
            const Shelf& s = shelves_[static_cast<std::size_t>(i)];
            if (s.height < h || s.last_used >= frame) {
                continue;
            }
            if (chosen < 0 || s.last_used < shelves_[static_cast<std::size_t>(chosen)].last_used) {
                chosen = i;
            }
        }
        if (chosen < 0) {
            return std::nullopt;
        }
        shelves_[static_cast<std::size_t>(chosen)].used = 0;
        evicted_.push_back(chosen);
    }
    Shelf& s = shelves_[static_cast<std::size_t>(chosen)];
    const Slot slot{s.used, s.y, w, h, chosen};
    s.used += w;
    s.last_used = frame;
    return slot;
}

void ShelfPacker::touch(int shelf, std::uint64_t frame) {
    auto& s = shelves_[static_cast<std::size_t>(shelf)];
    s.last_used = std::max(s.last_used, frame);
}

auto ShelfPacker::take_evicted() -> std::vector<int> {
    return std::exchange(evicted_, {});
}

void ShelfPacker::reset() {
    shelves_.clear();
    evicted_.clear();
    next_y_ = 0;
}

auto GlyphAtlas::create(int size) -> core::Result<GlyphAtlas> {
    if (size <= 0) {
        return core::make_error(core::Code::InvalidArgument, "glyph atlas of zero size");
    }
    GlyphAtlas atlas{size};
    GLuint texture = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &texture);
    atlas.texture_ = gl::Texture{texture};
    glTextureStorage2D(texture, 1, GL_R8, size, size);
    const std::uint8_t zero = 0;
    glClearTexImage(texture, 0, GL_RED, GL_UNSIGNED_BYTE, &zero);
    // A glyph at rest sits on whole physical pixels: each pixel's centre is a texel's, so linear sampling
    // reproduces the bitmap. One in motion sits between them and is the mix of its two neighbours.
    glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTextureParameteri(texture, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTextureParameteri(texture, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return atlas;
}

auto GlyphAtlas::motion_of(std::uint64_t key, float x, float y) noexcept -> Motion {
    constexpr float kSame = 0.01f; // physical pixels: the same place, to a float's noise
    key |= 1;                      // never the free slot's 0
    const std::size_t mask = seen_.size() - 1;
    const std::size_t home = static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> 40);
    for (std::size_t probe = 0; probe < 8; ++probe) {
        Seen& s = seen_[(home + probe) & mask];
        if (s.key != key) {
            if (s.key != 0 && frame_ - s.frame <= kForget) {
                continue; // another run's, still drawn
            }
            s = Seen{.key = key, .frame = frame_, .x = x, .y = y};
            return {};
        }
        const bool elsewhere = std::abs(x - s.x) > kSame || std::abs(y - s.y) > kSame;
        if (s.frame == frame_) { // again in this frame
            s.several = s.several || elsewhere;
            return s.several ? Motion{} : s.now;
        }
        const bool just_now = frame_ - s.frame <= kLastFrames;
        Motion m;
        if (just_now && !s.several) {
            constexpr float kThere = 0.04f; // physical pixels: on the whole pixel, to the eye
            const auto along = [](float now, float was, float left, bool& between, float& by) {
                if (std::abs(now - was) > kSame) { // moving: where it is
                    between = true;
                    by = now - std::round(now);
                } else if (std::abs(left) > kThere) { // stopped: half of what was left
                    between = true;
                    by = left * 0.5f;
                }
            };
            along(x, s.x, s.now.dx, m.x, m.dx);
            along(y, s.y, s.now.dy, m.y, m.dy);
        }
        s.frame = frame_;
        s.x = x;
        s.y = y;
        s.now = m;
        moved_ = moved_ || m.x || m.y;
        return m;
    }
    return {}; // no room near its home: drawn as at rest
}

void GlyphAtlas::clear() {
    entries_.clear();
    failed_.clear();
    sets_.fill(0);
    packer_.reset();
    const std::uint8_t zero = 0;
    glClearTexImage(texture_.get(), 0, GL_RED, GL_UNSIGNED_BYTE, &zero);
}

auto GlyphAtlas::get(FontSet& fonts, FontIndex font, float px, std::uint32_t glyph)
    -> const Entry* {
    std::size_t set = 0;
    while (set < sets_.size() && sets_[set] != 0 && sets_[set] != fonts.id()) {
        ++set;
    }
    if (set == sets_.size()) { // sets come and go (DPI or font changes): start over
        WA_WARN("text", "glyph atlas: more than {} font sets over time, clearing", kMaxFontSets);
        clear();
        set = 0;
    }
    sets_[set] = fonts.id();
    // set 4 bits | font 8 bits | size in 1/64 px 20 bits | glyph 32 bits
    const auto size26 = static_cast<std::uint64_t>(px * 64.0f) & 0xFFFFF;
    const std::uint64_t key = (static_cast<std::uint64_t>(set) << 60) |
                              (static_cast<std::uint64_t>(font) << 52) | (size26 << 32) |
                              static_cast<std::uint64_t>(glyph);
    if (auto it = entries_.find(key); it != entries_.end()) {
        if (it->second.shelf >= 0) {
            packer_.touch(it->second.shelf, frame_);
        }
        return &it->second;
    }
    if (std::ranges::find(failed_, key) != failed_.end()) {
        return nullptr; // already found no room this frame: no FreeType work, no log line
    }

    FT_GlyphSlot slot = fonts.render_glyph(font, px, glyph);
    ++stats_.rendered;
    if (slot == nullptr) {
        return nullptr;
    }
    const FT_Bitmap& bitmap = slot->bitmap;
    Entry entry;
    entry.left = static_cast<float>(slot->bitmap_left);
    entry.top = static_cast<float>(slot->bitmap_top);
    if (bitmap.width == 0 || bitmap.rows == 0 || bitmap.pixel_mode != FT_PIXEL_MODE_GRAY ||
        bitmap.pitch < 0) {
        return &entries_.insert_or_assign(key, entry).first->second; // blank: nothing to draw
    }

    const int w = static_cast<int>(bitmap.width);
    const int h = static_cast<int>(bitmap.rows);
    // One pixel of empty border keeps neighbours out of reach of the sampler.
    const auto packed = packer_.insert(w + 2, h + 2, frame_);
    if (!packed) {
        if (failed_.empty()) {
            WA_WARN("text", "glyph atlas full this frame: glyph {} at {} px not drawn", glyph, px);
        }
        failed_.push_back(key);
        return nullptr;
    }
    for (const int shelf : packer_.take_evicted()) {
        std::erase_if(entries_, [shelf](const auto& item) { return item.second.shelf == shelf; });
        ++stats_.evicted_shelves;
    }

    const auto padded_w = static_cast<std::size_t>(w + 2);
    upload_.assign(padded_w * static_cast<std::size_t>(h + 2), 0);
    for (int row = 0; row < h; ++row) {
        std::memcpy(upload_.data() + (static_cast<std::size_t>(row) + 1) * padded_w + 1,
                    bitmap.buffer + static_cast<std::ptrdiff_t>(row) * bitmap.pitch,
                    static_cast<std::size_t>(w));
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTextureSubImage2D(texture_.get(), 0, packed->x, packed->y, w + 2, h + 2, GL_RED,
                        GL_UNSIGNED_BYTE, upload_.data());
    ++stats_.rasterized;

    const float s = static_cast<float>(size_);
    entry.uv = {static_cast<float>(packed->x + 1) / s, static_cast<float>(packed->y + 1) / s,
                static_cast<float>(packed->x + 1 + w) / s, static_cast<float>(packed->y + 1 + h) / s};
    entry.w = static_cast<float>(w);
    entry.h = static_cast<float>(h);
    entry.shelf = packed->shelf;
    return &entries_.insert_or_assign(key, entry).first->second;
}

namespace {

// Each glyph is drawn from faces[glyph.face] (the last face if there are fewer).
void draw_range(render::Renderer& renderer, GlyphAtlas& atlas, std::span<FontSet* const> faces,
                const Shaped& shaped, std::uint32_t first, std::uint32_t end, float px, Point baseline,
                render::Color color, GlyphColor color_of, const void* context, float scale) {
    renderer.set_glyph_atlas(atlas.texture());
    const float start_x = baseline.x * scale;
    const float start_y = baseline.y * scale;
    // The run: its glyphs (their buffer and range), its size, what it begins with.
    std::uint64_t key = reinterpret_cast<std::uintptr_t>(shaped.glyphs.data());
    key = (key ^ (static_cast<std::uint64_t>(first) << 32) ^ end) * 0x100000001B3ull;
    key = (key ^ static_cast<std::uint64_t>(px * 64.0f)) * 0x100000001B3ull;
    key = (key ^ (first < end ? shaped.glyphs[first].id : 0u)) * 0x100000001B3ull;
    const GlyphAtlas::Motion moving = first < end ? atlas.motion_of(key, start_x, start_y) : GlyphAtlas::Motion{};
    // At rest every glyph on a whole pixel (crisp). Moving along an axis: the glyphs as they stand at the
    // whole pixel next to the run's start, all shifted by the one fraction left over — one piece, between pixels.
    const float dx = moving.dx;
    const float dy = moving.dy;
    const bool between = moving.x || moving.y;
    const float t = atlas.texel();
    float pen = moving.x ? std::round(start_x) : start_x;
    const float pen_start = pen;
    const float base = std::round(start_y);
    for (std::uint32_t i = first; i < end; ++i) {
        const Glyph& g = shaped.glyphs[i];
        FontSet& fonts = *faces[std::min<std::size_t>(g.face, faces.size() - 1)];
        const auto* e = atlas.get(fonts, g.font, px, g.id);
        if (e != nullptr && e->shelf >= 0) {
            const float x = std::round(pen + g.x_offset) + e->left + dx;
            const float y = base - std::round(g.y_offset) - e->top + dy;
            const render::Color c =
                color_of != nullptr ? color_of(context, i, (pen - pen_start) / scale)
                                    : color;
            if (between) {
                // Half a pixel wider each way, half a texel into the glyph's empty border: the ink it
                // spills over its box's edge is drawn, and nothing of a neighbour in the atlas is reached.
                renderer.glyph({(x - 0.5f) / scale, (y - 0.5f) / scale, (e->w + 1.0f) / scale, (e->h + 1.0f) / scale},
                               {e->uv.u0 - 0.5f * t, e->uv.v0 - 0.5f * t, e->uv.u1 + 0.5f * t, e->uv.v1 + 0.5f * t}, c);
            } else {
                renderer.glyph({x / scale, y / scale, e->w / scale, e->h / scale}, e->uv, c);
            }
        }
        pen += g.x_advance;
    }
}

} // namespace

void draw(render::Renderer& renderer, GlyphAtlas& atlas, FontSet& fonts, const Shaped& shaped,
          float px, Point baseline, render::Color color, float scale) {
    FontSet* const one[] = {&fonts};
    draw_range(renderer, atlas, one, shaped, 0, static_cast<std::uint32_t>(shaped.glyphs.size()), px,
               baseline, color, nullptr, nullptr, scale);
}

void draw(render::Renderer& renderer, GlyphAtlas& atlas, FontSet& fonts, const Shaped& shaped,
          const Line& line, float px, Point baseline, render::Color color, float scale) {
    FontSet* const one[] = {&fonts};
    draw_range(renderer, atlas, one, shaped, line.first_glyph, line.end_glyph, px, baseline, color,
               nullptr, nullptr, scale);
}

void draw(render::Renderer& renderer, GlyphAtlas& atlas, FontSet& fonts, const Shaped& shaped,
          std::uint32_t first, std::uint32_t end, float px, Point baseline, GlyphColor color,
          const void* context, float scale) {
    FontSet* const one[] = {&fonts};
    draw_range(renderer, atlas, one, shaped, first, end, px, baseline, {}, color, context, scale);
}

void draw_zoomed(render::Renderer& renderer, GlyphAtlas& atlas, FontSet& fonts, const Shaped& shaped,
                 const Line& line, float px, Point baseline, render::Color color, float scale, float zoom) {
    renderer.set_glyph_atlas(atlas.texture());
    float pen = 0; // physical pixels of the shaped size, from the baseline's start
    for (std::uint32_t i = line.first_glyph; i < line.end_glyph; ++i) {
        const Glyph& g = shaped.glyphs[i];
        const auto* e = atlas.get(fonts, g.font, px, g.id);
        if (e != nullptr && e->shelf >= 0) {
            const float x = baseline.x + (pen + g.x_offset + static_cast<float>(e->left)) * zoom / scale;
            const float y = baseline.y - (g.y_offset + static_cast<float>(e->top)) * zoom / scale;
            renderer.glyph({x, y, static_cast<float>(e->w) * zoom / scale, static_cast<float>(e->h) * zoom / scale}, e->uv, color);
        }
        pen += g.x_advance;
    }
}

void draw(render::Renderer& renderer, GlyphAtlas& atlas, std::span<FontSet* const> faces,
          const Shaped& shaped, std::uint32_t first, std::uint32_t end, float px, Point baseline,
          GlyphColor color, const void* context, float scale) {
    draw_range(renderer, atlas, faces, shaped, first, end, px, baseline, {}, color, context, scale);
}

} // namespace ui::text
