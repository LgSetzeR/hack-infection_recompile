// LOCAL PATCH: .hack//INFECTION HD text.
//
// The game rasterizes its text on the CPU: ccKanji::Extract (0x15D490) copies glyphs of a bitmap font into a 128x128
// 4-bit page in RAM (each ccKanji owns two), then ccKanji::Disp draws runs of that page as sprites. Here every page
// Extract builds is described (which glyph sits where) and registered with the renderer under the hash of its upload;
// when the renderer builds that texture it asks for an HD page, drawn here with a TrueType font (Yu Gothic Bold by
// default, the closest font the system has otherwise) with a thin dark outline and a soft shadow.
//
// The glyph width tables are rewritten with the new font's advances, so the game lays the text out (page and screen)
// for the new letters. The game's 512-wide frame is shown 640 wide: letters are drawn 0.8 as wide in the page so they
// keep their shape on screen.
//
// PS2X_HD_TEXT=0 turns it off. PS2X_HD_TEXT_FONT=<file>[,index] picks the font. PS2X_HD_TEXT_SCALE (1..8) is the
// page's scale (default: the renderer's samples per pixel, from PS2X_PGS_SCALE).
// PS2X_HD_TEXT_LOG=1 lists every page Extract builds (address, size, hash, text).
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include <ps2_recompiled_functions.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if PS2X_HAVE_PGS
#include "hd_dynamic.hpp"
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"
#endif

int dothackSubtitleCodepoint(int index); // dothack_subtitles.cpp
uint32_t dothackSubtitleTranslate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t p);
std::string dothackPlayerName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, bool user);

namespace
{
    PS2Runtime::RecompiledFunction g_origExtract = nullptr;

    constexpr uint32_t kSheet0 = 0x002F5600u;  // 8x16 font, 4 bpp, 16 glyphs per 128-pixel row
    constexpr uint32_t kSheet2 = 0x002F2180u;  // 12x20 font (dialogue), 16 glyphs per 192-pixel row
    constexpr uint32_t kTrim0 = 0x002FB5F0u;   // per glyph: cell width - advance (halfwords)
    constexpr uint32_t kTrim2 = 0x002FB4F0u;
    constexpr int kAsciiGlyphs = 0x5F;         // glyphs 0..0x5E are ASCII 0x20..0x7E; the rest are symbols

    struct FontType
    {
        int cell, rowHeight, perRow;
        uint32_t sheet, sheetStride, trims;
        float cap, baseline; // in page pixels
    };
    // Type 0: menus and labels. Type 2: dialogue. Types 1 and 3 are fixed-width variants of 0 and 2 (3: the name entry's
    // letter grid and the names typed there): each letter centred in its cell.
    constexpr int kFontTypes = 4;
    const FontType kTypes[kFontTypes] = {
        {8, 16, 16, kSheet0, 64, kTrim0, 11.2f, 12.0f},
        {8, 16, 16, kSheet0, 64, kTrim0, 11.2f, 12.0f},
        {12, 20, 10, kSheet2, 96, kTrim2, 14.2f, 15.6f},
        {12, 20, 10, kSheet2, 96, kTrim2, 14.2f, 15.6f},
    };
    constexpr bool fixedWidth(int type) { return type == 1 || type == 3; }

#if PS2X_HAVE_PGS
    struct GlyphBitmap
    {
        int w = 0, h = 0, x0 = 0, y0 = 0;
        std::vector<uint8_t> a;
    };

    struct HdFont
    {
        std::vector<uint8_t> file;
        stbtt_fontinfo info{};
        std::string path;
        float unitsCap = 1.0f;
        int scale = 4;      // drawing scale (page pixels to drawn pixels)
        int outScale = 1;   // the image handed to the renderer: one texel per sample it takes
        float xscale = 0.8f;
        float advance[kFontTypes][kAsciiGlyphs] = {}; // in page pixels, per type
        int16_t origTrim[kFontTypes][kAsciiGlyphs] = {}; // the game's own trims (before they were rewritten)
        bool has[kAsciiGlyphs] = {};
        std::vector<uint8_t> sheet[kFontTypes];       // copies of the game's fonts (symbols are drawn from them)
        std::mutex cacheLock;
        std::unordered_map<uint32_t, std::shared_ptr<GlyphBitmap>> cache;
        std::mutex rowLock;
        std::unordered_map<std::string, std::shared_ptr<const std::vector<uint8_t>>> rows; // drawRow results

        float pixelScale(int type) const { return kTypes[type].cap * scale / unitsCap; }

