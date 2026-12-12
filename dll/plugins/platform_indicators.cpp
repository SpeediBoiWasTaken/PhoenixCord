#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core.h"

namespace pc {
namespace {
uintptr_t g_base = 0;
template <typename F>
F at(uintptr_t rva) { return (F)(g_base + rva); }

enum Platform : uint8_t { Desktop, Mobile, Web, Embedded, Vr, PlatformCount };
enum Status : uint8_t { None, Online, Idle, Dnd, Offline };

constexpr uint16_t kIcons[PlatformCount] = {0x219, 0x196, 0x13a, 0x137, 0x2a8};
constexpr const char* kKeys[PlatformCount] = {"desktop", "mobile", "web", "embedded", "vr"};

struct Presence {
    Status s[PlatformCount] = {};
    bool any() const {
        for (auto v : s)
            if (v != None) return true;
        return false;
    }
};

std::mutex g_mu;
std::unordered_map<uint64_t, Presence> g_presence;
uint64_t g_self = 0;
Presence g_selfSessions;
std::atomic<bool> g_dirty{false};
std::atomic<bool> g_refreshRun{false};
std::thread g_refresher;
std::unordered_map<uint64_t, Presence> g_phoenix;
std::vector<uintptr_t> g_tables;
std::atomic<bool> g_phoenixMiss{false};
std::atomic<bool> g_showList{true};
std::atomic<bool> g_showMessages{true};

uint64_t idOf(const json& v) {
    if (v.is_string()) return strtoull(v.get<std::string>().c_str(), nullptr, 10);
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    return 0;
}

Status statusOf(const std::string& s) {
    if (s == "online") return Online;
    if (s == "idle") return Idle;
    if (s == "dnd") return Dnd;
    if (s == "offline" || s == "invisible") return Offline;
    return None;
}

Presence fromClientStatus(const json& cs) {
    Presence p;
    if (!cs.is_object()) return p;
    for (int i = 0; i < PlatformCount; i++) {
        auto it = cs.find(kKeys[i]);
        if (it != cs.end() && it->is_string()) p.s[i] = statusOf(it->get<std::string>());
    }
    return p;
}

void storePresence(uint64_t user, const json& obj) {
    if (!user || !obj.is_object()) return;
    auto cs = obj.find("client_status");
    if (cs == obj.end()) {
        if (obj.value("status", std::string()) == "offline" && g_presence.erase(user)) g_dirty = true;
        return;
    }
    Presence p = fromClientStatus(*cs);
    auto it = g_presence.find(user);
    if (p.any()) {
        if (it == g_presence.end() || memcmp(it->second.s, p.s, sizeof p.s) != 0) {
            g_presence[user] = p;
            g_dirty = true;
        }
    } else if (it != g_presence.end()) {
        g_presence.erase(it);
        g_dirty = true;
    }
}

BOOL CALLBACK redrawOne(HWND w, LPARAM) {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(w))
        RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE | RDW_INTERNALPAINT | RDW_ALLCHILDREN);
    return TRUE;
}

bool snapshot();
void findTables();

void refreshLoop() {
    DWORD nextSearch = GetTickCount() + 20000;
    int failures = 0;
    while (g_refreshRun) {
        Sleep(250);
        if (snapshot()) failures = 0;
        else if (++failures == 8) {
            std::lock_guard lk(g_mu);
            g_tables.clear();
            g_phoenix.clear();
        }
        DWORD now = GetTickCount();
        bool none;
        {
            std::lock_guard lk(g_mu);
            none = g_tables.empty();
        }
        if ((int)(now - nextSearch) >= 0 && (none || g_phoenixMiss.exchange(false))) {
            findTables();
            nextSearch = GetTickCount() + (none ? 30000 : 120000);
        }
        if (g_dirty.exchange(false)) EnumWindows(redrawOne, 0);
    }
}

void storeSessions(const json& list) {
    if (!list.is_array()) return;
    Presence p;
    auto rank = [](Status s) { return s == Online ? 3 : s == Idle ? 2 : s == Dnd ? 1 : 0; };
    for (auto& sess : list) {
        if (!sess.is_object()) continue;
        auto ci = sess.find("client_info");
        if (ci == sess.end() || !ci->is_object()) continue;
        std::string client = ci->value("client", std::string());
        Status st = statusOf(sess.value("status", std::string()));
        for (int i = 0; i < PlatformCount; i++)
            if (client == kKeys[i] && rank(st) >= rank(p.s[i])) p.s[i] = st;
    }
    g_selfSessions = p;
}

