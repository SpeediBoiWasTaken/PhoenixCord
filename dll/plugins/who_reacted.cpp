#include <atomic>
#include <sstream>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core.h"

namespace pc {
namespace {
uintptr_t g_base = 0;
template <typename F>
F at(uintptr_t rva) { return (F)(g_base + rva); }

constexpr size_t kMaxAvatars = 5;
constexpr size_t kMaxReactions = 10;
constexpr uint32_t kFetchLimit = kMaxAvatars;
constexpr uint8_t kAvatarSize = 1;
constexpr int kBatch = 4;

struct alignas(16) Buf {
    uint8_t b[0x800];
};

struct SharedStr {
    uint64_t tag;
    const char* ptr;
    size_t len;
};
std::mutex g_poolMu;
std::unordered_set<std::string> g_pool;
SharedStr shared(const std::string& s) {
    std::lock_guard<std::mutex> lock(g_poolMu);
    const std::string& kept = *g_pool.insert(s).first;
    return {0x18, kept.data(), kept.size()};
}

struct RustString {
    size_t cap;
    char* ptr;
    size_t len;
};
RustString rustString(const std::string& s) {
    if (s.empty()) return {0, (char*)1, 0};
    char* p = (char*)at<void* (*)(size_t, size_t)>(0x63e4100)(s.size(), 1);
    memcpy(p, s.data(), s.size());
    return {s.size(), p, s.size()};
}

struct Reactor {
    uint64_t id;
    std::string avatar;
};

std::mutex g_mu;
std::unordered_map<std::string, std::vector<Reactor>> g_reactors;
std::map<uint64_t, std::set<std::string>> g_emojisOf;
std::deque<std::pair<uint8_t*, std::string>> g_queue;
std::unordered_set<std::string> g_queued;
std::string g_lastPillKey;
uint64_t g_selfId = 0;
std::string g_selfAvatar;
std::unordered_map<std::string, uint32_t> g_lastCount;
std::unordered_map<std::string, int> g_eventDelta;
int g_countLogs = 0;

std::string keyOf(uint64_t message, const std::string& emoji, bool burst) {
    return std::to_string(message) + ":" + emoji + (burst ? ":b" : ":n");
}

uint8_t* reactionOf(uint8_t* rc) { return rc + 0x10 + 0x50; }

std::string emojiOf(uint8_t* reaction) {
    struct {
        size_t cap;
        char* ptr;
        size_t len;
    } s{};
    at<void (*)(void*, void*)>(0xa71bd70)(&s, reaction);
    std::string r(s.ptr, s.len);
    at<void (*)(void*)>(0x7360)(&s);
    return r;
}

bool tooManyReactions(uint64_t message) {
    auto it = g_emojisOf.find(message);
    return it != g_emojisOf.end() && it->second.size() > kMaxReactions;
}

bool g_cacheDirty = false;
std::unordered_set<std::string> g_fresh;
auto g_lastSave = std::chrono::steady_clock::now();

std::wstring cachePath() { return dataDir() + L"\\who_reacted_cache.txt"; }

void loadCache() {
    std::string text;
    if (FILE* f = _wfopen(cachePath().c_str(), L"rb")) {
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        fclose(f);
    }
    std::istringstream in(text);
    std::string line;
    std::lock_guard<std::mutex> lock(g_mu);
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string key, item;
        if (!std::getline(ls, key, '\t')) continue;
        std::vector<Reactor> users;
        while (std::getline(ls, item, '\t')) {
            size_t c = item.find(':');
            if (c == std::string::npos) continue;
            users.push_back({std::strtoull(item.c_str(), nullptr, 10), item.substr(c + 1)});
        }
        if (!users.empty()) g_reactors[key] = std::move(users);
    }
}

void saveCacheLocked() {
    std::ostringstream out;
    for (auto& [key, users] : g_reactors) {
        if (users.empty()) continue;
        out << key;
        for (const Reactor& r : users) out << '\t' << r.id << ':' << r.avatar;
        out << '\n';
    }
    std::string text = out.str();
    if (FILE* f = _wfopen(cachePath().c_str(), L"wb")) {
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
    }
    g_cacheDirty = false;
}

void reconcileSelfLocked(const std::string& key, uint32_t count) {
    int delta = 0;
    bool known = false;
    if (auto lc = g_lastCount.find(key); lc != g_lastCount.end()) {
        known = true;
        delta = (int)count - (int)lc->second;
        if (auto ed = g_eventDelta.find(key); ed != g_eventDelta.end()) delta -= ed->second;
    }
    g_eventDelta.erase(key);
    if (g_lastCount.size() > 20000) g_lastCount.clear();
    g_lastCount[key] = count;
    if (g_countLogs < 3) {
        g_countLogs++;
        auto it = g_reactors.find(key);
        logf("WhoReacted: pill count %u, %zu cached", count, it == g_reactors.end() ? (size_t)0 : it->second.size());
    }
    if (!known || !delta || !g_selfId) return;
    auto& users = g_reactors[key];
    bool full = users.size() >= kMaxAvatars;
    bool have = false;
    for (const Reactor& u : users) have |= u.id == g_selfId;
    if (delta > 0 && !have && !full) users.push_back({g_selfId, g_selfAvatar});
    if (delta < 0 && have) {
        for (auto u = users.begin(); u != users.end();)
            u = u->id == g_selfId ? users.erase(u) : u + 1;
        if (full) g_fresh.erase(key), g_queued.erase(key);
    }
    if (users.empty()) g_reactors.erase(key);
    g_cacheDirty = true;
}

using RcNewFn = uint8_t* (*)(void* closure);
RcNewFn g_origRcNew = nullptr;
uint8_t* rcNewDetour(void* closure) {
    uint8_t* rc = g_origRcNew(closure);
    uint8_t* r = reactionOf(rc);
    std::lock_guard<std::mutex> lock(g_mu);
    g_lastPillKey.clear();
    if (*(uint64_t*)r == 2) return rc;
    uint64_t message = *(uint64_t*)(r + 0xd0);
    std::string emoji = emojiOf(r);
    std::string key = keyOf(message, emoji, r[0xe0] != 0);
    g_lastPillKey = key;
    reconcileSelfLocked(key, *(uint32_t*)(r + 0xf8));
    auto& emojis = g_emojisOf[message];
    emojis.insert(emoji);
    if (g_emojisOf.size() > 5000) g_emojisOf.clear();
    if (*(uint32_t*)(r + 0xf8) != 0 && !g_fresh.count(key) && g_queued.insert(key).second) {
        ++*(uint64_t*)rc;
        if (g_reactors.count(key)) g_queue.emplace_front(rc, key);
        else g_queue.emplace_back(rc, key);
    }
    return rc;
}

std::string jstr(const json& o, const char* k) {
    auto it = o.find(k);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string();
}

uint64_t jid(const json& o, const char* k) { return std::strtoull(jstr(o, k).c_str(), nullptr, 10); }

std::string knownAvatarLocked(uint64_t user) {
    for (auto& [key, users] : g_reactors)
        for (const Reactor& r : users)
            if (r.id == user && !r.avatar.empty()) return r.avatar;
    return {};
}

void eraseMessageLocked(uint64_t message, const std::string& emoji) {
    std::string prefix = std::to_string(message) + ":";
    for (auto it = g_reactors.begin(); it != g_reactors.end();) {
        bool match = it->first.rfind(prefix, 0) == 0 &&
                     (emoji.empty() || it->first == keyOf(message, emoji, false) || it->first == keyOf(message, emoji, true));
        if (match) {
            g_fresh.erase(it->first);
            it = g_reactors.erase(it);
        } else {
            ++it;
        }
    }
}

Dispatch onReaction(const std::string& type, const json& d) {
    if (!d.is_object()) return Dispatch::Pass;
    if (type == "READY") {
        if (auto u = d.find("user"); u != d.end() && u->is_object()) {
            std::lock_guard<std::mutex> lock(g_mu);
            g_selfId = jid(*u, "id");
            g_selfAvatar = jstr(*u, "avatar");
        }
        return Dispatch::Pass;
    }
    uint64_t message = jid(d, "message_id");
    if (!message) return Dispatch::Pass;
    std::string emoji;
    if (auto e = d.find("emoji"); e != d.end() && e->is_object()) {
        std::string id = jstr(*e, "id");
        emoji = id.empty() ? jstr(*e, "name") : jstr(*e, "name") + ":" + id;
    }
    bool burst = d.value("burst", false);
    std::lock_guard<std::mutex> lock(g_mu);
    g_cacheDirty = true;
    if (type == "MESSAGE_REACTION_REMOVE_ALL") {
        std::string prefix = std::to_string(message) + ":";
        for (auto it = g_lastCount.begin(); it != g_lastCount.end();)
            it = it->first.rfind(prefix, 0) == 0 ? g_lastCount.erase(it) : std::next(it);
        eraseMessageLocked(message, {});
        g_emojisOf.erase(message);
        return Dispatch::Pass;
    }
    if (emoji.empty()) return Dispatch::Pass;
    if (type == "MESSAGE_REACTION_REMOVE_EMOJI") {
        g_lastCount.erase(keyOf(message, emoji, false));
        g_lastCount.erase(keyOf(message, emoji, true));
        eraseMessageLocked(message, emoji);
        if (auto it = g_emojisOf.find(message); it != g_emojisOf.end()) it->second.erase(emoji);
        return Dispatch::Pass;
    }
    uint64_t user = jid(d, "user_id");
    if (!user || user == g_selfId) return Dispatch::Pass;
    std::string key = keyOf(message, emoji, burst);
    g_eventDelta[key] += type == "MESSAGE_REACTION_ADD" ? 1 : type == "MESSAGE_REACTION_REMOVE" ? -1 : 0;
    if (g_eventDelta.size() > 20000) g_eventDelta.clear();
    if (type == "MESSAGE_REACTION_ADD") {
        std::string avatar;
        if (auto m = d.find("member"); m != d.end() && m->is_object())
            if (auto u = m->find("user"); u != m->end() && u->is_object()) avatar = jstr(*u, "avatar");
        if (avatar.empty()) avatar = knownAvatarLocked(user);
        auto& users = g_reactors[key];
        bool have = false;
        for (const Reactor& r : users) have |= r.id == user;
        if (!have && users.size() < kMaxAvatars) users.push_back({user, avatar});
        if (avatar.empty()) g_fresh.erase(key), g_queued.erase(key);
    } else if (type == "MESSAGE_REACTION_REMOVE") {
        auto it = g_reactors.find(key);
        if (it == g_reactors.end()) return Dispatch::Pass;
        auto& users = it->second;
        bool full = users.size() >= kMaxAvatars;
        size_t before = users.size();
        for (auto u = users.begin(); u != users.end();)
            u = u->id == user ? users.erase(u) : u + 1;
        if (users.size() != before && full) g_fresh.erase(key), g_queued.erase(key);
        if (users.empty()) {
            g_reactors.erase(it);
            g_fresh.erase(key), g_queued.erase(key);
        }
    }
    return Dispatch::Pass;
}

using DropRcFn = void (*)(uint8_t** rc);
using PrefetchFn = void (*)(void* view, void* reaction, void* cx);
using TipRenderFn = void* (*)(void* out, uint8_t* view, void* window, void* cx);
TipRenderFn g_origTipRender = nullptr;
void* tipRenderDetour(void* out, uint8_t* view, void* window, void* cx) {
    uint8_t* batch[kBatch];
    int n = 0;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        auto now = std::chrono::steady_clock::now();
        if (g_cacheDirty && now - g_lastSave > std::chrono::seconds(5)) {
            g_lastSave = now;
            saveCacheLocked();
        }
        while (!g_queue.empty() && n < kBatch) {
            auto [held, key] = g_queue.back();
            g_queue.pop_back();
            uint64_t message = *(uint64_t*)(reactionOf(held) + 0xd0);
            if (tooManyReactions(message) || g_fresh.count(key)) {
                g_queued.erase(key);
                at<DropRcFn>(0x34039da)(&held);
                continue;
            }
            batch[n++] = held;
        }
    }
    for (int i = 0; i < n; i++) {
        at<PrefetchFn>(0x6e2b525)(view, reactionOf(batch[i]), cx);
        at<DropRcFn>(0x34039da)(&batch[i]);
    }
    return g_origTipRender(out, view, window, cx);
}