        std::shared_ptr<GlyphBitmap> glyph(int type, int cp, int phase)
        {
            const uint32_t key = (uint32_t(type) << 24) | (uint32_t(cp) << 4) | uint32_t(phase);
            std::lock_guard<std::mutex> hold(cacheLock);
            auto &slot = cache[key];
            if (!slot)
            {
                slot = std::make_shared<GlyphBitmap>();
                float sy = pixelScale(type);
                const float sx = sy * xscale, shift = phase / 4.0f;
                int x0, y0, x1, y1;
                stbtt_GetCodepointBitmapBoxSubpixel(&info, cp, sx, sy, shift, 0.0f, &x0, &y0, &x1, &y1);
                // An accented capital is taller than the text row, which cut the accent off: made to fit, with room for
                // its outline.
                const float room = (kTypes[type].baseline - 0.4f) * scale;
                if (cp > 0x7F && float(-y0) > room)
                {
                    sy *= room / float(-y0);
                    stbtt_GetCodepointBitmapBoxSubpixel(&info, cp, sx, sy, shift, 0.0f, &x0, &y0, &x1, &y1);
                }
                if (x1 > x0 && y1 > y0)
                {
                    slot->w = x1 - x0;
                    slot->h = y1 - y0;
                    slot->x0 = x0;
                    slot->y0 = y0;
                    slot->a.resize(size_t(slot->w) * slot->h);
                    stbtt_MakeCodepointBitmapSubpixel(&info, slot->a.data(), slot->w, slot->h, slot->w, sx, sy, shift, 0.0f, cp);
                }
            }
            return slot;
        }
    };

    std::shared_ptr<HdFont> g_font;
    bool g_fontTried = false;

    bool readFile(const std::string &path, std::vector<uint8_t> &out)
    {
        FILE *f = std::fopen(path.c_str(), "rb");
        if (!f)
            return false;
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        out.resize(size > 0 ? size_t(size) : 0u);
        const bool ok = size > 0 && std::fread(out.data(), 1, out.size(), f) == out.size();
        std::fclose(f);
        return ok;
    }

    std::shared_ptr<HdFont> loadFont()
    {
        struct Candidate { std::string path; int index; };
        std::vector<Candidate> list;
        if (const char *env = std::getenv("PS2X_HD_TEXT_FONT"))
        {
            std::string s = env;
            int index = 0;
            const size_t comma = s.rfind(',');
            if (comma != std::string::npos && comma + 1 < s.size() && std::isdigit(static_cast<unsigned char>(s[comma + 1])))
            {
                index = std::atoi(s.c_str() + comma + 1);
                s.resize(comma);
            }
            list.push_back({s, index});
        }
#ifdef _WIN32
        std::string fonts = "C:/Windows/Fonts/";
        if (const char *win = std::getenv("WINDIR"))
            fonts = std::string(win) + "/Fonts/";
        list.push_back({fonts + "YuGothB.ttc", 0});  // Yu Gothic Bold (Windows 8.1 and later)
        list.push_back({fonts + "meiryob.ttc", 0});  // Meiryo Bold
#endif
        // Linux, the Steam Deck (SteamOS ships Noto Sans CJK) and, under Proton/Wine, the same files through Z:.
        static const char *const unix[] = {
            "/usr/share/fonts/noto-cjk/NotoSansCJK-Bold.ttc",
            "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
            "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Bold.ttc",
            "/usr/share/fonts/noto-cjk/NotoSansCJKjp-Bold.otf",
            "/usr/share/fonts/noto/NotoSans-Bold.ttf",
            "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
            "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
        };
        for (const char *p : unix)
        {
#ifdef _WIN32
            list.push_back({std::string("Z:") + p, 0});
#else
            list.push_back({p, 0});
#endif
        }
#ifdef _WIN32
        list.push_back({fonts + "seguisb.ttf", 0}); // Segoe UI Semibold: always there
#endif
        for (const Candidate &c : list)
        {
            auto font = std::make_shared<HdFont>();
            if (!readFile(c.path, font->file))
                continue;
            const int offset = stbtt_GetFontOffsetForIndex(font->file.data(), c.index);
            if (offset < 0 || !stbtt_InitFont(&font->info, font->file.data(), offset))
                continue;
            int x0, y0, x1, y1;
            if (!stbtt_GetCodepointBox(&font->info, 'H', &x0, &y0, &x1, &y1) || y1 <= 0)
                continue;
            font->unitsCap = float(y1);
            font->path = c.path;
            return font;
        }
        return nullptr;
    }