uint64_t userIdIn(const json& o) {
    if (!o.is_object()) return 0;
    if (auto u = o.find("user"); u != o.end() && u->is_object()) return idOf(u->value("id", json()));
    return idOf(o.value("user_id", json()));
}

void walkPresences(const json& v, uint64_t owner, int depth) {
    if (depth > 10) return;
    if (v.is_array()) {
        for (auto& e : v) walkPresences(e, owner, depth + 1);
        return;
    }
    if (!v.is_object()) return;
    uint64_t id = userIdIn(v);
    if (!id) id = owner;
    if (v.contains("client_status")) {
        storePresence(id, v);
        return;
    }
    for (auto& [k, child] : v.items())
        if (child.is_structured()) walkPresences(child, k == "presence" ? id : 0, depth + 1);
}

Dispatch onEvent(const std::string& type, const json& d) {
    std::lock_guard lk(g_mu);
    if (type == "READY") {
        if (d.contains("user") && d["user"].is_object()) g_self = idOf(d["user"].value("id", json()));
        if (d.contains("sessions")) storeSessions(d["sessions"]);
    } else if (type == "SESSIONS_REPLACE") {
        storeSessions(d);
        return Dispatch::Pass;
    }
    walkPresences(d, 0, 0);
    return Dispatch::Pass;
}

uint32_t colorOf(Status s) {
    switch (s) {
    case Online: return 0x23a55aff;
    case Idle: return 0xf0b232ff;
    case Dnd: return 0xf23f43ff;
    default: return 0x80848eff;
    }
}

struct IconChild {
    uint32_t sizeKind;
    float size;
    uint32_t color;
    uint8_t zero[12];
    uint16_t icon;
    uint8_t flagA;
    uint8_t flagB;
    uint32_t pad;
};
static_assert(sizeof(IconChild) == 0x20);

using NewNodeFn = void* (*)();
using NodeFn = void* (*)(void*);
using PxFn = void* (*)(void*, float);
using AddIconFn = void* (*)(void*, IconChild*);
using AddNodeFn = void* (*)(void*, void*);
using ScaleFn = float (*)();

void* flexRow(float gap) {
    void* n = at<NewNodeFn>(0x86548b0)();
    n = at<NodeFn>(0xe3a609b)(n);
    n = at<NodeFn>(0xe3a5d27)(n);
    n = at<NodeFn>(0xe3a6572)(n);
    return at<PxFn>(0xe39eafa)(n, gap);
}

using StyleFn = uint8_t* (*)(void**);

void* indicatorRow(const Presence& p, float px, float lead = 0.f, float trail = 0.f) {
    void* row = flexRow(3.f);
    float size = px * at<ScaleFn>(0xe3a389b)();
    int n = 0;
    for (auto v : p.s) n += v != None;
    if (lead > 0.f) {
        void* spacer = flexRow(0.f);
        spacer = at<PxFn>(0xe39ec4e)(spacer, lead - 3.f);
        row = at<AddNodeFn>(0xe391299)(row, spacer);
    }
    row = at<PxFn>(0xe39ec4e)(row, size);
    float width = n * size + (n - 1) * 3.f + (lead > 0.f ? lead : 0.f) + (trail > 0.f ? trail : 0.f);
    uint32_t bits;
    memcpy(&bits, &width, 4);
    *(uint64_t*)(at<StyleFn>(0xe3a5079)(&row) + 0x1e8) = (uint64_t)bits << 32;
    for (int i = 0; i < PlatformCount; i++) {
        if (p.s[i] == None) continue;
        IconChild c{};
        c.sizeKind = 6;
        c.size = size;
        c.color = colorOf(p.s[i]);
        c.icon = kIcons[i];
        c.flagA = 0;
        c.flagB = 1;
        void* box = flexRow(0.f);
        box = at<PxFn>(0xe39ec4e)(box, size);
        box = at<AddIconFn>(0xe3913a4)(box, &c);
        row = at<AddNodeFn>(0xe391299)(row, box);
    }
    if (trail > 0.f) {
        void* spacer = flexRow(0.f);
        spacer = at<PxFn>(0xe39ec4e)(spacer, trail - 3.f);
        row = at<AddNodeFn>(0xe391299)(row, spacer);
    }
    return row;
}

void* withIndicators(void* nameNode, const Presence& p, float px) {
    if (!nameNode || !p.any()) return nameNode;
    void* outer = flexRow(3.f);
    outer = at<AddNodeFn>(0xe391299)(outer, nameNode);
    return at<AddNodeFn>(0xe391299)(outer, indicatorRow(p, px));
}