using ApiFn = void* (*)(void* api, uint64_t channel, uint64_t message, const char* emoji, size_t emojiLen,
                        uint64_t burst, uint64_t limit, uint64_t after);
ApiFn g_origApi = nullptr;
void* apiDetour(void* api, uint64_t channel, uint64_t message, const char* emoji, size_t emojiLen, uint64_t burst,
                uint64_t limit, uint64_t after) {
    if ((uint32_t)limit < kFetchLimit) limit = (limit & ~0xffffffffull) | kFetchLimit;
    return g_origApi(api, channel, message, emoji, emojiLen, burst, limit, after);
}

thread_local uint8_t* t_pollState = nullptr;
using PollFn = void* (*)(void* a, uint8_t* state, void* c);
PollFn g_origPoll = nullptr;
void* pollDetour(void* a, uint8_t* state, void* c) {
    uint8_t* saved = t_pollState;
    t_pollState = state;
    void* r = g_origPoll(a, state, c);
    t_pollState = saved;
    return r;
}

bool isHash(const char* p, size_t n) {
    if (IsBadReadPtr(p, n)) return false;
    for (size_t i = 0; i < n; i++) {
        char ch = p[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || ch == '_')) return false;
    }
    return true;
}

using UsersFn = void* (*)(void* out, uint8_t* begin, uint8_t* end);
UsersFn g_origUsers = nullptr;
int g_userLogs = 0;
void* usersDetour(void* out, uint8_t* begin, uint8_t* end) {
    uintptr_t ret = (uintptr_t)__builtin_return_address(0) - g_base;
    if (ret == 0x68c433f && t_pollState) {
        uint8_t* s = t_pollState;
        uint64_t message = *(uint64_t*)(s + 0x70);
        const char* e = *(const char**)(s + 0xc8);
        size_t elen = *(size_t*)(s + 0xd0);
        std::string key = keyOf(message, std::string(e, elen), s[0xb8] != 0);
        std::vector<Reactor> users;
        for (uint8_t* u = begin; u < end && users.size() < kMaxAvatars; u += 0x90) {
            Reactor r{*(uint64_t*)(u + 0x28), {}};
            const char* hp = *(const char**)(u + 0x40);
            size_t hn = *(size_t*)(u + 0x48);
            if (hp && hn && hn < 64) {
                if (isHash(hp, hn)) r.avatar.assign(hp, hn);
                else if (isHash(hp + 0x10, hn)) r.avatar.assign(hp + 0x10, hn);
            }
            users.push_back(r);
        }
        if (g_userLogs < 5) {
            g_userLogs++;
            logf("WhoReacted: fetched %zu reactor(s) for a reaction", users.size());
        }
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_reactors.size() > 5000) g_reactors.clear();
        g_reactors[key] = std::move(users);
        g_fresh.insert(key);
        g_queued.erase(key);
        g_cacheDirty = true;
    }
    return g_origUsers(out, begin, end);
}