    void prepareFont(uint8_t *rdram)
    {
        g_fontTried = true;
        const char *on = std::getenv("PS2X_HD_TEXT");
        if (on && on[0] == '0')
            return;
        auto font = loadFont();
        if (!font)
        {
            std::fprintf(stderr, "[hdtext] no font found: the game's own letters are kept\n");
            return;
        }
        // The renderer takes 1 (1x), 2x2 (1x with 4 samples, 2x) or 4x4 (2x with 8 samples, 4x) samples per game pixel.
        // Sprites read the page at those points: an image with one texel per sample, drawn larger and filtered
        // down, shows the letters without broken strokes.
        {
            const char *q = std::getenv("PS2X_PGS_SCALE");
            const std::string quality = q ? q : "1";
            font->outScale = quality == "1" ? 1 : (quality == "4" || quality == "2aa") ? 4 : 2;
        }
        if (const char *s = std::getenv("PS2X_HD_TEXT_SCALE"))
            font->outScale = std::clamp(std::atoi(s), 1, 8);
        // Drawn at 4x or more (stb_truetype's coverage is already smooth), a whole multiple of the output.
        font->scale = font->outScale * ((std::max(4, font->outScale) + font->outScale - 1) / font->outScale);
        if (const char *s = std::getenv("PS2X_HD_TEXT_XSCALE"))
            font->xscale = std::clamp(float(std::atof(s)), 0.5f, 1.5f);
        for (int t = 0; t < 3; t += 2)
        {
            const FontType &ft = kTypes[t];
            const size_t bytes = size_t(ft.sheetStride) * ft.rowHeight * 8;
            font->sheet[t].assign(rdram + ft.sheet, rdram + ft.sheet + bytes);
        }
        font->sheet[1] = font->sheet[0];
        font->sheet[3] = font->sheet[2];
        for (int i = 0; i < kAsciiGlyphs; i++)
        {
            const int cp = dothackSubtitleCodepoint(i);
            font->has[i] = cp == ' ' || stbtt_FindGlyphIndex(&font->info, cp) != 0;
            int adv = 0, lsb = 0;
            stbtt_GetCodepointHMetrics(&font->info, cp, &adv, &lsb);
            for (int t = 0; t < kFontTypes; t++)
                font->advance[t][i] = adv * (kTypes[t].cap / font->unitsCap) * font->xscale;
        }
        // The game lays its text out with these: cell width - advance.
        for (int t = 0; t < 3; t += 2)
        {
            const FontType &ft = kTypes[t];
            // Only ccKanji's Extract, Disp and ccKanjiStrWidth read these.
            for (int i = 0; i < kAsciiGlyphs; i++)
            {
                if (!font->has[i])
                    continue;
                std::memcpy(&font->origTrim[t][i], rdram + ft.trims + i * 2, 2);
                const int16_t trim = int16_t(ft.cell - std::clamp(int(std::lround(font->advance[t][i])), 2, ft.cell + ft.cell / 4));
                std::memcpy(rdram + ft.trims + i * 2, &trim, 2);
            }
        }
        g_font = font;
        std::fprintf(stderr, "[hdtext] letters from %s (page x%d, drawn x%d)\n", font->path.c_str(), font->outScale, font->scale);
    }

    struct PlacedGlyph
    {
        int16_t idx;
        int16_t x;   // page pixels from the row's left edge
        uint8_t row;
        bool literal = false; // drawn as the sign it is, although translated text uses the sign for an accented letter
    };

    // Same parsing as ccKanji::Extract (after ccGetExtendedCode 0x15D390).
    uint16_t extendedCode(uint16_t code)
    {
        switch (code)
        {
        case 0x8165: return 0x2544;
        case 0x817E: return 0x2538;
        case 0x81A0: return 0x2537;
        case 0x81A2: return 0x2536;
        case 0x819B: return 0x2535;
        case 0x83A6: return 0x2534;
        case 0x83B6: return 0x2533;
        case 0x83B0: return 0x2532;
        case 0x83A9: return 0x2531;
        case 0x83A2: return 0x2530;
        default: return code;
        }
    }

    std::vector<PlacedGlyph> layout(const uint8_t *s, int type, const uint8_t *rdram)
    {
        const FontType &ft = kTypes[type];
        std::vector<PlacedGlyph> out;
        int x = 0, col = 0, row = 0;
        for (int guard = 0; *s && guard < 512; guard++)
        {
            const uint16_t code = extendedCode(uint16_t((s[0] << 8) | s[1]));
            const int hi = code >> 8, lo = code & 0xFF;
            int idx;
            if (hi == '#')
            {
                s += 2; // colour
                continue;
            }
            if (hi == '%')
            {
                s += 2;
                if (lo >= '0' && lo <= '9')
                    idx = lo + 0x2F;
                else if (lo >= 'A' && lo <= 'Z')
                    idx = lo + 0x28;
                else if (lo == '%')
                    idx = 5;
                else if (lo == '#')
                    idx = 3;
                else
                    continue;
            }
            else
            {
                idx = (hi >= 0x20 && hi < 0x80) ? hi - 0x20 : 0x3F;
                s += 1;
            }
            if (row * ft.rowHeight >= 128)
                break;
            // Type 3 is the name entry: its letter grid and the names being typed, never translated text.
            out.push_back({int16_t(idx), int16_t(x), uint8_t(row), type == 3});
            int16_t trim = 0;
            if (!fixedWidth(type))
                std::memcpy(&trim, rdram + ft.trims + idx * 2, 2);
            x += ft.cell - trim;
            if (++col >= ft.perRow)
            {
                col = 0;
                x = 0;
                row++;
            }
        }
        return out;
    }

