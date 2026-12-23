// LOCAL PATCH: .hack//INFECTION subtitles in other languages (setting game.subtitles, PS2X_DOTHACK_SUBTITLES=pt-BR).
//
// The game keeps its text as messages: runs of lines, each line a C string, one zero between the lines of a message
// and more zeros after it ("Thank you so very much for\0inviting me today.\0\0\0"). Every piece of text it shows goes
// through the ccKanji helpers (Extract builds the letter page, Disp draws it, StrWidth/Strlen measure it, StrSeparate
// finds line N of a message, Strcat pads menu items into 16-letter cells). Each of those is hooked here: the string
// it receives is looked up (its whole message by hash, or the line alone) in legendas/<language>.tsv, and when found,
// the helper gets a pointer to a translated copy of that message in guest memory instead. The copy has the same
// number of lines, so the game walks it like the original; the game's own data is never changed.
//
// The copies live in the top 512 KB of RAM under the main thread's stack. ccHeap::InitFirst mallocs one pool from the
// end of the program up to there, its size fixed in the code: while it runs, that malloc is asked for 512 KB less and
// its s0 (the size it keeps using) is lowered the same, so the pool ends below the copies. The French fan translation
// moves the heap by the same amount on a real console. Only when a translation is on.
//
// The game's letters are ASCII (0x20-0x7E, plus two-byte symbols with 0x81-0x84 leads). Accented letters are written
// with ASCII signs no translated line uses (` \ { } ^ ~ < _ | [ ] = $); with the HD text on, those glyphs are drawn
// as the accented letters (dothack_text.cpp asks subtitleCodepoint()). Upper-case accents other than É lose the accent.
//
// File format (UTF-8, one entry per line, tab separated; no English text, only hashes of it):
//   B<16 hex digits: FNV-1a 64 of the message's bytes, lines joined by one zero>\t<line 1>\t<line 2>...
//   L<16 hex digits: FNV-1a 64 of one line's bytes>\t<line>
// In lines, \xHH is a raw byte (the game's symbol codes) and \\ a backslash; #W #Y... colour codes stay as they are.
// tools/dothack/text_extract.py and text_build.py make and check the file.
//
// PS2X_DOTHACK_SUBTITLE_FILE=<file> picks the table. PS2X_DOTHACK_TEXT_DUMP=<file> appends every message shown that
// has no translation (hash and text) to <file>, once each, to find what is left.
//
// Text with the player's name: the game replaces #0 (character) and #1 (user) in a message before showing it. What it
// shows is looked up again with the names turned back into those codes, and the names put into the translation.
// The party's speech is replaced from a template (ccAI::ChatMessageModify, also #a and #b): its template is translated.
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_settings.h"
#include "runtime/ee_scheduler.h"
#include <ps2_recompiled_functions.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
// (Not <windows.h>: this file shares a unity build unit with code that uses std::min/max.)
extern "C" __declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(void *module, wchar_t *name, unsigned long size);
#endif

extern uint32_t g_ps2GuestHeapEndOverride;
namespace ps2x::pgs
{
    bool active();
}

namespace dothack_subs
{
    constexpr uint32_t kArenaEnd = 0x01FF8000u;  // bottom of the main thread's stack
    constexpr uint32_t kArenaSize = 0x00080000u; // 512 KB
    constexpr uint32_t kArenaBase = kArenaEnd - kArenaSize;

    struct Table
    {
        std::unordered_map<uint64_t, std::vector<std::string>> messages; // game bytes per line
        std::unordered_map<uint64_t, std::string> lines;
    };

    std::unique_ptr<Table> g_table;
    std::mutex g_lock;
    // The copies in guest memory, in a ring: new ones take the place of the oldest, but never of one shown in the last two
    // minutes (the game keeps pointers to the text on screen).
    struct Placed
    {
        uint64_t key;
        uint32_t end;
        std::chrono::steady_clock::time_point used;
    };
    std::map<uint32_t, Placed> g_copies;             // guest address -> what is there
    std::unordered_map<uint64_t, uint32_t> g_placed; // source hash -> guest address of the copy
    uint32_t g_next = kArenaBase;
    constexpr auto kKeepCopy = std::chrono::seconds(120);
    // The game's own letters are on screen (no Vulkan or HD text off): they have no accents, so the copies get plain letters.
    bool g_plain = false;
    std::string g_language; // of the table in use
    std::string g_dumpPath;
    std::unordered_set<uint64_t> g_dumped;
    int g_codepoint[0x60] = {};
    uint8_t *g_rdram = nullptr;