using DivFn = void (*)(void* out, const void* location);
using MapFn = void (*)(void* out, void* in);
using ChildFn = void (*)(void* out, void* in, void* child);
using LengthFn = double (*)(uint8_t);
using ToElementRetFn = void* (*)(void* out, void* in);
using AvatarRenderFn = void* (*)(void* avatar, void* theme);

constexpr float kPadPx = 6.0f;

uint8_t* styleOf(Buf& div) { return *(uint8_t**)(*(uint8_t**)(div.b + 8) + 0x410); }
void setGapPx(uint8_t* style, float px) {
    uint32_t bits;
    memcpy(&bits, &px, 4);
    uint64_t len = (uint64_t)bits << 32;
    *(uint64_t*)(style + 0x1b8) = len;
    *(uint64_t*)(style + 0x1c0) = len;
}
float unitPx() {
    double raw = at<LengthFn>(0xd90866c)(1);
    float f;
    memcpy(&f, &raw, 4);
    return f;
}

std::string avatarUrl(const Reactor& r) {
    if (r.avatar.empty())
        return "https://cdn.discordapp.com/embed/avatars/" + std::to_string((r.id >> 22) % 6) + ".png";
    return "https://cdn.discordapp.com/avatars/" + std::to_string(r.id) + "/" + r.avatar + ".png?size=32";
}