    // The player's name in a text: a sign in it (~ { } $ ...) is what the player typed.
    void markPlayerName(std::vector<PlacedGlyph> &glyphs, const std::string &name)
    {
        if (name.size() < 2 || name.find_first_of("`\\{}^~<_|[]=$") == std::string::npos)
            return;
        for (size_t at = 0; at + name.size() <= glyphs.size(); at++)
        {
            size_t n = 0;
            while (n < name.size() && glyphs[at + n].idx == int16_t(uint8_t(name[n]) - 0x20))
                n++;
            if (n == name.size())
                for (size_t i = 0; i < n; i++)
                    glyphs[at + i].literal = true;
        }
    }

    // Max over a window (radius r) along x or y, in place.
    void dilate(std::vector<float> &a, int w, int h, int r, bool horizontal)
    {
        if (r <= 0)
            return;
        std::vector<float> line(std::max(w, h));
        const int n = horizontal ? w : h, lines = horizontal ? h : w;
        for (int l = 0; l < lines; l++)
        {
            for (int i = 0; i < n; i++)
                line[i] = horizontal ? a[size_t(l) * w + i] : a[size_t(i) * w + l];
            for (int i = 0; i < n; i++)
            {
                float m = 0.0f;
                for (int k = std::max(0, i - r); k <= std::min(n - 1, i + r); k++)
                    m = std::max(m, line[k]);
                (horizontal ? a[size_t(l) * w + i] : a[size_t(i) * w + l]) = m;
            }
        }
    }

    void boxBlur(std::vector<float> &a, int w, int h, int r, bool horizontal)
    {
        if (r <= 0)
            return;
        std::vector<float> line(std::max(w, h));
        const int n = horizontal ? w : h, lines = horizontal ? h : w;
        const float inv = 1.0f / float(2 * r + 1);
        for (int l = 0; l < lines; l++)
        {
            for (int i = 0; i < n; i++)
                line[i] = horizontal ? a[size_t(l) * w + i] : a[size_t(i) * w + l];
            float sum = 0.0f;
            for (int k = -r; k <= r; k++)
                sum += (k >= 0 && k < n) ? line[k] : 0.0f;
            for (int i = 0; i < n; i++)
            {
                (horizontal ? a[size_t(l) * w + i] : a[size_t(i) * w + l]) = sum * inv;
                const int add = i + r + 1, sub = i - r;
                sum += (add < n ? line[add] : 0.0f) - (sub >= 0 ? line[sub] : 0.0f);
            }
        }
    }

    // One text row of a page, as the renderer samples it (outScale): RGBA, top line first, alpha in the GS range.
    using RowImage = std::vector<uint8_t>;