    PS2Runtime::RecompiledFunction g_origInitFirst = nullptr, g_origMalloc = nullptr;
    bool g_inInitFirst = false;
    constexpr uint32_t kPoolSize = 0x01FFE000u - 0x0073A600u; // ccHeap::InitFirst's s0

    void hookInitFirst(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_inInitFirst = true;
        g_origInitFirst(rdram, ctx, runtime);
        g_inInitFirst = false;
    }

    void hookMalloc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool pool = g_inInitFirst && GPR_U32(ctx, 4) == kPoolSize - 0x10u;
        if (pool)
            SET_GPR_U32(ctx, 4, kPoolSize - 0x10u - kArenaSize);
        g_origMalloc(rdram, ctx, runtime);
        if (pool)
        {
            SET_GPR_U32(ctx, 16, GPR_U32(ctx, 16) - kArenaSize);
            std::fprintf(stderr, "[subs] game heap pool %08x + %x (512 KB left for translations at %08x)\n", GPR_U32(ctx, 2),
                         GPR_U32(ctx, 16), kArenaBase);
        }
    }

    PS2Runtime::RecompiledFunction g_origDisp = nullptr, g_origWidth = nullptr, g_origLen = nullptr, g_origSep = nullptr,
                                   g_origCat = nullptr;

    // Accented letter -> the ASCII sign that carries it.
    struct Accent
    {
        uint32_t cp;
        char sign;
        char plain; // without the accent
    };
    const Accent kAccents[] = {
        {0xE1, '`', 'a'}, {0xE9, '\\', 'e'}, {0xED, '{', 'i'}, {0xF3, '}', 'o'}, {0xFA, '^', 'u'}, {0xE2, '~', 'a'}, {0xEA, '<', 'e'},
        {0xF4, '_', 'o'}, {0xE3, '|', 'a'}, {0xF5, '[', 'o'}, {0xE7, ']', 'c'}, {0xE0, '=', 'a'}, {0xC9, '$', 'E'},
    };

    uint64_t fnv(const uint8_t *p, size_t n)
    {
        uint64_t h = 1469598103934665603ull;
        for (size_t i = 0; i < n; i++)
        {
            h ^= p[i];
            h *= 1099511628211ull;
        }
        return h;
    }

    // One UTF-8 line of the file to the game's bytes.
    std::string toGame(const std::string &in)
    {
        std::string out;
        for (size_t i = 0; i < in.size();)
        {
            const uint8_t c = uint8_t(in[i]);
            if (c == '\\' && i + 1 < in.size())
            {
                if (in[i + 1] == 'x' && i + 3 < in.size())
                {
                    out += char(std::strtoul(in.substr(i + 2, 2).c_str(), nullptr, 16));
                    i += 4;
                }
                else
                {
                    out += in[i + 1];
                    i += 2;
                }
                continue;
            }
            if (c < 0x80)
            {
                out += char(c);
                i++;
                continue;
            }
            uint32_t cp = 0;
            int len = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : 2;
            cp = c & (len == 2 ? 0x1F : len == 3 ? 0x0F : 0x07);
            for (int k = 1; k < len && i + k < in.size(); k++)
                cp = (cp << 6) | (uint8_t(in[i + k]) & 0x3F);
            i += len;
            char sign = 0;
            for (const Accent &a : kAccents)
                if (a.cp == cp)
                    sign = a.sign;
            if (sign)
            {
                out += sign;
                continue;
            }
            switch (cp)
            {
            case 0xC1: case 0xC0: case 0xC2: case 0xC3: out += 'A'; break;
            case 0xCD: out += 'I'; break;
            case 0xD3: case 0xD4: case 0xD5: out += 'O'; break;
            case 0xDA: out += 'U'; break;
            case 0xCA: out += 'E'; break;
            case 0xC7: out += 'C'; break;
            case 0xFC: out += 'u'; break;
            case 0x2018: case 0x2019: out += '\''; break;
            case 0x201C: case 0x201D: out += '"'; break;
            case 0x2013: case 0x2014: out += '-'; break;
            case 0x2026: out += "..."; break;
            case 0xAA: out += 'a'; break;
            case 0xBA: case 0xB0: out += 'o'; break;
            default: out += '?'; break;
            }
        }
        return out;
    }

    bool parseHash(const std::string &s, uint64_t &h)
    {
        if (s.size() != 17)
            return false;
        char *end = nullptr;
        h = std::strtoull(s.c_str() + 1, &end, 16);
        return end && *end == '\0';
    }

    std::filesystem::path findTable(const std::string &language)
    {
        namespace fs = std::filesystem;
        if (const char *f = std::getenv("PS2X_DOTHACK_SUBTITLE_FILE"))
            return f;
        std::vector<fs::path> dirs;
#if defined(_WIN32)
        wchar_t exe[1024] = {};
        if (GetModuleFileNameW(nullptr, exe, 1024))
            dirs.push_back(fs::path(exe).parent_path());
#endif
        const fs::path elfDir = ps2x::settings::filePath().parent_path();
        dirs.push_back(elfDir / "..");
        dirs.push_back(elfDir);
        std::error_code ec;
        for (const fs::path &d : dirs)
            if (fs::exists(d / "legendas" / (language + ".tsv"), ec))
                return d / "legendas" / (language + ".tsv");
        return {};
    }

    bool load(const std::string &language)
    {
        const std::filesystem::path path = findTable(language);
        std::ifstream in(path, std::ios::binary);
        if (path.empty() || !in)
        {
            std::fprintf(stderr, "[subs] no subtitle file for '%s' (legendas/%s.tsv): English text kept\n", language.c_str(),
                         language.c_str());
            return false;
        }
        auto table = std::make_unique<Table>();
        std::string line;
        while (std::getline(in, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.size() < 18 || (line[0] != 'B' && line[0] != 'L'))
                continue;
            std::vector<std::string> fields;
            size_t start = 0;
            for (;;)
            {
                const size_t tab = line.find('\t', start);
                fields.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
                if (tab == std::string::npos)
                    break;
                start = tab + 1;
            }
            uint64_t h = 0;
            if (fields.size() < 2 || !parseHash(fields[0], h))
                continue;
            if (line[0] == 'L')
                table->lines[h] = toGame(fields[1]);
            else
            {
                std::vector<std::string> lines;
                for (size_t i = 1; i < fields.size(); i++)
                    lines.push_back(toGame(fields[i]));
                table->messages[h] = std::move(lines);
            }
        }
        g_language = language;
        std::fprintf(stderr, "[subs] %s: %zu messages, %zu lines from %s\n", language.c_str(), table->messages.size(),
                     table->lines.size(), path.string().c_str());
        g_table = std::move(table);
        return true;
    }

    inline uint8_t peek(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t a)
    {
        return READ8(a);
    }

    // A byte that can be inside text (the second byte of a symbol can be anything from 0x40).
    inline bool textByte(uint8_t c) { return c >= 0x20 && c != 0x7F; }

    void dump(uint64_t h, const std::vector<std::string> &lines)
    {
        if (g_dumpPath.empty() || !g_dumped.insert(h).second)
            return;
        if (FILE *f = std::fopen(g_dumpPath.c_str(), "ab"))
        {
            std::fprintf(f, "B%016llx", (unsigned long long)h);
            for (const std::string &l : lines)
            {
                std::fputc('\t', f);
                for (unsigned char c : l)
                {
                    if (c >= 0x80 || c == '\\')
                        std::fprintf(f, c == '\\' ? "\\\\" : "\\x%02X", c);
                    else
                        std::fputc(c, f);
                }
            }
            std::fputc('\n', f);
            std::fclose(f);
        }
    }

    uint32_t place(uint64_t key, const std::vector<std::string> &lines)
    {
        const auto now = std::chrono::steady_clock::now();
        {
            static const bool s_hdTextOff = []() { const char *v = std::getenv("PS2X_HD_TEXT"); return v && v[0] == '0'; }();
            const bool plain = s_hdTextOff || !ps2x::pgs::active();
            if (plain != g_plain) // the renderer only tells once it has started
            {
                g_plain = plain;
                g_placed.clear();
            }
        }
        auto it = g_placed.find(key);
        if (it != g_placed.end())
        {
            if (auto copy = g_copies.find(it->second); copy != g_copies.end())
                copy->second.used = now;
            return it->second;
        }
        size_t bytes = 2;
        for (const std::string &l : lines)
            bytes += l.size() + 1;
        bytes = (bytes + 15) & ~size_t(15);
        if (bytes > kArenaSize)
            return 0;
        uint32_t at = 0;
        for (int laps = 0; !at && laps < 2;)
        {
            if (g_next + bytes > kArenaEnd)
            {
                g_next = kArenaBase;
                ++laps;
                continue;
            }
            // The first copy in the way that is still in use: go on after it.
            uint32_t busyEnd = 0;
            for (auto c = g_copies.lower_bound(g_next); c != g_copies.end() && c->first < g_next + bytes; ++c)
                if (now - c->second.used < kKeepCopy)
                    busyEnd = c->second.end;
            if (busyEnd)
                g_next = busyEnd;
            else
                at = g_next;
        }
        if (!at)
            return 0; // all of it in use (never seen): this text stays in English
        for (auto c = g_copies.lower_bound(at); c != g_copies.end() && c->first < at + bytes;)
        {
            if (auto k = g_placed.find(c->second.key); k != g_placed.end() && k->second == c->first)
                g_placed.erase(k);
            c = g_copies.erase(c);
        }
        g_next = at + uint32_t(bytes);
        g_copies[at] = Placed{key, g_next, now};
        uint8_t *dst = g_rdram + at;
        std::memset(dst, 0, bytes);
        size_t o = 0;
        for (const std::string &l : lines)
        {
            std::memcpy(dst + o, l.data(), l.size());
            if (g_plain)
                for (size_t i = 0; i < l.size(); i++)
                    for (const Accent &a : kAccents)
                        if (dst[o + i] == uint8_t(a.sign))
                            dst[o + i] = uint8_t(a.plain);
            o += l.size() + 1;
        }
        g_placed.emplace(key, at);
        return at;
    }
}