struct PillCtx {
    std::string key;
    uint64_t message;
    void* window;
    void* cx;
    bool added = false;
};
PillCtx* t_pill = nullptr;

void* themeOf(void* cx) {
    uint8_t* t = (uint8_t*)at<void* (*)(void*)>(0x9570d30)(cx);
    if (!t) return nullptr;
    uint64_t tag = *(uint64_t*)(t + 0x10);
    uint8_t* ptr = *(uint8_t**)(t + 0x18);
    if (tag == 0) return ptr;
    return (uint32_t)tag == 1 ? ptr + 0x70 : ptr + 0x10;
}

bool buildAvatars(void* out, PillCtx& p) {
    std::vector<Reactor> users;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (tooManyReactions(p.message)) return false;
        auto it = g_reactors.find(p.key);
        if (it == g_reactors.end() || it->second.empty()) return false;
        users = it->second;
    }
    void* theme = p.cx ? themeOf(p.cx) : nullptr;
    if (!theme || !p.window) return false;
    static Buf a, b, avatarBase, avatar, inner, el;
    const void* loc = (void*)(g_base + 0x11646ee8);
    at<DivFn>(0x9df0510)(&a, loc);
    at<MapFn>(0x9e16740)(&b, &a);
    uint8_t* style = styleOf(b);
    style[0x279] = 4;
    setGapPx(style, -unitPx());
    Buf* cur = &b;
    Buf* next = &a;
    for (const Reactor& r : users) {
        RustString id = rustString("pc-who-reacted-" + p.key + "-" + std::to_string(r.id));
        RustString name = rustString("");
        RustString url = rustString(avatarUrl(r));
        at<void* (*)(void*, void*, void*)>(0x74c96e5)(&avatarBase, &id, &name);
        at<void* (*)(void*, void*, void*)>(0xd57e54c)(&avatar, &avatarBase, &url);
        avatar.b[0x90] = kAvatarSize;
        void* rendered = at<AvatarRenderFn>(0x8d19c30)(&avatar, theme);
        at<void (*)(void*, void*)>(0x8860fb0)(&inner, rendered);
        uint64_t eid[6] = {1, std::hash<std::string>()(p.key) ^ (r.id * 0x9e3779b97f4a7c15ull)};
        at<void* (*)(void*, void*, void*, uint64_t, uint64_t, void*, void*)>(0x9131340)(&el, &inner, eid, 0, 0,
                                                                                       p.window, p.cx);
        at<ChildFn>(0x9a432b0)(next, cur, &el);
        std::swap(cur, next);
    }
    static Buf wrapA, wrapB, spacer, spacerEl, avatarsEl;
    at<ToElementRetFn>(0x9cd5020)(&avatarsEl, cur);
    at<DivFn>(0x9df0510)(&wrapA, loc);
    at<MapFn>(0x9e16740)(&wrapB, &wrapA);
    uint8_t* ws = styleOf(wrapB);
    ws[0x279] = 4;
    setGapPx(ws, kPadPx);
    at<DivFn>(0x9df0510)(&spacer, loc);
    at<ToElementRetFn>(0x9cd5020)(&spacerEl, &spacer);
    at<ChildFn>(0x9a432b0)(&wrapA, &wrapB, &spacerEl);
    at<ChildFn>(0x9a432b0)(&wrapB, &wrapA, &avatarsEl);
    at<ToElementRetFn>(0x9cd5020)(out, &wrapB);
    return true;
}