bool lookup(uint64_t user, Presence& out) {
    std::lock_guard lk(g_mu);
    if (user && user == g_self) {
        out = g_selfSessions;
        return out.any();
    }
    if (auto it = g_phoenix.find(user); it != g_phoenix.end()) {
        out = it->second;
        return true;
    }
    auto it = g_presence.find(user);
    if (it == g_presence.end()) return false;
    if (!g_tables.empty()) g_phoenixMiss = true;
    out = it->second;
    return true;
}

bool readQ(uintptr_t a, uint64_t& out) {
    if (a < 0x10000 || a > 0x7fffffffffffull) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (void*)a, &out, 8, &got) && got == 8;
}

uint64_t rowUser(uint64_t r9) {
    uint64_t p1, p2, id;
    if (!readQ(r9 + 0x138, p1) || !readQ(p1 + 0x50, p2) || !readQ(p2 + 0x58, id)) return 0;
    return id > 100000000000000000ull && id < 3000000000000000000ull ? id : 0;
}

using MemberLineFn = void* (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
MemberLineFn g_origMemberLine = nullptr;
std::atomic<int> g_logs{0};
void* memberLineDetour(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
    void* node = g_origMemberLine(a, b, c, d, e, f, g, h);
    if (!g_showList || !node) return node;
    uint64_t user = rowUser(d);
    Presence p;
    if (!user || !lookup(user, p)) return node;
    if (g_logs++ < 3) logf("PlatformIndicators: member list indicators drawn");
    return withIndicators(node, p, 16.f);
}

std::atomic<int> g_authorOffset{-1};
int g_offsetVotes[0x48] = {};

uint64_t authorOf(const uint64_t* user, Presence& out) {
    int known = g_authorOffset.load();
    if (known >= 0) {
        uint64_t id = user[known];
        if (lookup(id, out)) return id;
        return 0;
    }
    for (int i = 0; i < 0x48; i++) {
        uint64_t v = user[i];
        if (v < 100000000000000000ull || v > 3000000000000000000ull) continue;
        if (!lookup(v, out)) continue;
        if (++g_offsetVotes[i] >= 12) {
            g_authorOffset = i;
            logf("PlatformIndicators: message author id found at +0x%x", i * 8);
        }
        return v;
    }
    return 0;
}

thread_local void* t_nameNode = nullptr;
thread_local int t_level = 0;
thread_local Presence t_author;

using AuthorFn = void* (*)(uint64_t**);
AuthorFn g_origAuthor = nullptr;
void* authorDetour(uint64_t** ctx) {
    t_nameNode = nullptr;
    void* node = g_origAuthor(ctx);
    if (!g_showMessages || !node || !ctx || !*ctx) return node;
    Presence p;
    if (authorOf(*ctx, p)) {
        t_author = p;
        t_nameNode = node;
        t_level = 0;
    }
    return node;
}

AddNodeFn g_origAppend = nullptr;
std::atomic<int> g_headerLogs{0};
void* appendDetour(void* parent, void* child) {
    if (!t_nameNode || child != t_nameNode) return g_origAppend(parent, child);
    if (t_level < 1) {
        t_level++;
        t_nameNode = parent;
        return g_origAppend(parent, child);
    }
    t_nameNode = nullptr;
    void* r = g_origAppend(parent, child);
    if (g_headerLogs++ < 3) logf("PlatformIndicators: message indicators drawn");
    return g_origAppend(r, indicatorRow(t_author, 18.f, 0.f, 6.f));
}

bool readBuf(uintptr_t a, void* out, size_t n) {
    SIZE_T got = 0;
    return a > 0x10000 && a < 0x7fffffffffffull && ReadProcessMemory(GetCurrentProcess(), (void*)a, out, n, &got) && got == n;
}

constexpr size_t kStride = 0x20;
constexpr size_t kDevices = 0x18;

Status phoenixStatus(uint8_t b) {
    switch (b) {
    case 0xff: return None;
    case 0: return Online;
    case 1: return Idle;
    case 2: return Dnd;
    default: return Offline;
    }
}

bool devicesMatch(const uint8_t* b, const Presence& p) {
    for (int i = 0; i < PlatformCount; i++) {
        if ((p.s[i] == None) != (b[i] == 0xff)) return false;
        if (b[i] != 0xff && b[i] > 12) return false;
    }
    return true;
}

bool validDevices(const uint8_t* b) {
    int present = 0;
    for (int i = 0; i < PlatformCount; i++) {
        if (b[i] == 0xff) continue;
        if (b[i] > 4) return false;
        present++;
    }
    return present < PlatformCount;
}

template <class F> void eachRegion(F f) {
    std::vector<uint8_t> buf;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; a < 0x7ffffffeffffull && VirtualQuery((void*)a, &mbi, sizeof mbi);
         a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!g_refreshRun) return;
        if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE || mbi.Protect != PAGE_READWRITE || mbi.RegionSize > (512u << 20)) continue;
        buf.resize(mbi.RegionSize);
        if (!readBuf((uintptr_t)mbi.BaseAddress, buf.data(), buf.size())) continue;
        f((uintptr_t)mbi.BaseAddress, buf);
    }
}