namespace dothack_subs
{
    // The player's names: the save's data (its address is in a global of the game's program, $gp - 0x7118) starts with the
    // character's name, and the user's is at +0x18.
    std::string playerName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t offset)
    {
        const uint32_t save = READ32(GPR_U32(ctx, 28) - 0x7118u);
        if (save < 0x00100000u || save >= 0x01FF0000u)
            return {};
        std::string name;
        for (uint32_t i = 0; i < 20; i++)
        {
            const uint8_t c = peek(rdram, ctx, runtime, save + offset + i);
            if (c == 0)
                return name;
            if (c < 0x20 || c >= 0x7F)
                return {};
            name += char(c);
        }
        return {};
    }

    std::string replaceAll(std::string text, const std::string &from, const std::string &to)
    {
        for (size_t at = 0; !from.empty() && (at = text.find(from, at)) != std::string::npos; at += to.size())
            text.replace(at, from.size(), to);
        return text;
    }

    // The message as the game's data has it, with #0 / #1 where the player's names are now; the guest address of line
    // lineOfP of its translation with the names in, or 0. Called with g_lock held.
    uint32_t translateWithNames(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const std::vector<std::string> &lines, int lineOfP)
    {
        const std::string character = playerName(rdram, ctx, runtime, 0), user = playerName(rdram, ctx, runtime, 0x18);
        for (const bool withUser : {false, true})
        {
            const std::string &name = withUser ? user : character;
            const std::string code = withUser ? "#1" : "#0";
            if (name.size() < 2)
                continue;
            std::vector<std::string> source;
            bool found = false;
            std::vector<uint8_t> bytes;
            for (const std::string &l : lines)
            {
                source.push_back(replaceAll(l, name, code));
                found = found || source.back() != l;
                if (!bytes.empty() || source.size() > 1)
                    bytes.push_back(0);
                bytes.insert(bytes.end(), source.back().begin(), source.back().end());
            }
            if (!found)
                continue;
            const uint64_t nameHash = fnv(reinterpret_cast<const uint8_t *>(name.data()), name.size());
            const uint64_t h = fnv(bytes.data(), bytes.size());
            if (const auto m = g_table->messages.find(h); m != g_table->messages.end() && m->second.size() == lines.size())
            {
                std::vector<std::string> named;
                uint32_t off = 0;
                for (size_t i = 0; i < m->second.size(); i++)
                {
                    named.push_back(replaceAll(m->second[i], code, name));
                    if (int(i) < lineOfP)
                        off += uint32_t(named.back().size()) + 1;
                }
                const uint32_t at = place(h ^ (nameHash * 3u), named);
                return at ? at + off : 0;
            }
            const std::string &mine = source[size_t(lineOfP)];
            const uint64_t lh = fnv(reinterpret_cast<const uint8_t *>(mine.data()), mine.size());
            if (const auto l = g_table->lines.find(lh); l != g_table->lines.end() && mine != lines[size_t(lineOfP)])
                return place(lh ^ (nameHash * 5u), {replaceAll(l->second, code, name)});
        }
        return 0;
    }

    // A row the game puts together from 16-letter cells ("Level           EXP             Money           Class
    // Blademaster     "): each cell on its own. 0 when none is known. Called with g_lock held.
    uint32_t translateCells(const std::string &line)
    {
        // The trade window's row starts with four button signs and 8 spaces, then "Approve" and the names in cells.
        constexpr const char *kTradeHead = "%9%A%9%A%9%A%9%A        ";
        const size_t first = line.compare(0, 24, kTradeHead) == 0 ? 24 : 0;
        // The field's row ends with this notice, in place of a cell; the game draws its 18 letters.
        constexpr const char *kMail = "You have new mail.", *kMailPt = "Voc< tem e-mail!  ";
        const size_t mail = line.size() >= 50 && line.compare(line.size() - 18, 18, kMail) == 0 ? 18 : 0;
        const size_t end = line.size() - mail;
        if (line.size() < 32 || ((end - first) & 15) != 0)
            return 0;
        std::string out = line.substr(0, first);
        for (size_t i = first; i < end; i += 16)
        {
            std::string cell = line.substr(i, 16);
            const size_t length = cell.find_last_not_of(' ') + 1;
            if (length > 1)
            {
                const auto l = g_table->lines.find(fnv(reinterpret_cast<const uint8_t *>(cell.data()), length));
                if (l != g_table->lines.end() && l->second.size() <= 16)
                    cell = l->second + std::string(16 - l->second.size(), ' ');
            }
            out += cell;
        }
        if (mail)
            out += g_language == "pt-BR" ? kMailPt : kMail;
        if (out == line)
            return 0;
        return place(fnv(reinterpret_cast<const uint8_t *>(line.data()), line.size()) ^ 0xC3115ull, {out});
    }

    // The address the helper should read instead of `p` (or `p` when there is no translation).
    uint32_t translate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t p)
    {
        if (!g_table || p == 0)
            return p;
        const uint32_t phys = p & 0x01FFFFFFu;
        if (p < 0x70000000u && phys >= kArenaBase && phys < kArenaEnd)
        {
            // Already a copy: on screen, so its place is not given to another text.
            std::lock_guard<std::mutex> hold(g_lock);
            if (auto c = g_copies.upper_bound(phys | kArenaBase); c != g_copies.begin())
                std::prev(c)->second.used = std::chrono::steady_clock::now();
            return p;
        }
        if (!textByte(peek(rdram, ctx, runtime, p)))
            return p;
        // The message around p: back over whole lines to the zero pair before it, forward to the zero pair after.
        uint32_t start = p;
        if (p > 2 && peek(rdram, ctx, runtime, p - 1) != 0)
        {
            // p points into the middle of a line. A table of 16-letter cells in one line ("Physical:       Magical:
            // Attack ...", drawn one cell at a time) is known by its whole line; any other piece is not.
            uint32_t q = p;
            int n = 0;
            while (q > 0 && n < 512 && textByte(peek(rdram, ctx, runtime, q - 1)))
            {
                q--;
                n++;
            }
            if (n > 0 && n < 512 && q > 0 && peek(rdram, ctx, runtime, q - 1) == 0)
            {
                char head[24];
                for (int i = 0; i < 24; i++)
                    head[i] = char(peek(rdram, ctx, runtime, q + uint32_t(i)));
                const int shift = std::memcmp(head, "%9%A%9%A%9%A%9%A        ", 24) == 0 ? 8 : 0; // the trade window's row
                if (((n - shift) & 15) == 0)
                {
                    const uint32_t line = translate(rdram, ctx, runtime, q);
                    if (line != q)
                    {
                        uint32_t length = 0, copyLength = 0;
                        while (length < 512 && peek(rdram, ctx, runtime, q + length))
                            length++;
                        while (copyLength < 512 && peek(rdram, ctx, runtime, line + copyLength))
                            copyLength++;
                        if (length == copyLength)
                            return line + uint32_t(n);
                    }
                }
            }
            // What is before p is something else (a structure's bytes that look like letters): the text starts at p.
            // Only a whole known text is taken here, never one that merely ends like another.
            std::string rest;
            for (uint32_t a = p; rest.size() < 512 && textByte(peek(rdram, ctx, runtime, a)); a++)
                rest += char(peek(rdram, ctx, runtime, a));
            const uint64_t rh = fnv(reinterpret_cast<const uint8_t *>(rest.data()), rest.size());
            std::lock_guard<std::mutex> hold(g_lock);
            if (rest.size() >= 6)
            {
                if (const auto l = g_table->lines.find(rh); l != g_table->lines.end())
                {
                    const uint32_t at = place(rh ^ 0x9E3779B97F4A7C15ull, {l->second});
                    return at ? at : p;
                }
                if (const auto m = g_table->messages.find(rh); m != g_table->messages.end() && m->second.size() == 1)
                {
                    const uint32_t at = place(rh, m->second);
                    return at ? at : p;
                }
            }
            if (!g_dumpPath.empty())
                dump(rh, {"(" + std::to_string(n) + " letters in) " + rest.substr(0, 80)});
            return p;
        }
        for (int guard = 0; guard < 2048 && start > 2; guard++)
        {
            const uint8_t a = peek(rdram, ctx, runtime, start - 1), b = peek(rdram, ctx, runtime, start - 2);
            if (a != 0 || b == 0 || !textByte(b))
                break;
            uint32_t q = start - 2;
            int n = 0;
            while (q > 0 && n < 512 && textByte(peek(rdram, ctx, runtime, q - 1)))
            {
                q--;
                n++;
            }
            if (n >= 512 || q == 0 || peek(rdram, ctx, runtime, q - 1) != 0)
                break; // not text before: p's line starts the message
            start = q;
        }
        std::vector<uint8_t> bytes;
        std::vector<std::string> lines(1);
        int lineOfP = -1;
        for (uint32_t a = start; bytes.size() < 8192; a++)
        {
            if (a == p)
                lineOfP = int(lines.size()) - 1;
            const uint8_t c = peek(rdram, ctx, runtime, a);
            if (c == 0)
            {
                if (lines.back().empty())
                {
                    lines.pop_back();
                    if (!bytes.empty())
                        bytes.pop_back();
                    break;
                }
                bytes.push_back(0);
                lines.emplace_back();
                continue;
            }
            if (!textByte(c))
            {
                // Something else follows p's line in memory (a buffer the game wrote one line into): the message ends
                // before it. Giving up here left the line in English, or drew a translated page with the English widths.
                if (lineOfP < 0 || lineOfP == int(lines.size()) - 1)
                    return p;
                bytes.resize(bytes.size() - lines.back().size() - 1);
                lines.pop_back();
                break;
            }
            bytes.push_back(c);
            lines.back().push_back(char(c));
        }
        if (lineOfP < 0 || lines.empty())
            return p;
        const uint64_t h = fnv(bytes.data(), bytes.size());
        std::lock_guard<std::mutex> hold(g_lock);
        auto m = g_table->messages.find(h);
        if (m != g_table->messages.end() && m->second.size() == lines.size())
        {
            const uint32_t at = place(h, m->second);
            if (!at)
                return p;
            uint32_t off = 0;
            for (int i = 0; i < lineOfP; i++)
                off += uint32_t(m->second[size_t(i)].size()) + 1;
            return at + off;
        }
        // The same without the lines around it that are left over from a longer text in the same buffer: the largest run of
        // lines with p's in it that is a message.
        if (lines.size() > 1)
        {
            std::vector<size_t> starts;
            size_t at = 0;
            for (const std::string &l : lines)
            {
                starts.push_back(at);
                at += l.size() + 1;
            }
            const int count = int(lines.size()), low = std::max(0, lineOfP - 7), high = std::min(count, lineOfP + 8);
            for (int size = std::min(count - 1, high - low); size >= 1; size--)
                for (int j = std::max(low, lineOfP - size + 1); j <= lineOfP && j + size <= high; j++)
                {
                    const size_t from = starts[size_t(j)], to = starts[size_t(j + size - 1)] + lines[size_t(j + size - 1)].size();
                    const uint64_t rh = fnv(bytes.data() + from, to - from);
                    const auto part = g_table->messages.find(rh);
                    if (part == g_table->messages.end() || int(part->second.size()) != size)
                        continue;
                    const uint32_t copy = place(rh, part->second);
                    if (!copy)
                        return p;
                    uint32_t off = 0;
                    for (int i = j; i < lineOfP; i++)
                        off += uint32_t(part->second[size_t(i - j)].size()) + 1;
                    return copy + off;
                }
        }
        // The line alone (text the game copied or put together somewhere else), also without the colour code the game
        // puts in front of a selected item ("#GData01").
        const std::string &mine = lines[size_t(lineOfP)];
        for (size_t skip = 0; skip + 2 <= mine.size() && skip <= 4; skip += 2)
        {
            if (skip && mine[skip - 2] != '#')
                break;
            const uint64_t lh = fnv(reinterpret_cast<const uint8_t *>(mine.data()) + skip, mine.size() - skip);
            auto l = g_table->lines.find(lh);
            if (l == g_table->lines.end())
                continue;
            const uint64_t key = lh ^ 0x9E3779B97F4A7C15ull ^ (uint64_t(skip ? uint8_t(mine[1]) : 0) << 56);
            const uint32_t at = place(key, {mine.substr(0, skip) + l->second});
            return at ? at : p;
        }
        if (const uint32_t at = translateWithNames(rdram, ctx, runtime, lines, lineOfP))
            return at;
        if (const uint32_t at = translateCells(mine))
            return at;
        // The play time in the list of saves, put together by the game's own sprintf: "Time   0:14:04".
        constexpr const char *kTime = "Time   ", *kTimePt = "Tempo  ";
        if (g_language == "pt-BR" && mine.size() > 11 && mine.compare(0, 7, kTime) == 0 && mine.find(':') != std::string::npos)
        {
            const uint64_t key = fnv(reinterpret_cast<const uint8_t *>(mine.data()), mine.size()) ^ 0x71E3ull;
            if (const uint32_t at = place(key, {kTimePt + mine.substr(7)}))
                return at;
        }
        dump(h, lines);
        return p;
    }

    // Each helper: swap its string argument (on a fresh call; a re-entry after a thread switch keeps what it had) and
    // run it to its end.
    template <PS2Runtime::RecompiledFunction *Orig, uint32_t Entry, int Reg>
    void hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == Entry)
        {
            const uint32_t p = GPR_U32(ctx, Reg);
            const uint32_t q = translate(rdram, ctx, runtime, p);
            if (q != p)
                SET_GPR_U32(ctx, Reg, q);
        }
        (*Orig)(rdram, ctx, runtime);
    }
}