struct Wrapped {
    std::string* key;
    uint64_t* rc;
    void** vtable;
};

void dropPhoenixRc(uint64_t* rc, void** vt) {
    if (--rc[0] != 0) return;
    size_t size = (size_t)vt[1], align = (size_t)vt[2];
    if (align < 8) align = 8;
    size_t offset = (16 + align - 1) & ~(align - 1);
    ((void (*)(void*))vt[0])((uint8_t*)rc + offset);
    if (--rc[1] != 0) return;
    size_t total = (offset + size + align - 1) & ~(align - 1);
    at<void (*)(void*, size_t, size_t)>(0x63e4150)(rc, total, align);
}

std::unordered_map<uint64_t, std::string> g_entityKey;
bool g_inPill = false;

void* buildWrapped(void* out, Wrapped* w, void* window, void* cx) {
    size_t align = (size_t)w->vtable[2] < 8 ? 8 : (size_t)w->vtable[2];
    void* data = (uint8_t*)w->rc + ((16 + align - 1) & ~(align - 1));
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_entityKey.size() > 20000) g_entityKey.clear();
        g_entityKey[*(uint64_t*)data] = *w->key;
    }
    bool savedIn = g_inPill;
    g_inPill = true;
    PillCtx ctx{*w->key, std::stoull(w->key->substr(0, w->key->find(':'))), window, cx};
    PillCtx* savedPill = t_pill;
    t_pill = &ctx;
    ((void* (*)(void*, void*, void*, void*))w->vtable[4])(out, data, window, cx);
    t_pill = savedPill;
    g_inPill = savedIn;
    return out;
}
void dropWrapped(Wrapped* w) {
    dropPhoenixRc(w->rc, w->vtable);
    delete w->key;
}

const void* g_vtable[] = {(void*)&dropWrapped, (void*)sizeof(Wrapped), (void*)8,
                          (void*)&buildWrapped, (void*)&buildWrapped, (void*)&buildWrapped};