struct Header { uint64_t ctrl, mask, growth, items; };

bool readHeader(uintptr_t holder, Header& h) {
    if (!readBuf(holder, &h, sizeof h)) return false;
    return h.mask && !(h.mask & (h.mask + 1)) && h.mask < (1u << 20) && h.items <= h.mask + 1 && h.growth <= h.mask + 1 &&
           h.ctrl > (h.mask + 1) * kStride;
}

void findTables() {
    std::unordered_map<uint64_t, Presence> known;
    {
        std::lock_guard lk(g_mu);
        for (auto& [id, p] : g_presence) {
            int n = 0;
            for (auto v : p.s) n += v != None;
            if (n && n < PlatformCount) known[id] = p;
        }
    }
    if (known.size() < 5) return;
    std::vector<uintptr_t> recs;
    eachRegion([&](uintptr_t base, std::vector<uint8_t>& buf) {
        for (size_t o = 0; o + kStride <= buf.size(); o += 8) {
            uint64_t v;
            memcpy(&v, &buf[o], 8);
            auto it = known.find(v);
            if (it != known.end() && devicesMatch(&buf[o + kDevices], it->second)) recs.push_back(base + o);
        }
    });
    std::sort(recs.begin(), recs.end());
    std::set<uintptr_t> holders;
    eachRegion([&](uintptr_t base, std::vector<uint8_t>& buf) {
        for (size_t o = 0; o + sizeof(Header) <= buf.size(); o += 8) {
            Header h;
            memcpy(&h, &buf[o], sizeof h);
            if (!h.mask || (h.mask & (h.mask + 1)) || h.mask >= (1u << 20) || h.items > h.mask + 1 || h.growth > h.mask + 1 || !h.items) continue;
            uintptr_t lo = h.ctrl - (h.mask + 1) * kStride;
            auto it = std::lower_bound(recs.begin(), recs.end(), lo);
            int hits = 0;
            for (; it != recs.end() && *it < h.ctrl; ++it)
                if ((h.ctrl - *it) % kStride == 0) hits++;
            if (hits >= 3) holders.insert(base + o);
        }
    });
    std::vector<uintptr_t> good;
    std::vector<uint8_t> ctrl, slots;
    for (auto holder : holders) {
        Header h;
        if (!readHeader(holder, h)) continue;
        size_t n = h.mask + 1;
        ctrl.resize(n);
        slots.resize(n * kStride);
        if (!readBuf(h.ctrl, ctrl.data(), n) || !readBuf(h.ctrl - n * kStride, slots.data(), n * kStride)) continue;
        int agree = 0, disagree = 0;
        for (size_t i = 0; i < n; i++) {
            if (ctrl[i] & 0x80) continue;
            const uint8_t* e = &slots[(n - 1 - i) * kStride];
            uint64_t id;
            memcpy(&id, e, 8);
            if (!validDevices(e + kDevices)) {
                disagree++;
                continue;
            }
            auto it = known.find(id);
            if (it == known.end()) continue;
            if (devicesMatch(e + kDevices, it->second)) agree++;
            else disagree++;
        }
        if (agree >= 3 && agree >= disagree * 4) good.push_back(holder);
    }
    std::lock_guard lk(g_mu);
    g_tables = good;
    logf("PlatformIndicators: found %zu Phoenix presence table(s) of %zu candidates", g_tables.size(), holders.size());
}