    std::shared_ptr<const RowImage> drawRow(HdFont &font, int type, uint32_t pageW, const std::vector<PlacedGlyph> &glyphs)
    {
        const FontType &ft = kTypes[type];
        const int S = font.scale, k = std::max(1, font.scale / font.outScale);
        const int bw = int(pageW) * S, bh = ft.rowHeight * S;
        const float cap = ft.cap;
        const int ry = std::max(1, int(std::lround(cap * 0.036f * S))), rx = std::max(1, int(std::lround(ry * font.xscale)));
        const int sdy = int(std::lround(cap * 0.075f * S)), sdx = int(std::lround(sdy * font.xscale));
        const int blur = std::max(1, int(std::lround(cap * 0.045f * S)));

        // Only the part of the row with letters (and their outline and shadow) is drawn.
        int minX = bw, maxX = 0;
        for (const PlacedGlyph &g : glyphs)
        {
            minX = std::min(minX, g.x * S);
            maxX = std::max(maxX, (g.x + ft.cell * 2) * S);
        }
        const int pad = rx + sdx + 3 * blur + 4;
        const int x0 = std::max(0, (minX - pad) / k * k), x1 = std::min(bw, (maxX + pad + k - 1) / k * k);
        auto out = std::make_shared<RowImage>(size_t(bw / k) * (bh / k) * 4, uint8_t(0));
        if (x1 <= x0)
            return out;
        const int lw = x1 - x0;

        std::vector<float> body(size_t(lw) * bh, 0.0f);
        for (const PlacedGlyph &g : glyphs)
        {
            if (g.idx < kAsciiGlyphs && font.has[g.idx])
            {
                if (g.idx == 0)
                    continue; // space
                const int cp = g.literal ? 0x20 + g.idx : dothackSubtitleCodepoint(g.idx);
                float exact = font.advance[type][g.idx];
                if (g.literal)
                {
                    int adv = 0, lsb = 0;
                    stbtt_GetCodepointHMetrics(&font.info, cp, &adv, &lsb);
                    exact = adv * (ft.cap / font.unitsCap) * font.xscale;
                }
                const float slot = fixedWidth(type) ? float(ft.cell)
                                             : float(std::clamp(int(std::lround(exact)), 2, ft.cell + ft.cell / 4));
                const float penX = (g.x + (slot - exact) * 0.5f) * S - x0;
                const int ix = int(std::floor(penX));
                const int phase = std::clamp(int((penX - ix) * 4.0f), 0, 3);
                auto bm = font.glyph(type, cp, phase);
                const int ox = ix + bm->x0, oy = int(std::lround(ft.baseline * S)) + bm->y0;
                for (int y = std::max(0, -oy); y < bm->h && oy + y < bh; y++)
                    for (int x = std::max(0, -ox); x < bm->w && ox + x < lw; x++)
                    {
                        float &d = body[size_t(oy + y) * lw + ox + x];
                        d = std::max(d, bm->a[size_t(y) * bm->w + x] / 255.0f);
                    }
            }
            else
            {
                // A symbol the font lacks: the game's own glyph, its body smoothed up to the drawing scale.
                const std::vector<uint8_t> &sheet = font.sheet[type];
                const int gx = (g.idx & 15) * ft.cell, gy = (g.idx >> 4) * ft.rowHeight;
                auto value = [&](int x, int y) -> float {
                    if (x < 0 || y < 0 || x >= ft.cell || y >= ft.rowHeight)
                        return 0.0f;
                    const size_t at = size_t(gy + y) * ft.sheetStride + size_t(gx + x) / 2;
                    if (at >= sheet.size())
                        return 0.0f;
                    const int v = ((gx + x) & 1) ? (sheet[at] >> 4) : (sheet[at] & 15);
                    return v >= 15 ? 1.0f : v >= 9 ? 0.6f : 0.0f;
                };
                for (int y = 0; y < bh; y++)
                    for (int x = 0; x < ft.cell * S; x++)
                    {
                        const int xx = g.x * S + x - x0;
                        if (xx < 0 || xx >= lw)
                            continue;
                        const float fx = (x + 0.5f) / S - 0.5f, fy = (y + 0.5f) / S - 0.5f;
                        const int gx0 = int(std::floor(fx)), gy0 = int(std::floor(fy));
                        const float tx = fx - gx0, ty = fy - gy0;
                        const float v = (value(gx0, gy0) * (1 - tx) + value(gx0 + 1, gy0) * tx) * (1 - ty) +
                                        (value(gx0, gy0 + 1) * (1 - tx) + value(gx0 + 1, gy0 + 1) * tx) * ty;
                        const float c = std::clamp((v - 0.35f) / 0.3f, 0.0f, 1.0f);
                        float &d = body[size_t(y) * lw + xx];
                        d = std::max(d, c);
                    }
            }
        }
        std::vector<float> edge = body;
        dilate(edge, lw, bh, rx, true);
        dilate(edge, lw, bh, ry, false);
        boxBlur(edge, lw, bh, 1, true);
        boxBlur(edge, lw, bh, 1, false);
        std::vector<float> shadow(size_t(lw) * bh, 0.0f);
        for (int y = sdy; y < bh; y++)
            for (int x = sdx; x < lw; x++)
                shadow[size_t(y) * lw + x] = std::max(edge[size_t(y - sdy) * lw + x - sdx], body[size_t(y - sdy) * lw + x - sdx]);
        for (int pass = 0; pass < 2; pass++)
        {
            boxBlur(shadow, lw, bh, std::max(1, int(blur * font.xscale)), true);
            boxBlur(shadow, lw, bh, blur, false);
        }
        // White letters over a dark outline and shadow, filtered down to the output scale (premultiplied, so the
        // dark edges stay dark).
        const int ow = bw / k;
        const float inv = 1.0f / float(k * k);
        for (int y = 0; y < bh / k; y++)
            for (int x = 0; x < lw / k; x++)
            {
                float a = 0.0f, v = 0.0f;
                for (int dy = 0; dy < k; dy++)
                    for (int dx = 0; dx < k; dx++)
                    {
                        const size_t i = size_t(y * k + dy) * lw + x * k + dx;
                        const float b = body[i];
                        a += b + (1.0f - b) * std::max(edge[i], shadow[i] * 0.8f);
                        v += b;
                    }
                a *= inv;
                v *= inv;
                if (a <= 0.0f)
                    continue;
                uint8_t *dst = &(*out)[(size_t(y) * ow + x0 / k + x) * 4];
                dst[0] = dst[1] = dst[2] = uint8_t(std::lround(255.0f * std::min(1.0f, v / a)));
                dst[3] = uint8_t(std::lround(std::min(1.0f, a) * 128.0f));
            }
        return out;
    }