struct BarEntry {
    uint64_t index;
    uint64_t* rc;
    void** vtable;
};
using PushFn = void (*)(void* children, BarEntry* entry);
PushFn g_origPush = nullptr;
void pushDetour(void* children, BarEntry* entry) {
    std::string key;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        key.swap(g_lastPillKey);
    }
    if (key.empty()) return g_origPush(children, entry);
    uint64_t* rc = (uint64_t*)at<void* (*)(size_t, size_t)>(0x64345c)(8, 16 + sizeof(Wrapped));
    rc[0] = 1;
    rc[1] = 1;
    *(Wrapped*)(rc + 2) = Wrapped{new std::string(key), entry->rc, entry->vtable};
    BarEntry mine{entry->index, rc, (void**)g_vtable};
    g_origPush(children, &mine);
}

using PillContentFn = void* (*)(void* out, uint8_t* data);
PillContentFn g_origPillContent = nullptr;
void* pillContentDetour(void* out, uint8_t* data) {
    if (g_inPill) {
        uint8_t* state = *(uint8_t**)(data + 0x20);
        if (state) *(uint64_t*)(state + 0x10) = 0;
    }
    return g_origPillContent(out, data);
}

using ViewRenderFn = void* (*)(void* out, uint64_t* entity, void* window, void* cx);
ViewRenderFn g_origViewRender = nullptr;
void* viewRenderDetour(void* out, uint64_t* entity, void* window, void* cx) {
    std::string key;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        auto it = g_entityKey.find(*entity);
        if (it != g_entityKey.end()) key = it->second;
    }
    if (key.empty()) return g_origViewRender(out, entity, window, cx);
    PillCtx ctx{key, std::stoull(key.substr(0, key.find(':'))), window, cx};
    PillCtx* saved = t_pill;
    t_pill = &ctx;
    void* r = g_origViewRender(out, entity, window, cx);
    t_pill = saved;
    return r;
}

ToElementRetFn g_origBoxToElement = nullptr;
void* boxToElementDetour(void* out, void* box) {
    PillCtx* p = t_pill;
    if (!p || p->added || (uintptr_t)__builtin_return_address(0) != g_base + 0x8eb5cb9 ||
        *(uint64_t*)(styleOf(*(Buf*)box) + 0x110) != 0x3f80000000000000ull)
        return g_origBoxToElement(out, box);
    p->added = true;
    t_pill = nullptr;
    static Buf group, with;
    void* res;
    if (buildAvatars(&group, *p)) {
        styleOf(*(Buf*)box)[0x279] = 4;
        at<ChildFn>(0x9a432b0)(&with, box, &group);
        res = g_origBoxToElement(out, &with);
    } else {
        res = g_origBoxToElement(out, box);
    }
    t_pill = p;
    return res;
}

struct HookDef {
    uintptr_t rva;
    void* detour;
    void** orig;
    const char* name;
};

class WhoReacted : public Plugin {
public:
    int handle_ = 0;

    const char* name() const override { return "WhoReacted"; }
    const char* description() const override { return "Renders the avatars of users who reacted to a message"; }
    const char* authors() const override { return "Ven, KannaDev, newwares, paige"; }

    void start() override {
        g_base = (uintptr_t)GetModuleHandleW(nullptr);
        loadCache();
        for (const HookDef& h : hooks()) hook((void*)(g_base + h.rva), h.detour, h.orig, h.name);
        handle_ = onDispatch(onReaction);
    }
    void stop() override {
        offDispatch(handle_);
        for (const HookDef& h : hooks()) unhook((void*)(g_base + h.rva));
    }

private:
    static std::vector<HookDef> hooks() {
        return {
            {0x34aa933, (void*)&rcNewDetour, (void**)&g_origRcNew, "WhoReacted pill closure"},
            {0x6e2ad95, (void*)&tipRenderDetour, (void**)&g_origTipRender, "WhoReacted tip render"},
            {0xa46ed53, (void*)&apiDetour, (void**)&g_origApi, "WhoReacted reactors api"},
            {0x68c3990, (void*)&pollDetour, (void**)&g_origPoll, "WhoReacted fetch poll"},
            {0x1eab9ff, (void*)&usersDetour, (void**)&g_origUsers, "WhoReacted users"},
            {0x34c3b91, (void*)&pushDetour, (void**)&g_origPush, "WhoReacted bar push"},
            {0x35594af, (void*)&viewRenderDetour, (void**)&g_origViewRender, "WhoReacted pill view"},
            {0x34ab4c2, (void*)&pillContentDetour, (void**)&g_origPillContent, "WhoReacted pill content"},
            {0x9cd4a40, (void*)&boxToElementDetour, (void**)&g_origBoxToElement, "WhoReacted pill box"},
        };
    }
};
PC_REGISTER_PLUGIN(WhoReacted);
}
}