bool snapshot() {
    std::vector<uintptr_t> tables;
    {
        std::lock_guard lk(g_mu);
        tables = g_tables;
    }
    if (tables.empty()) return false;
    std::unordered_map<uint64_t, Presence> next;
    std::vector<uint8_t> ctrl, slots;
    bool ok = false;
    for (auto holder : tables) {
        Header h;
        if (!readHeader(holder, h)) continue;
        size_t n = h.mask + 1;
        ctrl.resize(n);
        slots.resize(n * kStride);
        if (!readBuf(h.ctrl, ctrl.data(), n) || !readBuf(h.ctrl - n * kStride, slots.data(), n * kStride)) continue;
        ok = true;
        for (size_t i = 0; i < n; i++) {
            if (ctrl[i] & 0x80) continue;
            const uint8_t* e = &slots[(n - 1 - i) * kStride];
            uint64_t id;
            memcpy(&id, e, 8);
            if (id < 100000000000000000ull || id > 3000000000000000000ull || !validDevices(e + kDevices)) continue;
            Presence p;
            for (int k = 0; k < PlatformCount; k++) p.s[k] = phoenixStatus(e[kDevices + k]);
            next[id] = p;
        }
    }
    if (!ok) return false;
    std::lock_guard lk(g_mu);
    bool changed = next.size() != g_phoenix.size();
    if (!changed)
        for (auto& [id, p] : next) {
            auto it = g_phoenix.find(id);
            if (it == g_phoenix.end() || memcmp(it->second.s, p.s, sizeof p.s) != 0) {
                changed = true;
                break;
            }
        }
    if (changed) {
        g_phoenix.swap(next);
        g_dirty = true;
    }
    return true;
}

constexpr uintptr_t kShapeAt = 0x906cda5;
constexpr uint8_t kShapeOrig[10] = {0x45, 0x31, 0xf6, 0x45, 0x84, 0xff, 0x44, 0x0f, 0x44, 0xf1};
constexpr uint8_t kShapeNew[10] = {0x41, 0x89, 0xce, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
bool g_shapePatched = false;

bool writeCode(uintptr_t at, const uint8_t* bytes, size_t n) {
    DWORD old;
    if (!VirtualProtect((void*)at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy((void*)at, bytes, n);
    VirtualProtect((void*)at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)at, n);
    return true;
}

class PlatformIndicators : public Plugin {
public:
    int handle_ = 0;

    const char* name() const override { return "PlatformIndicators"; }
    const char* description() const override { return "Adds platform indicators (Desktop, Mobile, Web...) to users"; }
    const char* authors() const override { return "kemo, TheSun, Nuckyz, Ven"; }
    bool enabledByDefault() const override { return true; }
    std::vector<Option> options() const override {
        return {
            {"list", OptionType::Boolean, "Show indicators in the member list", true},
            {"messages", OptionType::Boolean, "Show indicators inside messages", true},
            {"colorMobile", OptionType::Boolean, "Show the mobile avatar status whatever the status is, not only when online", true},
        };
    }

    void start() override {
        g_base = (uintptr_t)GetModuleHandleW(nullptr);
        g_showList = optBool("list");
        g_showMessages = optBool("messages");
        handle_ = onDispatch(onEvent);
        if (optBool("colorMobile")) {
            if (!memcmp((void*)(g_base + kShapeAt), kShapeOrig, sizeof kShapeOrig))
                g_shapePatched = writeCode(g_base + kShapeAt, kShapeNew, sizeof kShapeNew);
            else
                logf("PlatformIndicators: avatar status code changed, mobile avatar option off");
        }
        g_refreshRun = true;
        g_refresher = std::thread(refreshLoop);
        auto p = (const uint8_t*)(g_base + 0xf4e2482);
        if (p[0] == 0x55 && p[1] == 0x41 && p[2] == 0x57)
            hook((void*)p, (void*)&memberLineDetour, (void**)&g_origMemberLine, "PlatformIndicators member list");
        else
            logf("PlatformIndicators: member list code changed, list indicators off");
        auto m = (const uint8_t*)(g_base + 0x6c53c35);
        if (m[0] == 0x55 && m[1] == 0x41 && m[2] == 0x57 && m[0x26] == 0x48 && m[0x27] == 0x89 && m[0x28] == 0xcf)
            hook((void*)m, (void*)&authorDetour, (void**)&g_origAuthor, "PlatformIndicators message author");
        auto ap = (const uint8_t*)(g_base + 0x8197b8c);
        if (ap[0] == 0x48 && ap[1] == 0x83 && ap[2] == 0xec && ap[3] == 0x48)
            hook((void*)ap, (void*)&appendDetour, (void**)&g_origAppend, "PlatformIndicators message header");
        else
            logf("PlatformIndicators: message header code changed, message indicators off");
    }
    void stop() override {
        offDispatch(handle_);
        if (g_shapePatched) g_shapePatched = !writeCode(g_base + kShapeAt, kShapeOrig, sizeof kShapeOrig);
        g_refreshRun = false;
        if (g_refresher.joinable()) g_refresher.join();
        unhook((void*)(g_base + 0xf4e2482));
        unhook((void*)(g_base + 0x6c53c35));
        unhook((void*)(g_base + 0x8197b8c));
    }
};
PC_REGISTER_PLUGIN(PlatformIndicators);
}
}
