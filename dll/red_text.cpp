#include "core.h"
#include "red_text.h"

#include <atomic>
#include <deque>
#include <string>
#include <cstring>
#include <cmath>
#include <vector>
#include <unordered_map>

namespace pc {
namespace {
constexpr const char* kPaintLinePattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC B8 04 00 00 48 8D AC 24 80 00 00 00 44 0F 29 BD 20";
constexpr const char* kPaintGlyphPattern =
    "41 57 41 56 41 55 41 54 56 57 55 53 48 81 EC 98 01 00 00 44 0F 29 B4 24 80 01 00 00 44 0F 29 AC 24 70 01 00 00 "
    "44 0F 29 A4 24 60 01 00 00 44 0F 29 9C 24 50 01 00 00 44 0F 29 94 24 40 01 00 00 44 0F 29 8C";
constexpr uintptr_t kGlyphReturnOffset = 0x9aa0dc2 - 0x9a9f100;

constexpr float kRed[3] = {0.0f, 0.75f, 0.63f};
constexpr float kGrey[3] = {0.593f, 0.081f, 0.61f};
constexpr float kGreyRed[3] = {0.0f, 0.2f, 0.6f};

uintptr_t g_paintLine = 0;
thread_local bool t_marked = false;
thread_local bool t_grey = false;

bool readable(const void* p, size_t n) {
    MEMORY_BASIC_INFORMATION m;
    if ((uintptr_t)p < 0x10000 || !VirtualQuery(p, &m, sizeof m) || m.State != MEM_COMMIT) return false;
    if (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return (uintptr_t)p + n <= (uintptr_t)m.BaseAddress + m.RegionSize;
}
}

extern "C" void* g_redOrig[5];
void* g_redOrig[5];

struct Band {
    std::string key;
    float y = 0, x0 = 0, x1 = 0;
    float timeX = 0;
    float contentY = 0;
    uint64_t frame = 0;
    std::vector<std::string> texts;
    float bottomOff = 0;
    uint64_t openFrame = 0;
    bool open = false;
};
std::atomic<uint64_t> g_frame{1};
std::vector<Band> g_bands;
constexpr size_t kMaxBands = 64;

struct LineInfo {
    std::string text;
    float x = 0, y = 0;
    bool marked = false, placed = false;
};
std::deque<LineInfo> g_older;
LineInfo g_prev, g_cur;

bool timeLike(const std::string& t) {
    if (t.empty() || t.size() > 40) return false;
    for (size_t i = 1; i + 2 < t.size(); i++)
        if (t[i] == ':' && isdigit((unsigned char)t[i - 1]) && isdigit((unsigned char)t[i + 1]) &&
            isdigit((unsigned char)t[i + 2]))
            return true;
    return false;
}

struct TimeRow {
    float x = 0, y = 0;
    uint64_t frame = 0;
    std::vector<std::string> texts;
} g_lastTime;

void recolourHeader(float y, float x0, float x1, float timeX);

void placeLine() {
    g_cur.placed = true;
    if (timeLike(g_cur.text)) {
        g_lastTime = {g_cur.x, g_cur.y, g_frame.load(), {g_cur.text}};
        auto add = [&](const LineInfo& o) {
            if (o.placed && std::fabs(o.y - g_cur.y) <= 12 && o.x < g_cur.x) g_lastTime.texts.push_back(o.text);
        };
        for (auto& o : g_older) add(o);
        add(g_prev);
    }
    uint64_t f = g_frame.load();
    if (!g_cur.marked) {
        for (auto& b : g_bands)
            if (b.open && b.openFrame == f && g_cur.y > b.contentY + b.bottomOff + 4) b.open = false;
        for (size_t i = 0; i < g_bands.size();) {
            auto& b = g_bands[i];
            if (std::fabs(g_cur.y - b.contentY) <= 4 && std::fabs(g_cur.x - (b.x0 + 4)) <= 4)
                g_bands.erase(g_bands.begin() + i);
            else
                i++;
        }
        return;
    }
    bool key = false;
    for (auto& b : g_bands)
        if (b.key == g_cur.text && std::fabs(g_cur.x - (b.x0 + 4)) <= 4) {
            b.frame = f;
            b.open = true;
            b.openFrame = f;
            key = true;
            recolourHeader(b.y, b.x0, b.x1, b.timeX);
        }
    if (!key) {
        Band* best = nullptr;
        for (auto& b : g_bands)
            if (b.open && b.openFrame == f && g_cur.y > b.contentY && g_cur.y - b.contentY < 2000 &&
                g_cur.x >= b.x0 - 4 && (!best || b.contentY > best->contentY))
                best = &b;
        if (best && g_cur.y - best->contentY >= best->bottomOff - 1) {
            best->bottomOff = g_cur.y - best->contentY;
            best->open = false;
        }
    }
    if (!g_prev.placed || !timeLike(g_prev.text)) return;
    float dy = g_cur.y - g_prev.y;
    if (dy < 8 || dy > 60 || g_prev.x <= g_cur.x) return;
    Band nb{g_cur.text, g_prev.y, g_cur.x - 4, g_prev.x + 120, g_prev.x, g_cur.y, g_frame.load(), {g_prev.text}};
    recolourHeader(nb.y, nb.x0, nb.x1, nb.timeX);
    for (auto& o : g_older)
        if (o.placed && std::fabs(o.y - g_prev.y) <= 12 && o.x < g_prev.x && o.x >= nb.x0) nb.texts.push_back(o.text);
    for (auto& b : g_bands)
        if (b.key == nb.key) {
            nb.bottomOff = b.bottomOff;
            nb.open = b.open;
            nb.openFrame = b.openFrame;
            b = nb;
            return;
        }
    nb.open = true;
    nb.openFrame = f;
    if (g_bands.size() >= kMaxBands) g_bands.erase(g_bands.begin());
    g_bands.push_back(nb);
}

bool inHeader(float x, float y, bool fromLine) {
    uint64_t f = g_frame.load();
    for (auto& b : g_bands) {
        if (fromLine && b.open && b.openFrame == f && y > b.contentY && y <= b.contentY + b.bottomOff + 4 &&
            x >= b.x0 - 4)
            return true;
        if (b.frame == f) continue;
        if (f - b.frame > 120) continue;
        if (std::fabs(y - b.y) > 12 || x < b.x0 || x > b.x1) continue;
        if (!fromLine) {
            if (x < b.timeX) return true;
            continue;
        }
        for (auto& t : b.texts)
            if (t == g_cur.text) return true;
    }
    return false;
}

struct GlyphKey {
    uint64_t font = 0;
    uint32_t glyph = 0;
    bool operator==(const GlyphKey& o) const { return font == o.font && glyph == o.glyph; }
};
std::vector<GlyphKey> g_markerGlyphs;
constexpr uint32_t kMarkerGlyphId = 1793;
GlyphKey g_lastGlyph, g_prevGlyph;
bool g_lastGlyphSet = false;
struct RowSprite {
    uintptr_t scene;
    uint64_t tag, opIdx, typedIdx, deferIdx;
    uint8_t tile[0x20];
    struct Typed {
        uintptr_t scene;
        uint64_t len6, len7;
    } typed[2];
    int nTyped = 0;
};
bool g_collecting = false;
struct RecentGlyph {
    RowSprite r;
    float x, y;
    uint64_t frame;
};
constexpr size_t kRecent = 512;
RecentGlyph g_recent[kRecent];
size_t g_recentN = 0;
bool g_recentPending = false, g_recentCollecting = false;
float g_recentX = 0, g_recentY = 0;
struct SceneSnap {
    uintptr_t scene;
    uint64_t len6, len7, len810;
};
std::vector<SceneSnap> g_scenes;

void snapScene(SceneSnap& s) {
    auto sc = (const uint8_t*)s.scene;
    if (!readable(sc + 0x700, 0x130)) return;
    s.len6 = *(const uint64_t*)(sc + 0x718);
    s.len7 = *(const uint64_t*)(sc + 0x730);
    s.len810 = *(const uint64_t*)(sc + 0x820);
}

void noteScene(uintptr_t scene) {
    for (auto& s : g_scenes)
        if (s.scene == scene) return;
    if (g_scenes.size() >= 8) return;
    SceneSnap s{scene, 0, 0, 0};
    snapScene(s);
    g_scenes.push_back(s);
}
std::vector<RowSprite> g_rowSprites;
std::atomic<bool> g_highlight{true};
bool g_glyphPending = false;
float g_rowY = -1e9f, g_rowStartX = 0, g_rowLastX = 0;
bool g_rowFirst = false, g_rowGrey = false;
float g_greyMarkerX = 0, g_greyShift = -1, g_collapsed = 0;
bool g_lineFirst = false;
bool g_lineNewRow = false;

bool isMarkerGlyph(const GlyphKey& k) {
    for (auto& m : g_markerGlyphs)
        if (m == k) return true;
    return false;
}

void headerForRow(float x0, float y) {
    uint64_t f = g_frame.load();
    auto& t = g_lastTime;
    if (t.frame != f || y - t.y < 8 || y - t.y > 60 || t.x <= x0) return;
    recolourHeader(t.y, x0 - 4, t.x + 120, t.x);
    std::string key = "\x01";
    for (auto& s : t.texts) key += s + "\x02";
    for (auto& b : g_bands)
        if (b.key == key && std::fabs(b.y - t.y) <= 2) {
            b.frame = f;
            return;
        }
    Band nb{key, t.y, x0 - 4, t.x + 120, t.x, y, f, t.texts};
    for (auto& b : g_bands)
        if (b.key == key) {
            b = nb;
            return;
        }
    if (g_bands.size() >= kMaxBands) g_bands.erase(g_bands.begin());
    g_bands.push_back(nb);
}

const float* g_recolourTo = kRed;

void recolour(float* c) {
    c[0] = g_recolourTo[0];
    c[1] = g_recolourTo[1];
    c[2] = g_recolourTo[2];
}

int recolourIn(const uint8_t* sc, size_t vec, size_t stride, size_t tagOff, size_t spriteOff, const RowSprite& r,
               uint64_t from) {
    uint64_t len = *(const uint64_t*)(sc + vec + 0x10);
    auto items = *(uint8_t* const*)(sc + vec + 8);
    if (from >= len || !readable(items + from * stride, (std::min<uint64_t>(len, from + 8) - from) * stride)) return 0;
    for (uint64_t i = from; i < len && i < from + 8; i++) {
        uint8_t* e = items + i * stride;
        if (tagOff != (size_t)-1 && *(uint64_t*)(e + tagOff) != r.tag) continue;
        if (memcmp(e + spriteOff + 8, r.tile, sizeof r.tile) != 0) continue;
        recolour((float*)(e + spriteOff + 0x48));
        return 1;
    }
    return 0;
}

int recolourAdded(const uint8_t* sc, size_t vec, size_t stride, size_t spriteOff, uint64_t from) {
    if (!readable(sc + vec, 0x18)) return 0;
    uint64_t len = *(const uint64_t*)(sc + vec + 0x10);
    auto items = *(uint8_t* const*)(sc + vec + 8);
    if (from >= len || len - from > 4096 || !readable(items + from * stride, (len - from) * stride)) return 0;
    int n = 0;
    for (uint64_t i = from; i < len; i++) {
        uint8_t* e = items + i * stride + spriteOff;
        for (auto& r : g_rowSprites)
            if (memcmp(e + 8, r.tile, sizeof r.tile) == 0) {
                recolour((float*)(e + 0x48));
                n++;
                break;
            }
    }
    return n;
}

void recolourHeader(float y, float x0, float x1, float timeX) {
    if (!g_highlight.load(std::memory_order_relaxed)) return;
    uint64_t f = g_frame.load();
    size_t n = std::min(g_recentN, kRecent);
    for (size_t k = 0; k < n; k++) {
        auto& g = g_recent[(g_recentN - 1 - k) % kRecent];
        if (g.frame != f) break;
        if (std::fabs(g.y - y) > 8 || g.x < x0 || g.x > x1) continue;
        auto sc = (const uint8_t*)g.r.scene;
        recolourIn(sc, 0x658, 0x100, 0, 8, g.r, g.r.opIdx);
        recolourIn(sc, g.r.tag == 6 ? 0x708 : 0x720, 0x70, (size_t)-1, 0, g.r, g.r.typedIdx);
        recolourIn(sc, 0x810, 0x108, 0x10, 0x18, g.r, g.r.deferIdx);
        for (int t = 0; t < g.r.nTyped; t++) {
            auto ts = (const uint8_t*)g.r.typed[t].scene;
            recolourIn(ts, 0x708, 0x70, (size_t)-1, 0, g.r, g.r.typed[t].len6);
            recolourIn(ts, 0x720, 0x70, (size_t)-1, 0, g.r, g.r.typed[t].len7);
        }
    }
    (void)timeX;
}

void markerPainted(float y) {
    headerForRow(g_rowStartX, y);
    g_recolourTo = g_rowGrey ? kGreyRed : kRed;
    {
        for (auto& s : g_scenes) {
            auto sc = (const uint8_t*)s.scene;
            recolourAdded(sc, 0x708, 0x70, 0, s.len6);
            recolourAdded(sc, 0x720, 0x70, 0, s.len7);
            recolourAdded(sc, 0x810, 0x108, 0x18, s.len810);
        }
    }
    for (auto& r : g_rowSprites) {
        auto sc = (const uint8_t*)r.scene;
        recolourIn(sc, 0x658, 0x100, 0, 8, r, r.opIdx);
        recolourIn(sc, r.tag == 6 ? 0x708 : 0x720, 0x70, (size_t)-1, 0, r, r.typedIdx);
        recolourIn(sc, 0x810, 0x108, 0x10, 0x18, r, r.deferIdx);
        for (int k = 0; k < r.nTyped; k++) {
            auto ts = (const uint8_t*)r.typed[k].scene;
            recolourIn(ts, 0x708, 0x70, (size_t)-1, 0, r, r.typed[k].len6);
            recolourIn(ts, 0x720, 0x70, (size_t)-1, 0, r, r.typed[k].len7);
        }
    }
    g_rowSprites.clear();
    g_recolourTo = kRed;
}

void setRed(float* color) {
    if (!readable(color, 16)) return;
    color[0] = kRed[0];
    color[1] = kRed[1];
    color[2] = kRed[2];
}

bool toggleRedHighlight() {
    bool on = !g_highlight.load();
    g_highlight = on;
    logf("red text: deleted-message highlight %s", on ? "on" : "off");
    return on;
}

std::unordered_map<const uint8_t*, float> g_collapsedWidth;

float collapseLeadingMarker(const uint8_t* shapedLine) {
    if (!readable(shapedLine, 0x10)) return 0;
    auto layout = *(uint8_t* const*)(shapedLine + 8);
    if (!readable(layout, 0x30)) return 0;
    uint64_t nRuns = *(const uint64_t*)(layout + 0x10);
    auto runs = *(uint8_t* const*)(layout + 8);
    if (!nRuns || nRuns > 4096 || !readable(runs, nRuns * 0x20)) return 0;
    float* first = nullptr;
    float next = -1;
    for (uint64_t r = 0; r < nRuns; r++) {
        uint64_t n = *(const uint64_t*)(runs + r * 0x20 + 0x10);
        auto g = *(uint8_t* const*)(runs + r * 0x20 + 8);
        if (!n || n > 1u << 16 || !readable(g, n * 0x18)) return 0;
        for (uint64_t k = 0; k < n; k++) {
            float x = *(float*)(g + k * 0x18);
            if (!first) {
                if (*(uint64_t*)(g + k * 0x18 + 8) != 0) return 0;
                first = (float*)(g + k * 0x18);
            } else if (next < 0) {
                next = x;
            }
        }
    }
    if (!first || next < 0) return 0;
    float w = next - *first;
    if (w <= 0.01f) {
        auto it = g_collapsedWidth.find(layout);
        return it == g_collapsedWidth.end() ? 0 : it->second;
    }
    if (w > 64) return 0;
    if (g_collapsedWidth.size() > 4096) g_collapsedWidth.clear();
    g_collapsedWidth[layout] = w;
    for (uint64_t r = 0; r < nRuns; r++) {
        uint64_t n = *(const uint64_t*)(runs + r * 0x20 + 0x10);
        auto g = *(uint8_t* const*)(runs + r * 0x20 + 8);
        for (uint64_t k = 0; k < n; k++) {
            auto x = (float*)(g + k * 0x18);
            if (x != first && *x > *first) *x -= w;
        }
    }
    return w;
}

extern "C" void redOnHook(int which, uint64_t* regs) {
    {
        static LARGE_INTEGER freq{}, last{};
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        if ((now.QuadPart - last.QuadPart) * 1000 > freq.QuadPart * 3) g_frame++;
        last = now;
    }
    if (which == 2 || which == 3) {
        if (!g_glyphPending && !g_recentPending) return;
        auto sc = (const uint8_t*)regs[3];
        auto sprite = (const uint8_t*)regs[2];
        uint64_t tag = which == 2 ? 6 : 7;
        RowSprite r{regs[3], tag, *(const uint64_t*)(sc + 0x668), *(const uint64_t*)(sc + (tag == 6 ? 0x718 : 0x730)),
                    *(const uint64_t*)(sc + 0x820), {}};
        memcpy(r.tile, sprite + 8, sizeof r.tile);
        if (g_recentPending) {
            g_recentPending = false;
            g_recent[g_recentN++ % kRecent] = {r, g_recentX, g_recentY, g_frame.load()};
            g_recentCollecting = true;
        }
        if (!g_glyphPending) return;
        g_glyphPending = false;
        noteScene(regs[3]);
        if (g_rowSprites.empty())
            for (auto& s : g_scenes) snapScene(s);
        g_rowSprites.push_back(r);
        g_collecting = true;
        return;
    }
    if (which == 4) {
        noteScene(regs[3]);
        if (g_recentCollecting && g_recentN) {
            auto& r = g_recent[(g_recentN - 1) % kRecent].r;
            auto sc = (const uint8_t*)regs[3];
            if (r.nTyped < 2) r.typed[r.nTyped++] = {regs[3], *(const uint64_t*)(sc + 0x718), *(const uint64_t*)(sc + 0x730)};
        }
        if (!g_collecting || g_rowSprites.empty()) return;
        auto& r = g_rowSprites.back();
        if (r.nTyped >= 2) return;
        auto sc = (const uint8_t*)regs[3];
        r.typed[r.nTyped++] = {regs[3], *(const uint64_t*)(sc + 0x718), *(const uint64_t*)(sc + 0x730)};
        return;
    }
    g_collecting = false;
    g_recentCollecting = false;
    if (which == 0) {
        if (g_cur.marked && g_lastGlyphSet && g_lastGlyph.font != g_prevGlyph.font && !isMarkerGlyph(g_lastGlyph) &&
            g_markerGlyphs.size() < 16) {
            g_markerGlyphs.push_back(g_lastGlyph);
            logf("red text: deleted marker is glyph %u of font %llu", g_lastGlyph.glyph,
                 (unsigned long long)g_lastGlyph.font);
        }
        g_lastGlyphSet = false;
        g_older.push_back(std::move(g_prev));
        if (g_older.size() > 6) g_older.pop_front();
        g_prev = std::move(g_cur);
        g_cur = LineInfo{};
        t_marked = false;
        t_grey = false;
        g_lineFirst = true;
        auto line = (const uint8_t*)regs[2];
        if (!readable(line, 0x60)) return;
        auto text = *(const char* const*)(line + 0x50);
        size_t len = *(const size_t*)(line + 0x58);
        if (len >= kDeletedMarkerLen && len < (1u << 16) && readable(text, len)) {
            t_marked = hasDeletedMarker(std::string_view(text, len));
            if (!t_marked && readable(text + 16, len) && hasDeletedMarker(std::string_view(text + 16, len))) {
                text += 16;
                t_marked = true;
            }
            if (len <= 64 || t_marked) g_cur.text.assign(text, std::min<size_t>(len, 256));
        }
        g_cur.marked = t_marked;
        if (g_cur.text.size() >= kDeletedMarkerLen) t_grey = isEditedLine(g_cur.text);
        g_collapsed = t_grey ? collapseLeadingMarker(line) : 0;
        return;
    }
    float x = *(float*)((uint8_t*)regs - 0x38);
    float y = *(float*)((uint8_t*)regs - 0x28);
    auto color = (float*)regs[11];
    bool fromLine = regs[4] == g_paintLine + kGlyphReturnOffset;
    g_recentPending = g_highlight.load(std::memory_order_relaxed) && !(fromLine && t_marked);
    g_recentX = x;
    g_recentY = y;
    if (fromLine && !g_cur.placed) {
        g_cur.x = x;
        g_cur.y = y;
        placeLine();
        g_lineNewRow = !(std::fabs(y - g_rowY) <= 2 && x >= g_rowLastX - 1);
        if (g_lineNewRow) {
            g_rowY = y;
            g_rowStartX = x;
            g_rowSprites.clear();
            g_rowFirst = true;
            g_rowGrey = false;
        }
    }
    if (fromLine) {
        g_rowLastX = x;
        g_prevGlyph = g_lastGlyph;
        g_lastGlyph = {regs[0], (uint32_t)regs[9]};
        g_lastGlyphSet = true;
        g_glyphPending = g_highlight.load(std::memory_order_relaxed) && !t_marked && g_rowSprites.size() < 4096;
        bool marker = (!g_markerGlyphs.empty() && isMarkerGlyph(g_lastGlyph)) ||
                      (g_lastGlyph.glyph == kMarkerGlyphId && g_lastGlyph.font != g_prevGlyph.font &&
                       g_prevGlyph.font != 0);
        bool lineFirst = g_lineFirst;
        g_lineFirst = false;
        if (lineFirst && t_grey && g_lineNewRow) {
            g_rowFirst = true;
            marker = true;
        }
        if (g_rowFirst) {
            g_rowFirst = false;
            if (marker) {
                g_rowGrey = true;
                marker = false;
                g_greyMarkerX = x;
                g_greyShift = lineFirst && t_grey && g_collapsed > 0 ? g_collapsed : -1;
            }
        } else if (g_rowGrey && !t_grey) {
            if (g_greyShift < 0) g_greyShift = std::max(0.0f, x - g_greyMarkerX);
            *(float*)((uint8_t*)regs - 0x38) = x - g_greyShift;
        }
        if (marker) {
            g_glyphPending = false;
            if (g_highlight.load(std::memory_order_relaxed)) markerPainted(y);
            else g_rowSprites.clear();
        }
    } else {
        g_glyphPending = false;
    }
    if (fromLine && t_marked && (t_grey || g_rowGrey) && g_highlight.load(std::memory_order_relaxed) &&
        readable(color, 16)) {
        color[0] = kGreyRed[0];
        color[1] = kGreyRed[1];
        color[2] = kGreyRed[2];
        return;
    }
    if (fromLine && !t_marked && (t_grey || g_rowGrey) && readable(color, 16)) {
        color[0] = kGrey[0];
        color[1] = kGrey[1];
        color[2] = kGrey[2];
    }
    if (!g_highlight.load(std::memory_order_relaxed)) return;
    if ((fromLine && t_marked) || (!g_bands.empty() && inHeader(x, y, fromLine))) setRed(color);
}

#define RED_STUB(N)                                                                                  \
    extern "C" void redStub##N();                                                                    \
    asm(".globl redStub" #N "\nredStub" #N ":\n"                                                     \
        "push %rcx\npush %rdx\npush %r8\npush %r9\nsub $0x88,%rsp\n"                                 \
        "movdqu %xmm4,0x20(%rsp)\nmovdqu %xmm5,0x30(%rsp)\n"                                        \
        "movdqu %xmm0,0x40(%rsp)\nmovdqu %xmm1,0x50(%rsp)\nmovdqu %xmm2,0x60(%rsp)\nmovdqu %xmm3,0x70(%rsp)\n" \
        "mov $" #N ",%ecx\nlea 0x88(%rsp),%rdx\ncall redOnHook\n"                                    \
        "movdqu 0x20(%rsp),%xmm4\nmovdqu 0x30(%rsp),%xmm5\n"                                        \
        "movdqu 0x40(%rsp),%xmm0\nmovdqu 0x50(%rsp),%xmm1\nmovdqu 0x60(%rsp),%xmm2\nmovdqu 0x70(%rsp),%xmm3\n" \
        "add $0x88,%rsp\npop %r9\npop %r8\npop %rdx\npop %rcx\n"                                    \
        "jmp *g_redOrig+" #N "*8(%rip)\n");

RED_STUB(0)
RED_STUB(1)
RED_STUB(2)
RED_STUB(3)
RED_STUB(4)

void installRedText() {
    uintptr_t line = findPattern(kPaintLinePattern);
    uintptr_t glyph = findPattern(kPaintGlyphPattern);
    if (!line || !glyph) {
        logf("red text: GPUI paint functions not found; deleted messages keep their normal colour");
        return;
    }
    g_paintLine = line;
    hook((void*)line, (void*)&redStub0, &g_redOrig[0], "paint_line");
    hook((void*)glyph, (void*)&redStub1, &g_redOrig[1], "paint_glyph");
    constexpr const char* kInsert =
        "55 41 57 41 56 41 54 56 57 53 48 81 EC 40 02 00 00 48 8D AC 24 80 00 00 00 48 C7 85 B8 01 00 00 FE FF FF FF "
        "48 89 CE 0F 10 42 60 0F 11 45 08 0F 10 42 50 0F 11 45 F8 0F 10 42 40 0F 11 45 E8 0F 10 02 0F 10 4A 10 0F 10 "
        "52 20 0F 10 5A 30 0F 11 5D D8 0F 11 55 C8 0F 11 4D B8 0F 11 45 A8 48 C7 45 A0 ";
    uintptr_t mono = findPattern((std::string(kInsert) + "06 00").c_str());
    uintptr_t sub = findPattern((std::string(kInsert) + "07 00").c_str());
    if (mono && sub) {
        hook((void*)mono, (void*)&redStub2, &g_redOrig[2], "scene glyph insert");
        hook((void*)sub, (void*)&redStub3, &g_redOrig[3], "scene glyph insert (subpixel)");
        if (uintptr_t typed = findPattern(
                "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC F8 01 00 00 48 8D AC 24 80 00 00 00 0F 29 BD 60 01 00 00 "
                "0F 29 B5 50 01 00 00 48 C7 85 48 01 00 00 FE FF FF FF 44 89"))
            hook((void*)typed, (void*)&redStub4, &g_redOrig[4], "scene typed insert");
    } else {
        logf("red text: scene insert not found; formatted deleted lines stay their normal colour");
    }
}
}