// Glyph `index` (0 = space) of the game's font as the HD text should draw it.
int dothackSubtitleCodepoint(int index)
{
    if (index >= 0 && index < 0x60 && dothack_subs::g_codepoint[index])
        return dothack_subs::g_codepoint[index];
    return 0x20 + index;
}

// The player's character and user names, for the HD text: signs in them are signs, not accents.
std::string dothackPlayerName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, bool user)
{
    return dothack_subs::g_table ? dothack_subs::playerName(rdram, ctx, runtime, user ? 0x18u : 0u) : std::string();
}

namespace dothack_subs
{
    PS2Runtime::RecompiledFunction g_origModify = nullptr;
}
// gcmn.prg's ccAI::ChatMessageModify(this, template, #1, #a, #b): fills in the party's speech.
void dothackSubtitlesOverlay(PS2Runtime &runtime)
{
    using namespace dothack_subs;
    constexpr uint32_t kModify = 0x00586190u;
    if (!g_table)
        return;
    const PS2Runtime::RecompiledFunction now = runtime.lookupFunction(kModify);
    if (!now || now == &hook<&g_origModify, kModify, 5>)
        return;
    g_origModify = now;
    runtime.replaceFunction(kModify, &hook<&g_origModify, kModify, 5>);
}

uint32_t dothackSubtitleTranslate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t p)
{
    return dothack_subs::translate(rdram, ctx, runtime, p);
}