    std::shared_ptr<const ParallelGS::HdDynamicImage> drawPage(const std::shared_ptr<HdFont> &font, int type,
                                                                uint32_t pageW, uint32_t pageH,
                                                                const std::vector<PlacedGlyph> &glyphs)
    {
        const FontType &ft = kTypes[type];
        const int O = font->outScale;
        auto img = std::make_shared<ParallelGS::HdDynamicImage>();
        img->width = pageW * O;
        img->height = pageH * O;
        img->rgba.assign(size_t(img->width) * img->height * 4, 0);
        const int rows = int(pageH) / ft.rowHeight, bh = ft.rowHeight * O;
        for (int row = 0; row < rows; row++)
        {
            // Rows are drawn once and kept: a dialogue line being typed out makes a new page per letter, and only
            // the row that letter is on changes.
            std::vector<PlacedGlyph> mine;
            std::string key(1, char(type));
            for (const PlacedGlyph &g : glyphs)
                if (g.row == row)
                {
                    mine.push_back(g);
                    key.append(reinterpret_cast<const char *>(&g.idx), 2).append(reinterpret_cast<const char *>(&g.x), 2);
                    key += g.literal ? 'l' : ' ';
                }
            if (mine.empty())
                continue;
            std::shared_ptr<const RowImage> band;
            {
                std::lock_guard<std::mutex> hold(font->rowLock);
                auto it = font->rows.find(key);
                if (it != font->rows.end())
                    band = it->second;
            }
            if (!band)
            {
                band = drawRow(*font, type, pageW, mine);
                std::lock_guard<std::mutex> hold(font->rowLock);
                if (font->rows.size() >= 2048)
                    font->rows.clear();
                font->rows.emplace(key, band);
            }
            // The page is stored bottom-up: text row r, line y is memory line pageH - 1 - (r * rowHeight + y).
            for (int y = 0; y < bh; y++)
            {
                const int textY = row * bh + y;
                std::memcpy(&img->rgba[size_t(img->height - 1 - textY) * img->width * 4],
                            &(*band)[size_t(y) * img->width * 4], size_t(img->width) * 4);
            }
        }
        return img;
    }

    void registerPage(uint8_t *rdram, uint32_t self, const std::vector<PlacedGlyph> &glyphs, int type)
    {
        uint32_t which = 0, page = 0;
        std::memcpy(&which, rdram + self + 0xD8, 4);
        std::memcpy(&page, rdram + self + 0xDC + (which & 1u) * 4u, 4);
        uint64_t tex0 = 0;
        std::memcpy(&tex0, rdram + self + 0xB0, 8);
        const uint32_t w = 1u << ((tex0 >> 26) & 0xF), h = 1u << ((tex0 >> 30) & 0xF);
        const uint32_t psm = uint32_t(tex0 >> 20) & 0x3Fu;
        const uint32_t bytes = w * h / 2;
        page &= 0x01FFFFFFu;
        const uint64_t key = page + bytes <= PS2_RAM_SIZE ? ParallelGS::hd_upload_hash(rdram + page, bytes, psm) : 0;
        static const bool logIt = std::getenv("PS2X_HD_TEXT_LOG") != nullptr;
        if (logIt)
        {
            std::string t;
            for (const PlacedGlyph &g : glyphs)
                t += g.idx < kAsciiGlyphs ? char(0x20 + g.idx) : '~';
            std::fprintf(stderr, "[hdtext] self=%06x which=%u page=%06x %ux%u psm=%x type=%d hash=%016llx glyphs=%zu '%s'\n", self,
                         which, page, w, h, psm, type, (unsigned long long)key, glyphs.size(), t.c_str());
        }
        // 128x128, or 128x64 for the short labels of the field (the map's title, the party's speech balloons). One left out
        // shows the game's letters squeezed into the HD font's narrower spacing.
        if (psm != 0x14u || w != 128u || (h != 128u && h != 64u) || page + bytes > PS2_RAM_SIZE)
            return;
        if (ParallelGS::hd_has_dynamic(key))
            return;
        std::shared_ptr<HdFont> font = g_font;
        ParallelGS::hd_register_dynamic(key, [font, type, w, h, glyphs]() { return drawPage(font, type, w, h, glyphs); });
    }
#endif