// Before the game starts: reads the setting and the table, keeps the copies' memory out of the heap, hooks the helpers.
void ps2xDothackSubtitlesInstall(PS2Runtime &runtime, uint8_t *rdram)
{
    using namespace dothack_subs;
    std::string language = ps2x::settings::get("game", "subtitles");
    if (const char *env = std::getenv("PS2X_DOTHACK_SUBTITLES"))
        language = env;
    if (language.empty() || language == "en" || language == "ja")
        return;
    g_rdram = rdram;
    if (!rdram || !load(language))
        return;
    if (const char *d = std::getenv("PS2X_DOTHACK_TEXT_DUMP"))
        g_dumpPath = d;
    for (const Accent &a : kAccents)
        g_codepoint[uint8_t(a.sign) - 0x20] = int(a.cp);
    if (g_ps2GuestHeapEndOverride == 0 || g_ps2GuestHeapEndOverride > kArenaBase)
        g_ps2GuestHeapEndOverride = kArenaBase;
    g_origInitFirst = runtime.lookupFunction(0x00100370u); // ccHeap::InitFirst
    g_origMalloc = runtime.lookupFunction(0x00131A20u);    // malloc
    if (!g_origInitFirst || !g_origMalloc)
    {
        g_table.reset();
        return;
    }
    runtime.replaceFunction(0x00100370u, &hookInitFirst);
    runtime.replaceFunction(0x00131A20u, &hookMalloc);
    g_origDisp = runtime.lookupFunction(0x0015E380u);  // ccKanji::Disp(char *, int, float, float)
    g_origWidth = runtime.lookupFunction(0x0015F2A0u); // ccKanjiStrWidth(char *, int)
    g_origLen = runtime.lookupFunction(0x0015F120u);   // ccKanjiStrlen(char *)
    g_origSep = runtime.lookupFunction(0x0015F860u);   // ccKanjiStrSeparate(char *, int)
    g_origCat = runtime.lookupFunction(0x0015EED0u);   // ccKanjiStrcat(char *, char *, int)
    if (g_origDisp)
        runtime.replaceFunction(0x0015E380u, &hook<&g_origDisp, 0x0015E380u, 5>);
    if (g_origWidth)
        runtime.replaceFunction(0x0015F2A0u, &hook<&g_origWidth, 0x0015F2A0u, 4>);
    if (g_origLen)
        runtime.replaceFunction(0x0015F120u, &hook<&g_origLen, 0x0015F120u, 4>);
    if (g_origSep)
        runtime.replaceFunction(0x0015F860u, &hook<&g_origSep, 0x0015F860u, 4>);
    if (g_origCat)
        runtime.replaceFunction(0x0015EED0u, &hook<&g_origCat, 0x0015EED0u, 5>);
}