    // A line that spaces words apart with runs of spaces ("Default        One Back        Enter") is laid out in
    // columns: other things on screen (the name entry's feather, a column of values) sit where the game's own letters put
    // each word. The narrower HD letters pulled the later words left. For such a line the space gets, while the game
    // builds and draws it, the advance that puts the words after the runs back where they were (least squares, whole
    // page pixels); every other line keeps the HD space.
    struct SpaceOverride
    {
        uint32_t addr = 0;
        int16_t saved = 0;
        void restore(uint8_t *rdram)
        {
            if (addr)
                std::memcpy(rdram + addr, &saved, 2);
            addr = 0;
        }
    };
    SpaceOverride widenColumnSpaces(uint8_t *rdram, const uint8_t *text, int type)
    {
        SpaceOverride o;
#if PS2X_HAVE_PGS
        if (!g_font || (type != 0 && type != 2) || !g_font->has[0])
            return o;
        const FontType &ft = kTypes[type];
        const std::vector<PlacedGlyph> glyphs = layout(text, type, rdram);
        double origX = 0.0, hdX = 0.0, num = 0.0, den = 0.0;
        int spaces = 0, run = 0;
        for (const PlacedGlyph &g : glyphs)
        {
            if (g.idx < 0 || g.idx >= kAsciiGlyphs)
                continue;
            if (g.idx == 0)
            {
                ++spaces;
                ++run;
                origX += ft.cell - g_font->origTrim[type][0];
                continue;
            }
            if (run >= 3)
            {
                // This word should start at origX; with space advance a it starts at hdX + spaces * a.
                num += spaces * (origX - hdX);
                den += double(spaces) * spaces;
            }
            run = 0;
            int16_t trim = 0;
            std::memcpy(&trim, rdram + ft.trims + g.idx * 2, 2);
            hdX += ft.cell - trim;
            origX += ft.cell - (g_font->has[g.idx] ? g_font->origTrim[type][g.idx] : trim);
        }
        if (den <= 0.0)
            return o;
        const int advance = std::clamp(int(std::lround(num / den)), 1, ft.cell * 2);
        o.addr = ft.trims;
        std::memcpy(&o.saved, rdram + o.addr, 2);
        const int16_t trim = int16_t(ft.cell - advance);
        std::memcpy(rdram + o.addr, &trim, 2);
#endif
        return o;
    }

    void hookExtract(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // A thread switch inside a generated function returns from it early and later re-enters it in the middle;
        // such a re-entry is not a new call.
        if (ctx->pc != 0x0015D490u)
        {
            g_origExtract(rdram, ctx, runtime);
            return;
        }
        // Translated subtitles: the page is built from the translated copy (dothack_subtitles.cpp).
        {
            const uint32_t p = GPR_U32(ctx, 5), q = dothackSubtitleTranslate(rdram, ctx, runtime, p);
            if (q != p)
                SET_GPR_U32(ctx, 5, q);
        }
        // The string may be in the scratchpad (the field menu builds its lists there).
        const uint32_t self = GPR_U32(ctx, 4) & 0x01FFFFFFu, str = GPR_U32(ctx, 5), ret = GPR_U32(ctx, 31);
        uint8_t text[260] = {};
        for (int i = 0; i < 256; i++)
        {
            text[i] = READ8(str + uint32_t(i));
            if (!text[i])
                break;
        }
#if PS2X_HAVE_PGS
        if (!g_fontTried)
            prepareFont(rdram);
        int16_t type = 0;
        std::memcpy(&type, rdram + self + 0xD4, 2);
        SpaceOverride spaces = widenColumnSpaces(rdram, text, type);
        std::vector<PlacedGlyph> glyphs;
        if (g_font && type >= 0 && type < kFontTypes)
        {
            glyphs = layout(text, type, rdram);
            markPlayerName(glyphs, dothackPlayerName(rdram, ctx, runtime, false));
            markPlayerName(glyphs, dothackPlayerName(rdram, ctx, runtime, true));
        }
#endif
        // Run it to its return: the page is hashed right after, so it must be complete.
        runtime->eeScheduler().holdCheckpoints(true);
        g_origExtract(rdram, ctx, runtime);
        runtime->eeScheduler().holdCheckpoints(false);
#if PS2X_HAVE_PGS
        spaces.restore(rdram);
        if (g_font && !glyphs.empty() && ctx->pc == ret)
            registerPage(rdram, self, glyphs, type);
        else if (static const bool logIt = std::getenv("PS2X_HD_TEXT_LOG") != nullptr; logIt)
            std::fprintf(stderr, "[hdtext] not registered: type=%d glyphs=%zu returned=%d '%s'\n", int(type), glyphs.size(),
                         int(ctx->pc == ret), reinterpret_cast<const char *>(text));
#endif
    }
}

namespace
{
    // PS2X_HD_TEXT_WIDTHLOG=1: every ccKanjiStrWidth call (who asked, the text, the type, the width).
    PS2Runtime::RecompiledFunction g_origStrWidth = nullptr;
    void traceStrWidth(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t str = GPR_U32(ctx, 4), type = GPR_U32(ctx, 5), ra = GPR_U32(ctx, 31);
        char text[96] = {};
        for (int i = 0; i < 95 && str && str < 0x02000000u; i++)
            if (!(text[i] = char(rdram[str + uint32_t(i)])))
                break;
        g_origStrWidth(rdram, ctx, runtime);
        std::fprintf(stderr, "[strwidth] ra=%06x type=%u w=%d \"%s\"\n", ra, type, int(GPR_U32(ctx, 2)), text);
    }
}

int dothackOverlayKind(); // dothack_overlays.cpp

namespace
{
    // ccKanji::Disp from desktop.prg's name entry: its message window lines ("User registration is approved.", "To
    // start the game, select ...") start at a fixed margin, and the game's wide letters filled the window, so they read
    // as centred. The HD letters are narrower: those lines move right by half the width they lost.
    bool centredWindowLine(uint32_t ra)
    {
        switch (ra)
        {
        case 0x417C1Cu: case 0x417C9Cu: case 0x417D14u: case 0x417D94u: // "Registration process for" ...
        case 0x417E18u: case 0x417E90u: case 0x417F10u: case 0x417F94u: // "User registration is approved." ...
            return true;
        default:
            return false;
        }
    }
    void centreLine(uint8_t *rdram, R5900Context *ctx)
    {
#if PS2X_HAVE_PGS
        const uint32_t self = GPR_U32(ctx, 4), str = GPR_U32(ctx, 5);
        if (!g_font || dothackOverlayKind() != 3 || !centredWindowLine(GPR_U32(ctx, 31)) || self == 0u ||
            self >= 0x02000000u - 0x100u || str == 0u || str >= 0x02000000u - 256u)
            return;
        int16_t type = 0;
        std::memcpy(&type, rdram + self + 0xD4, 2);
        if (type != 0 && type != 2)
            return;
        uint8_t text[257] = {};
        std::memcpy(text, rdram + str, 256);
        int lost = 0;
        for (const PlacedGlyph &g : layout(text, type, rdram))
            if (g.idx >= 0 && g.idx < kAsciiGlyphs && g_font->has[g.idx])
            {
                int16_t trim = 0;
                std::memcpy(&trim, rdram + kTypes[type].trims + g.idx * 2, 2);
                lost += trim - g_font->origTrim[type][g.idx];
            }
        if (lost <= 0)
            return;
        float x = 0.0f;
        std::memcpy(&x, rdram + self + 0x40, 4);
        x += 0.5f * float(lost); // the caller sets +0x40 again before every call
        std::memcpy(rdram + self + 0x40, &x, 4);
#endif
    }

    PS2Runtime::RecompiledFunction g_origKanjiDisp = nullptr;
    // The same space advance as when the page was built (widenColumnSpaces), while ccKanji::Disp places the letters.
    SpaceOverride widenDispSpaces(uint8_t *rdram, R5900Context *ctx)
    {
        const uint32_t self = GPR_U32(ctx, 4), str = GPR_U32(ctx, 5);
        if (self == 0u || self >= 0x02000000u - 0x100u || str == 0u || str >= 0x02000000u - 256u)
            return {};
        int16_t type = 0;
        std::memcpy(&type, rdram + self + 0xD4, 2);
        uint8_t text[257] = {};
        std::memcpy(text, rdram + str, 256);
        return widenColumnSpaces(rdram, text, type);
    }
    void hookKanjiDisp(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        centreLine(rdram, ctx);
        SpaceOverride spaces = widenDispSpaces(rdram, ctx);
        if (spaces.addr)
        {
            // Run to its return with the changed advance (a thread switch would come back with the normal one).
            runtime->eeScheduler().holdCheckpoints(true);
            g_origKanjiDisp(rdram, ctx, runtime);
            runtime->eeScheduler().holdCheckpoints(false);
            spaces.restore(rdram);
            return;
        }
        g_origKanjiDisp(rdram, ctx, runtime);
    }
    void traceKanjiDisp(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        centreLine(rdram, ctx);
        const uint32_t str = GPR_U32(ctx, 5), ra = GPR_U32(ctx, 31);
        char text[64] = {};
        for (int i = 0; i < 63 && str && str < 0x02000000u; i++)
            if (!(text[i] = char(rdram[str + uint32_t(i)])))
                break;
        static std::unordered_map<std::string, int> seen;
        if (seen[std::to_string(ra) + text]++ == 0)
            std::fprintf(stderr, "[kdisp] ra=%06x a2=%d x=%.1f y=%.1f \"%s\"\n", ra, int(GPR_U32(ctx, 6)),
                         double(ctx->f[12]), double(ctx->f[13]), text);
        g_origKanjiDisp(rdram, ctx, runtime);
    }
}

void ps2xDothackTextInstall(PS2Runtime &runtime)
{
    if (std::getenv("PS2X_HD_TEXT_WIDTHLOG"))
    {
        g_origKanjiDisp = runtime.lookupFunction(0x0015E380u);
        if (g_origKanjiDisp)
            runtime.replaceFunction(0x0015E380u, &traceKanjiDisp);
        g_origStrWidth = runtime.lookupFunction(0x0015F2A0u);
        if (g_origStrWidth)
            runtime.replaceFunction(0x0015F2A0u, &traceStrWidth);
    }
    else
    {
        g_origKanjiDisp = runtime.lookupFunction(0x0015E380u); // ccKanji::Disp
        if (g_origKanjiDisp)
            runtime.replaceFunction(0x0015E380u, &hookKanjiDisp);
    }
    g_origExtract = runtime.lookupFunction(0x0015D490u); // ccKanji::Extract
    if (g_origExtract)
        runtime.replaceFunction(0x0015D490u, &hookExtract);
}
