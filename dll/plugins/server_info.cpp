#include <algorithm>
#include <atomic>
#include <cctype>
#include <cwctype>
#include <ctime>
#include <objbase.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <deque>
#include <memory>
#include <filesystem>
#include <sqlite3.h>
#include <thread>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "core.h"

namespace pc {
namespace {
uintptr_t g_base = 0;
template <typename F>
F at(uintptr_t rva) { return (F)(g_base + rva); }

struct GuildInfo {
    std::string name, description, vanity, locale, joinedAt, icon, banner;
    uint64_t owner = 0;
    int verification = -1, boosts = 0, tier = 0, channels = 0, roles = 0;
    std::set<uint64_t> members;
};

std::mutex g_mu;
std::unordered_map<uint64_t, GuildInfo> g_guilds;
std::unordered_map<uint64_t, int> g_relations;
std::atomic<uint64_t> g_openGuild{0};
std::atomic<uint64_t> g_dirty{0};
std::set<uint64_t> g_ignored;
std::unordered_map<uint64_t, std::string> g_names, g_avatars;
uint64_t g_self = 0;

uint64_t idOf(const json& v) {
    if (v.is_string()) return strtoull(v.get<std::string>().c_str(), nullptr, 10);
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    return 0;
}

std::string strOf(const json& o, const char* k) {
    auto it = o.find(k);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string();
}

int intOf(const json& o, const char* k, int def) {
    auto it = o.find(k);
    return it != o.end() && it->is_number_integer() ? it->get<int>() : def;
}

void readGuild(const json& g) {
    if (!g.is_object()) return;
    uint64_t id = idOf(g.value("id", json()));
    if (!id) return;
    auto& info = g_guilds[id];
    const json& p = g.contains("properties") && g["properties"].is_object() ? g["properties"] : g;
    if (p.contains("name")) info.name = strOf(p, "name");
    if (p.contains("description")) info.description = strOf(p, "description");
    if (p.contains("vanity_url_code")) info.vanity = strOf(p, "vanity_url_code");
    if (p.contains("preferred_locale")) info.locale = strOf(p, "preferred_locale");
    if (p.contains("icon")) info.icon = strOf(p, "icon");
    if (p.contains("banner")) info.banner = strOf(p, "banner");
    if (p.contains("owner_id")) info.owner = idOf(p["owner_id"]);
    info.verification = intOf(p, "verification_level", info.verification);
    info.tier = intOf(p, "premium_tier", info.tier);
    info.boosts = intOf(g, "premium_subscription_count", intOf(p, "premium_subscription_count", info.boosts));
    if (g.contains("joined_at")) info.joinedAt = strOf(g, "joined_at");
    if (auto c = g.find("channels"); c != g.end() && c->is_array()) info.channels = (int)c->size();
    if (auto r = g.find("roles"); r != g.end() && r->is_array()) info.roles = (int)r->size();
}

void readUser(const json& u) {
    if (!u.is_object()) return;
    uint64_t id = idOf(u.value("id", json()));
    if (!id) return;
    std::string name = strOf(u, "global_name");
    if (name.empty()) name = strOf(u, "username");
    if (!name.empty()) g_names[id] = name;
    if (auto a = u.find("avatar"); a != u.end() && a->is_string()) g_avatars[id] = a->get<std::string>();
}

void readRelation(const json& r) {
    if (!r.is_object()) return;
    uint64_t id = idOf(r.value("id", json()));
    if (!id) id = idOf(r.value("user_id", json()));
    if (!id) return;
    g_relations[id] = intOf(r, "type", 0);
    if (auto u = r.find("user"); u != r.end()) readUser(*u);
    if (r.value("user_ignored", false)) g_ignored.insert(id);
    else g_ignored.erase(id);
}

void addMember(uint64_t guild, const json& m) {
    if (!guild || !m.is_object()) return;
    uint64_t id = 0;
    if (auto u = m.find("user"); u != m.end() && u->is_object()) {
        id = idOf(u->value("id", json()));
        readUser(*u);
    }
    if (!id) id = idOf(m.value("user_id", json()));
    if (id) g_guilds[guild].members.insert(id);
}

Dispatch onEvent(const std::string& type, const json& d) {
    std::lock_guard lk(g_mu);
    if (type == "READY") {
        if (d.contains("user") && d["user"].is_object()) g_self = idOf(d["user"].value("id", json()));
        if (auto g = d.find("guilds"); g != d.end() && g->is_array()) {
            for (auto& x : *g) readGuild(x);
        }
        if (auto u = d.find("users"); u != d.end() && u->is_array())
            for (auto& x : *u) readUser(x);
        if (auto r = d.find("relationships"); r != d.end() && r->is_array())
            for (auto& x : *r) readRelation(x);
        size_t ng = 0, owners = 0, chans = 0, roles = 0;
        std::string keys, pkeys;
        if (auto g = d.find("guilds"); g != d.end() && g->is_array()) {
            ng = g->size();
            for (auto& x : *g) {
                if (!x.is_object()) continue;
                const json& p = x.contains("properties") && x["properties"].is_object() ? x["properties"] : x;
                owners += p.contains("owner_id");
                chans += x.contains("channels") && x["channels"].is_array() && !x["channels"].empty();
                roles += x.contains("roles") && x["roles"].is_array() && !x["roles"].empty();
                if (keys.empty()) {
                    for (auto& [k, v] : x.items()) keys += k + ",";
                    if (&p != &x)
                        for (auto& [k, v] : p.items()) pkeys += k + ",";
                }
            }
        }
        std::string top;
        for (auto& [k, v] : d.items()) top += k + ",";
        logf("ServerInfo: READY guilds %zu owners %zu channels %zu roles %zu relationships %zu", ng, owners, chans, roles, g_relations.size());
        logf("ServerInfo: READY keys %s", top.c_str());
        logf("ServerInfo: guild keys %s | properties %s", keys.c_str(), pkeys.c_str());
    } else if (type == "GUILD_CREATE" || type == "GUILD_UPDATE") {
        readGuild(d);
        static int n = 0;
        if (type == "GUILD_CREATE" && n++ < 3) {
            std::string keys;
            for (auto& [k, v] : d.items()) keys += k + ",";
            logf("ServerInfo: GUILD_CREATE keys %s", keys.c_str());
        }
    } else if (type == "GUILD_DELETE") {
        if (!d.value("unavailable", false)) g_guilds.erase(idOf(d.value("id", json())));
    } else if (type == "CHANNEL_CREATE" || type == "CHANNEL_DELETE") {
        uint64_t g = idOf(d.value("guild_id", json()));
        if (g && g_guilds.count(g)) g_guilds[g].channels += type == "CHANNEL_CREATE" ? 1 : -1;
    } else if (type == "GUILD_ROLE_CREATE" || type == "GUILD_ROLE_DELETE") {
        uint64_t g = idOf(d.value("guild_id", json()));
        if (g && g_guilds.count(g)) g_guilds[g].roles += type == "GUILD_ROLE_CREATE" ? 1 : -1;
    } else if (type == "RELATIONSHIP_ADD" || type == "RELATIONSHIP_UPDATE") {
        readRelation(d);
    } else if (type == "RELATIONSHIP_REMOVE") {
        uint64_t id = idOf(d.value("id", json()));
        g_relations.erase(id);
        g_ignored.erase(id);
    } else if (type == "GUILD_MEMBERS_CHUNK") {
        uint64_t g = idOf(d.value("guild_id", json()));
        if (auto m = d.find("members"); m != d.end() && m->is_array())
            for (auto& x : *m) addMember(g, x);
        if (g && g == g_openGuild) g_dirty = GetTickCount64();
    } else if (type == "GUILD_MEMBER_ADD") {
        addMember(idOf(d.value("guild_id", json())), d);
    } else if (type == "GUILD_MEMBER_REMOVE") {
        uint64_t g = idOf(d.value("guild_id", json()));
        if (auto u = d.find("user"); u != d.end() && u->is_object() && g_guilds.count(g))
            g_guilds[g].members.erase(idOf(u->value("id", json())));
    } else if (type == "GUILD_MEMBER_LIST_UPDATE") {
        uint64_t g = idOf(d.value("guild_id", json()));
        auto ops = d.find("ops");
        if (!g || ops == d.end() || !ops->is_array()) return Dispatch::Pass;
        auto take = [&](const json& item) {
            if (item.is_object())
                if (auto m = item.find("member"); m != item.end()) addMember(g, *m);
        };
        for (auto& op : *ops) {
            if (!op.is_object()) continue;
            if (auto it = op.find("items"); it != op.end() && it->is_array())
                for (auto& item : *it) take(item);
            if (auto it = op.find("item"); it != op.end()) take(*it);
        }
    }
    return Dispatch::Pass;
}

constexpr uintptr_t kPush = 0x73fc2d0;
constexpr uintptr_t kPrivacyPushRet = 0x740447c;
constexpr uintptr_t kMakeItem = 0x828488b;
constexpr uintptr_t kLabel = 0x95b21b0;
constexpr uintptr_t kClick = 0x740290e;
constexpr size_t kItemSize = 0x488;
constexpr char kItemId[] = "pc-server-info";
constexpr char kLabelKey[] = "PHOENIXCORD_SERVER_INFO";
constexpr char kLabelText[] = "Server Info";

struct Fallback {
    const char* ptr;
    size_t len, one, zero;
};


using PushFn = void (*)(void*, void*);
using MakeItemFn = void* (*)(void*, const char*, size_t, void*);
using LabelFn = void (*)(void*, const char*, size_t, uint64_t, const void*);
using ClickFn = uint64_t (*)(void*, void*, void*, void*, const char*, size_t, void*, uint64_t);

PushFn g_origPush = nullptr;
ClickFn g_origClick = nullptr;

void pushDetour(void* vec, void* item) {
    g_origPush(vec, item);
    if ((uintptr_t)__builtin_return_address(0) != g_base + kPrivacyPushRet) return;
    static const Fallback fb{kLabelText, sizeof(kLabelText) - 1, 1, 0};
    alignas(16) uint8_t label[0x40] = {};
    at<LabelFn>(kLabel)(label, kLabelKey, sizeof(kLabelKey) - 1, 0x5043534e46494e46ull, &fb);
    alignas(16) uint8_t ours[kItemSize + 0x40] = {};
    at<MakeItemFn>(kMakeItem)(ours, kItemId, sizeof(kItemId) - 1, label);
    g_origPush(vec, ours);
}

bool readable(uintptr_t a, void* out, size_t n) {
    SIZE_T got = 0;
    return a > 0x10000 && a < 0x7fffffffffffull && ReadProcessMemory(GetCurrentProcess(), (void*)a, out, n, &got) && got == n;
}

bool snow(uint64_t v) { return v > 100000000000000000ull && v < 3000000000000000000ull; }

template <class F> void eachRegion(F f) {
    std::vector<uint8_t> buf;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; a < 0x7ffffffeffffull && VirtualQuery((void*)a, &mbi, sizeof mbi); a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE || mbi.Protect != PAGE_READWRITE || mbi.RegionSize > (512u << 20)) continue;
        buf.resize(mbi.RegionSize);
        if (!readable((uintptr_t)mbi.BaseAddress, buf.data(), buf.size())) continue;
        f((uintptr_t)mbi.BaseAddress, buf);
    }
}

constexpr int kOwnerAt = -512, kBoostAt = 404, kLocaleAt = 344, kVanityAt = 368, kVerificationAt = 519;

std::unordered_map<uint64_t, uintptr_t> g_records;
std::atomic<bool> g_scanning{false};

constexpr int kIdCopyAt = 432;

bool recordValid(uint64_t guild, uintptr_t at, int) {
    uint64_t id = 0, copy = 0, owner = 0;
    return readable(at, &id, 8) && id == guild && readable(at + kIdCopyAt, &copy, 8) && copy == guild &&
           readable(at + kOwnerAt, &owner, 8) && snow(owner);
}

std::unordered_map<uint64_t, uintptr_t> findRecords(const std::set<uint64_t>& want) {
    std::unordered_map<uint64_t, uintptr_t> found;
    eachRegion([&](uintptr_t base, std::vector<uint8_t>& buf) {
        for (size_t o = 0x200; o + 0x200 <= buf.size(); o += 8) {
            uint64_t v, copy, owner;
            memcpy(&v, &buf[o], 8);
            if (!want.count(v) || found.count(v)) continue;
            memcpy(&copy, &buf[o + kIdCopyAt], 8);
            memcpy(&owner, &buf[o + kOwnerAt], 8);
            if (copy == v && snow(owner)) found[v] = base + o;
        }
    });
    return found;
}

void scanRecords() {
    if (g_scanning.exchange(true)) return;
    std::set<uint64_t> want;
    {
        std::lock_guard lk(g_mu);
        for (auto& [id, g] : g_guilds) want.insert(id);
    }
    auto found = findRecords(want);
    {
        std::lock_guard lk(g_mu);
        g_records = std::move(found);
        logf("ServerInfo: found %zu of %zu server records", g_records.size(), want.size());
    }
    g_scanning = false;
}


bool nameText(const char* t, size_t n) {
    if (n == 0 || n > 64) return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)t[i] < 0x20 || t[i] == 0x7f) return false;
    return true;
}

bool hexHash(const char* t, size_t n) {
    size_t i = 0;
    if (n == 34 && t[0] == 'a' && t[1] == '_') i = 2;
    else if (n != 32) return false;
    for (; i < n; i++)
        if (!isxdigit((unsigned char)t[i]) || isupper((unsigned char)t[i])) return false;
    return true;
}

bool textAt(uint64_t ptr, uint64_t len, bool arc, std::string& out) {
    if (len == 0 || len > 64) return false;
    char tmp[64];
    if (!readable(ptr + (arc ? 16 : 0), tmp, len)) return false;
    out.assign(tmp, len);
    return true;
}

void findUser(uint64_t id, std::string& name, std::string& avatar) {
    std::map<std::string, int> names, avatars;
    eachRegion([&](uintptr_t, std::vector<uint8_t>& buf) {
        for (size_t o = 0x100; o + 0x200 <= buf.size(); o += 8) {
            uint64_t v;
            memcpy(&v, &buf[o], 8);
            if (v != id) continue;
            uint64_t p, n;
            memcpy(&p, &buf[o + 8], 8);
            memcpy(&n, &buf[o + 16], 8);
            std::string t;
            bool found = false;
            for (bool arc : {false, true})
                if (!found && textAt(p, n, arc, t) && nameText(t.data(), t.size()) && !hexHash(t.data(), t.size())) {
                    names[t]++;
                    found = true;
                }
            if (!found) continue;
            for (int d = -0x100; d <= 0x1e0; d += 8) {
                uint64_t a, b;
                memcpy(&a, &buf[o + d], 8);
                memcpy(&b, &buf[o + d + 8], 8);
                if (b != 32 && b != 34) continue;
                for (bool arc : {false, true})
                    if (textAt(a, b, arc, t) && hexHash(t.data(), t.size())) avatars[t]++;
            }
        }
    });
    int best = 0;
    for (auto& [t, c] : names)
        if (c > best) best = c, name = t;
    best = 0;
    for (auto& [t, c] : avatars)
        if (c > best) best = c, avatar = t;
}

std::string readString(uintptr_t at) {
    uint64_t f[3];
    if (!readable(at, f, sizeof f) || f[2] == 0 || f[2] > 4096 || f[0] < f[2]) return {};
    std::string s(f[2], '\0');
    return readable(f[1], s.data(), s.size()) ? s : std::string();
}

std::string fmtTime(long long unixMs) {
    time_t t = (time_t)(unixMs / 1000);
    tm lt{};
    if (localtime_s(&lt, &t)) return "?";
    char buf[64];
    strftime(buf, sizeof buf, "%B %d, %Y %I:%M %p", &lt);
    return buf;
}

long long parseIso(const std::string& s) {
    int y, mo, d, h, mi, se;
    if (sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
    tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = se;
    return (long long)_mkgmtime(&t) * 1000;
}

std::string readArcStr(uintptr_t at) {
    uint64_t f[2];
    if (!readable(at, f, sizeof f) || f[1] == 0 || f[1] > 200) return {};
    std::string s(f[1], '\0');
    return readable(f[0] + 16, s.data(), s.size()) ? s : std::string();
}

constexpr int kNameAt = 416, kIconAt = 200, kBannerAt = 224;

json userJson(uint64_t id) {
    json u = {{"id", std::to_string(id)}};
    auto n = g_names.find(id);
    u["name"] = n != g_names.end() ? n->second : "Unknown user";
    auto a = g_avatars.find(id);
    u["avatar"] = a != g_avatars.end() ? a->second : "";
    return u;
}

std::string pad(uint64_t id) {
    char b[24];
    snprintf(b, sizeof b, "%020llu", (unsigned long long)id);
    return b;
}

std::filesystem::path cachePath() {
    wchar_t local[MAX_PATH];
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) return {};
    std::filesystem::path store = std::filesystem::path(local) / L"Discord" / L"phoenix" / L"store";
    uint64_t self;
    {
        std::lock_guard lk(g_mu);
        self = g_self;
    }
    std::error_code ec;
    if (self) {
        auto p = store / std::to_wstring(self) / L"cache.sqlite";
        if (std::filesystem::exists(p, ec)) return p;
    }
    std::filesystem::path best;
    std::filesystem::file_time_type when{};
    for (auto& e : std::filesystem::directory_iterator(store, ec)) {
        auto p = e.path() / L"cache.sqlite";
        if (!std::filesystem::exists(p, ec)) continue;
        auto t = std::filesystem::last_write_time(p, ec);
        if (best.empty() || t > when) best = p, when = t;
    }
    return best;
}

struct Cache {
    sqlite3* db = nullptr;
    Cache() {
        auto p = cachePath();
        if (p.empty() || sqlite3_open_v2(p.u8string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            db = nullptr;
        }
        if (db) sqlite3_busy_timeout(db, 500);
    }
    ~Cache() {
        if (db) sqlite3_close(db);
    }
    json get(const char* table, const std::string& key) {
        json out;
        if (!db) return out;
        std::string sql = std::string("SELECT v FROM ") + table + " WHERE k = ?";
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
        sqlite3_bind_text(st, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            auto b = (const char*)sqlite3_column_blob(st, 0);
            int n = sqlite3_column_bytes(st, 0);
            if (b && n > 0) out = json::parse(b, b + n, nullptr, false);
            if (out.is_discarded()) out = json();
        }
        sqlite3_finalize(st);
        return out;
    }
    template <typename F>
    void prefix(const char* table, const std::string& pre, F&& f) {
        if (!db) return;
        std::string sql = std::string("SELECT k, v FROM ") + table + " WHERE k >= ? AND k < ?";
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return;
        std::string hi = pre;
        hi.back()++;
        sqlite3_bind_text(st, 1, pre.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, hi.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(st) == SQLITE_ROW) {
            auto k = (const char*)sqlite3_column_text(st, 0);
            auto b = (const char*)sqlite3_column_blob(st, 1);
            int n = sqlite3_column_bytes(st, 1);
            f(std::string(k ? k : ""), b, n);
        }
        sqlite3_finalize(st);
    }
    bool has(const char* table, const std::string& key) {
        bool found = false;
        prefix(table, key + "\x01", [&](const std::string&, const char*, int) { found = true; });
        if (found) return true;
        if (!db) return false;
        std::string sql = std::string("SELECT 1 FROM ") + table + " WHERE k = ?";
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        found = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        return found;
    }
};

json cachedUser(Cache& c, uint64_t id) {
    json u = userJson(id);
    json v = c.get("users", pad(id));
    if (v.is_object()) {
        std::string name = strOf(v, "global_name");
        if (name.empty()) name = strOf(v, "username");
        if (!name.empty()) u["name"] = name;
        if (v.contains("avatar") && v["avatar"].is_string()) u["avatar"] = v["avatar"];
    }
    return u;
}

void applyCache(uint64_t guild, json& d) {
    Cache c;
    if (!c.db) {
        logf("ServerInfo: Phoenix cache not opened");
        return;
    }
    json g = c.get("guilds", pad(guild));
    int fields = 0;
    if (g.is_object() && g.contains("properties") && g["properties"].is_object()) {
        const json& p = g["properties"];
        auto str = [&](const char* k, const char* out) {
            if (p.contains(k) && p[k].is_string() && !p[k].get<std::string>().empty()) d[out] = p[k], fields++;
        };
        str("name", "name");
        str("icon", "icon");
        str("banner", "banner");
        str("description", "description");
        str("vanity_url_code", "vanity");
        str("preferred_locale", "locale");
        static const char* kLevels[] = {"None", "Low", "Medium", "High", "Highest"};
        int v = intOf(p, "verification_level", -1);
        if (v >= 0 && v <= 4) d["verification"] = kLevels[v], fields++;
        int boosts = intOf(p, "premium_subscription_count", -1), tier = intOf(p, "premium_tier", 0);
        if (boosts >= 0) d["boosts"] = std::to_string(boosts) + " (Level " + std::to_string(tier) + ")", fields++;
        uint64_t owner = idOf(p.value("owner_id", json()));
        if (owner) d["owner"] = cachedUser(c, owner), fields++;
        if (g.contains("roles") && g["roles"].is_array() && !g["roles"].empty()) d["roles"] = (int)g["roles"].size() - 1, fields++;
        if (g.contains("joined_at_ms") && g["joined_at_ms"].is_number()) d["joined"] = g["joined_at_ms"].get<long long>();
    }
    int channels = 0;
    c.prefix("channels", pad(guild) + ":", [&](const std::string&, const char* b, int n) {
        json ch = json::parse(b, b + n, nullptr, false);
        int t = ch.is_object() ? intOf(ch, "type", 0) : 0;
        if (t != 10 && t != 11 && t != 12) channels++;
    });
    if (channels) d["channels"] = channels, fields++;
    std::set<uint64_t> members;
    c.prefix("members", pad(guild) + ":", [&](const std::string& k, const char*, int) {
        if (k.size() > 21) members.insert(strtoull(k.c_str() + 21, nullptr, 10));
    });
    std::vector<std::pair<uint64_t, int>> rels;
    c.prefix("relationships", "0", [&](const std::string& k, const char* b, int n) {
        json r = json::parse(b, b + n, nullptr, false);
        if (!r.is_object()) return;
        uint64_t id = idOf(r.value("user_id", r.value("id", json())));
        if (id) rels.push_back({id, intOf(r, "type", 0)});
    });
    std::set<uint64_t> known;
    {
        std::lock_guard lk(g_mu);
        if (auto it = g_guilds.find(guild); it != g_guilds.end()) known = it->second.members;
        for (auto& [id, t] : g_relations)
            if (std::none_of(rels.begin(), rels.end(), [&](auto& r) { return r.first == id; })) rels.push_back({id, t});
    }
    json lists = d.value("lists", json::array({json::array(), json::array(), json::array()}));
    lists[0] = json::array();
    lists[1] = json::array();
    for (auto& [id, t] : rels) {
        if (t != 1 && t != 2) continue;
        if (!members.count(id) && !known.count(id)) continue;
        lists[t - 1].push_back(cachedUser(c, id));
    }
    d["lists"] = lists;
    logf("ServerInfo: cache gave %d fields, %d channels, %zu members, %zu relationships", fields, channels, members.size(), rels.size());
}

json buildData(uint64_t guild) {
    uintptr_t rec = 0;
    GuildInfo g;
    json d;
    json lists = json::array({json::array(), json::array(), json::array()});
    size_t relations = 0;
    {
        std::lock_guard lk(g_mu);
        relations = g_relations.size();
        auto it = g_guilds.find(guild);
        if (it == g_guilds.end()) return {};
        g = it->second;
        if (auto r = g_records.find(guild); r != g_records.end()) rec = r->second;
        for (auto m : g.members) {
            auto rel = g_relations.find(m);
            if (rel != g_relations.end() && rel->second == 1) lists[0].push_back(userJson(m));
            if (rel != g_relations.end() && rel->second == 2) lists[1].push_back(userJson(m));
            if (g_ignored.count(m)) lists[2].push_back(userJson(m));
        }
    }
    if (rec && !recordValid(guild, rec, g.boosts)) rec = 0;
    if (!rec) {
        auto one = findRecords({guild});
        if (one.count(guild)) {
            rec = one[guild];
            std::lock_guard lk(g_mu);
            g_records[guild] = rec;
        } else
            logf("ServerInfo: this server's record was not found");
    }
    uint64_t owner = 0;
    uint8_t verification = 0xff;
    int tier = g.boosts >= 14 ? 3 : g.boosts >= 7 ? 2 : g.boosts >= 2 ? 1 : 0;
    std::string name = g.name, locale = g.locale, vanity = g.vanity, icon = g.icon, banner = g.banner;
    owner = g.owner;
    logf("ServerInfo: open: gateway owner %s, record %s, members %zu, relations %zu, channels %d, roles %d", g.owner ? "yes" : "no", rec ? "yes" : "no", g.members.size(), relations, g.channels, g.roles);
    if (rec) {
        uint32_t b = 0;
        if (readable(rec + kBoostAt, &b, 4) && b < 100000) {
            g.boosts = (int)b;
            tier = g.boosts >= 14 ? 3 : g.boosts >= 7 ? 2 : g.boosts >= 2 ? 1 : 0;
        }
        uint64_t recOwner = 0;
        readable(rec + kOwnerAt, &recOwner, 8);
        if (!snow(recOwner)) recOwner = 0;
        if (g.owner && recOwner) logf("ServerInfo: owner from gateway and record %s", g.owner == recOwner ? "match" : "differ");
        owner = g.owner ? g.owner : recOwner;
        readable(rec + kVerificationAt, &verification, 1);
        if (name.empty()) name = readArcStr(rec + kNameAt);
        if (locale.empty()) locale = readString(rec + kLocaleAt);
        if (icon.empty()) icon = readString(rec + kIconAt);
        if (banner.empty()) banner = readString(rec + kBannerAt);
    }
    static const char* kLevels[] = {"None", "Low", "Medium", "High", "Highest"};
    long long joined = parseIso(g.joinedAt);
    d["id"] = std::to_string(guild);
    d["name"] = name.empty() ? "Server" : name;
    d["description"] = g.description;
    d["icon"] = icon;
    d["banner"] = banner;
    d["vanity"] = vanity;
    d["locale"] = locale;
    d["verification"] = verification <= 4 ? kLevels[verification] : "";
    d["boosts"] = std::to_string(g.boosts) + " (Level " + std::to_string(tier) + ")";
    d["created"] = (long long)(guild >> 22) + 1420070400000ll;
    d["joined"] = joined;
    d["channels"] = g.channels;
    d["roles"] = g.roles;
    {
        std::lock_guard lk(g_mu);
        if (owner) d["owner"] = userJson(owner);
    }
    d["lists"] = lists;
    applyCache(guild, d);
    return d;
}

const char kPage[] = R"PCHTML(<!doctype html><html><head><meta charset="utf-8"><style>
*{box-sizing:border-box}
html,body{margin:0;height:100%;overflow:hidden;background:var(--bg);color:var(--text);font-family:"gg sans","Noto Sans","Segoe UI",sans-serif;font-size:16px;-webkit-font-smoothing:antialiased;user-select:none}
#modal{display:flex;flex-direction:column;max-height:100vh}
.modal-head{display:flex;align-items:center;padding:16px 16px 0 16px;position:relative}
.modal-body{overflow-y:auto;padding:0 8px 16px 16px;flex:1;min-height:0}
.modal-body::-webkit-scrollbar{width:8px}.modal-body::-webkit-scrollbar-thumb{background:var(--bg2);border-radius:4px;border:2px solid var(--bg)}
#x{position:absolute;top:12px;right:12px;width:32px;height:32px;border:0;background:none;color:var(--muted);cursor:pointer;border-radius:4px;display:flex;align-items:center;justify-content:center}#x:hover{color:var(--head)}
.vc-gp-banner{cursor:pointer;aspect-ratio:auto 240/135;height:334px;width:100%;padding-inline:.5em;box-sizing:border-box;object-fit:cover;overflow:clip;display:block}
.vc-gp-header{display:flex;flex-direction:row;align-items:center;gap:.5em;margin:.5em}
.vc-gp-icon{width:48px;height:48px;cursor:pointer}
.acronym{width:48px;height:48px;border-radius:16px;background:var(--bg2);color:var(--head);display:flex;align-items:center;justify-content:center;font-weight:500;font-size:14px;white-space:nowrap;overflow:hidden}
.vc-gp-name-and-description{display:flex;flex-direction:column;gap:.2em}
.vc-gp-name{margin:0;font-size:20px;line-height:24px;font-weight:600;color:var(--head)}
.paragraph{margin:0;font-size:14px;line-height:18px;color:var(--text)}
.vc-gp-tab-bar{border-bottom:1px solid var(--border-subtle);margin:20px 12px 0;display:flex;gap:40px;align-items:stretch;flex-direction:row}
.vc-gp-tab{border-bottom:2px solid transparent;color:var(--interactive);cursor:pointer;line-height:14px;font-size:16px;font-weight:500;padding-bottom:14px;margin-bottom:-1px}
.vc-gp-tab:where(.vc-gp-selected,:hover,:focus){border-bottom-color:var(--interactive-active)}
.vc-gp-tab.vc-gp-selected,.vc-gp-tab:hover{color:var(--interactive-active)}
.vc-gp-tab-content{margin:1em}
.vc-gp-info{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:1em}
.vc-gp-server-info-pair{color:var(--text-default);font-size:16px;line-height:20px;word-break:break-word}
.heading{margin:0 0 8px;font-size:12px;line-height:16px;font-weight:700;text-transform:uppercase;letter-spacing:.02em;color:var(--muted)}
.vc-gp-owner{display:flex;align-items:center;gap:.2em;cursor:pointer}.mention:hover{background:var(--accent);color:#fff}.vc-gp-user-row{cursor:pointer}a:hover{text-decoration:underline}.vanity{display:block;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.vc-gp-owner-avatar{height:20px;border-radius:50%;cursor:pointer}
.mention{background:var(--chip);color:var(--chiptext);border-radius:3px;padding:0 2px;font-weight:500}
a{color:var(--link);cursor:pointer}
.vc-gp-scroller{max-height:500px}
.vc-gp-user-row{display:flex;align-items:center;gap:12px;margin:1px 0;padding:4px;border-radius:8px;border-top:1px solid var(--border-subtle)}
.vc-gp-user-row:first-child{border-top-color:transparent}
.vc-gp-user-row:hover{background:var(--hover);border-top-color:transparent}
.vc-gp-user-row:hover+.vc-gp-user-row{border-top-color:transparent}
.vc-gp-user-row img{width:32px;height:32px;border-radius:50%}
.uname{font-size:16px;line-height:20px;font-weight:600;color:var(--head)}.utag{font-size:14px;line-height:18px;color:var(--muted)}
</style></head><body><div id="modal">
<div class="modal-head"><div class="vc-gp-header" id="header"></div>
<button id="x" title="Close"><svg width="24" height="24" viewBox="0 0 24 24"><path fill="currentColor" d="M17.3 18.7a1 1 0 0 0 1.4-1.4L13.42 12l5.3-5.3a1 1 0 0 0-1.42-1.4L12 10.58l-5.3-5.3a1 1 0 0 0-1.4 1.42L10.58 12l-5.3 5.3a1 1 0 1 0 1.42 1.4L12 13.42l5.3 5.3Z"/></svg></button></div>
<div class="modal-body" id="body"></div></div>
<script>
const D=__DATA__;
for(const[k,v]of Object.entries(D.theme||{}))document.documentElement.style.setProperty("--"+k,v);
const cdn="https://cdn.discordapp.com/";
const close=()=>window.chrome.webview.postMessage("close");
const esc=s=>String(s??"").replace(/[&<>"']/g,c=>({"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;"}[c]));
const av=u=>u.avatar?`${cdn}avatars/${u.id}/${u.avatar}.${u.avatar.startsWith("a_")?"gif":"png"}?size=128`:`${cdn}embed/avatars/${Number((BigInt(u.id)>>22n)%6n)}.png`;
const ts=ms=>{const d=new Date(ms),p=n=>String(n).padStart(2,"0");return`${p(d.getDate())}.${p(d.getMonth()+1)}.${d.getFullYear()} ${p(d.getHours())}:${p(d.getMinutes())}`};
const acronym=n=>n.replace(/'s /g," ").replace(/\w+/g,w=>w[0]).replace(/\s/g,"");
document.getElementById("x").onclick=close;
addEventListener("keydown",e=>{if(e.key==="Escape")close()});
const iconUrl=D.icon?`${cdn}icons/${D.id}/${D.icon}.${D.icon.startsWith("a_")?"gif":"webp"}?size=512`:"";
const bannerUrl=D.banner?`${cdn}banners/${D.id}/${D.banner}.${D.banner.startsWith("a_")?"gif":"png"}?size=1024`:"";
const H=document.getElementById("header");
H.innerHTML=(iconUrl?`<img class="vc-gp-icon" id="ic" src="${iconUrl}" alt="">`:`<div class="acronym">${esc(acronym(D.name))}</div>`)+
`<div class="vc-gp-name-and-description"><h1 class="vc-gp-name">${esc(D.name)}</h1>${D.description?`<p class="paragraph">${esc(D.description)}</p>`:""}</div>`;
const ic=document.getElementById("ic");if(ic)ic.onerror=()=>{ic.outerHTML=`<div class="acronym">${esc(acronym(D.name))}</div>`};
const Owner=o=>`<div class="vc-gp-owner" data-user="${esc(o.id)}"><img class="vc-gp-owner-avatar" src="${av(o)}" alt=""><span class="mention">@${esc(o.name)}</span></div>`;
const Fields={
"Server Owner":D.owner?Owner(D.owner):"Loading...",
"Created At":ts(D.created),
"Joined At":D.joined?ts(D.joined):"-",
"Vanity Link":D.vanity?`<a class="vanity" title="discord.gg/${esc(D.vanity)}" data-invite="${esc(D.vanity)}">discord.gg/${esc(D.vanity)}</a>`:"-",
"Preferred Locale":esc(D.locale||"-"),
"Verification Level":esc(D.verification||"?"),
"Server Boosts":esc(D.boosts),
"Channels":D.channels||"?",
"Roles":D.roles||"?"};
const Tabs=["Server Info","Friends","Blocked Users","Ignored Users"];
let cur=0,bannerOk=!!bannerUrl;
const B=document.getElementById("body");
function render(){
const top=cur===0&&bannerOk?`<img class="vc-gp-banner" id="bn" src="${bannerUrl}" alt="">`:"";
const bar=`<div class="vc-gp-tab-bar">${Tabs.map((t,i)=>`<div class="vc-gp-tab${i===cur?" vc-gp-selected":""}" data-i="${i}" tabindex="0">${t}${i?` (${D.lists[i-1].length})`:""}</div>`).join("")}</div>`;
let content;
if(cur===0)content=`<div class="vc-gp-info">${Object.entries(Fields).map(([n,v])=>`<div class="vc-gp-server-info-pair"><h2 class="heading">${n}</h2>${typeof v==="string"&&!v.startsWith("<")?`<span>${v}</span>`:v}</div>`).join("")}</div>`;
else content=`<div class="vc-gp-scroller">${D.lists[cur-1].map(u=>`<div class="vc-gp-user-row" data-user="${esc(u.id)}"><img src="${av(u)}" alt=""><div><div class="uname">${esc(u.name)}</div></div></div>`).join("")}</div>`;
B.innerHTML=top+bar+`<div class="vc-gp-tab-content">${content}</div>`;
B.querySelectorAll(".vc-gp-tab").forEach(e=>e.onclick=()=>{cur=+e.dataset.i;render()});
B.querySelectorAll("[data-user]").forEach(e=>e.onclick=()=>window.chrome.webview.postMessage("user:"+e.dataset.user));
B.querySelectorAll("[data-invite]").forEach(e=>e.onclick=()=>window.chrome.webview.postMessage("invite:"+e.dataset.invite));
const bn=document.getElementById("bn");if(bn)bn.onerror=()=>{bannerOk=false;bn.remove();report()};
requestAnimationFrame(()=>report());
}
function report(){window.chrome.webview.postMessage("h:"+Math.ceil(document.querySelector(".modal-head").offsetHeight+B.scrollHeight))}
addEventListener("load",report,true);
window.chrome.webview.addEventListener("message",e=>{const n=e.data;if(!n||n.id!==D.id)return;for(const k of["owner","lists","channels","roles"])if(k in n)D[k]=n[k];Fields["Server Owner"]=D.owner?Owner(D.owner):"Loading...";render()});
render();
</script></body></html>)PCHTML";

struct Unknown {
    void** vt;
};
template <class R = HRESULT, class... A> R vcall(void* obj, int idx, A... a) {
    return ((R(__stdcall*)(void*, A...))(((Unknown*)obj)->vt[idx]))(obj, a...);
}
void release(void* o) {
    if (o) vcall<ULONG>(o, 2);
}

const GUID kIidUnknown = {0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
const GUID kIidAgile = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};

struct Handler {
    void** vt;
    LONG refs = 1;
    GUID iid;
};
HRESULT __stdcall hQuery(Handler* h, REFIID riid, void** out) {
    if (IsEqualGUID(riid, kIidUnknown) || IsEqualGUID(riid, kIidAgile) || IsEqualGUID(riid, h->iid)) {
        *out = h;
        InterlockedIncrement(&h->refs);
        return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
}
ULONG __stdcall hAdd(Handler* h) { return InterlockedIncrement(&h->refs); }
ULONG __stdcall hRelease(Handler* h) { return InterlockedDecrement(&h->refs); }

using CreateEnvFn = HRESULT (*)(PCWSTR, PCWSTR, void*, void*);
constexpr uintptr_t kCreateEnv = 0xff8f170;

void* g_env = nullptr;
void* g_controller = nullptr;
void* g_webview = nullptr;
HWND g_host = nullptr, g_dim = nullptr, g_pop = nullptr;
UINT_PTR g_timer = 0;
std::wstring g_html;
bool g_creating = false;
int g_pageHeight = 420;
COLORREF g_popBg = RGB(49, 51, 56);
bool g_shown = false;


constexpr uintptr_t kRecv = 0xbbec4b0;
constexpr size_t kItemBytes = 0xa8;
constexpr uint64_t kPending = (uint64_t)-2;
constexpr uint64_t kSendCommand = 2;
constexpr uint64_t kRequestByIds = 6;

struct MemberRequest {
    std::unique_ptr<uint64_t[]> guild;
    std::unique_ptr<uint64_t[]> users;
    size_t count = 0;
};

std::mutex g_reqMu;
std::deque<MemberRequest> g_queue;
std::deque<MemberRequest> g_sent;
std::unordered_map<uint64_t, ULONGLONG> g_asked;

using RecvFn = uint64_t* (*)(uint64_t*, void*, void*);
RecvFn g_origRecv = nullptr;

uint64_t* recvDetour(uint64_t* out, void* rx, void* cx) {
    uint64_t* r = g_origRecv(out, rx, cx);
    if (out[0] != kPending) return r;
    std::unique_lock lk(g_reqMu, std::try_to_lock);
    if (!lk.owns_lock() || g_queue.empty()) return r;
    MemberRequest req = std::move(g_queue.front());
    g_queue.pop_front();
    memset(out, 0, kItemBytes);
    out[0] = kSendCommand;
    uint64_t* cmd = out + 1;
    cmd[0] = kRequestByIds;
    cmd[1] = 0;
    cmd[2] = (uint64_t)req.guild.get();
    cmd[3] = 1;
    cmd[4] = 0;
    cmd[5] = (uint64_t)req.users.get();
    cmd[6] = req.count;
    cmd[7] = (uint64_t)-1;
    ((uint8_t*)cmd)[0x50] = 0;
    size_t n = req.count;
    g_sent.push_back(std::move(req));
    while (g_sent.size() > 64) g_sent.pop_front();
    logf("ServerInfo: member request sent through Phoenix (%zu users)", n);
    return r;
}

void requestMembers(uint64_t guild, std::vector<uint64_t> users) {
    if (!g_origRecv || !guild || users.empty()) return;
    std::sort(users.begin(), users.end());
    users.erase(std::unique(users.begin(), users.end()), users.end());
    std::lock_guard lk(g_reqMu);
    ULONGLONG now = GetTickCount64();
    if (auto it = g_asked.find(guild); it != g_asked.end() && now - it->second < 120000) return;
    g_asked[guild] = now;
    for (size_t i = 0; i < users.size() && i < 500; i += 100) {
        MemberRequest req;
        req.guild.reset(new uint64_t[1]{guild});
        req.count = std::min<size_t>(100, users.size() - i);
        req.users.reset(new uint64_t[req.count]);
        std::copy(users.begin() + i, users.begin() + i + req.count, req.users.get());
        g_queue.push_back(std::move(req));
    }
}

void closeOverlay() {
    g_openGuild = 0;
    if (g_timer) KillTimer(nullptr, g_timer);
    g_timer = 0;
    if (g_controller) {
        vcall(g_controller, 24);
        release(g_controller);
    }
    release(g_webview);
    g_controller = g_webview = nullptr;
    if (g_pop) DestroyWindow(g_pop);
    if (g_dim) DestroyWindow(g_dim);
    g_pop = g_dim = nullptr;
}

void place() {
    if (!g_host || !IsWindow(g_host) || IsIconic(g_host)) return closeOverlay();
    RECT c;
    GetClientRect(g_host, &c);
    POINT o{0, 0};
    ClientToScreen(g_host, &o);
    int w = c.right, h = c.bottom;
    UINT dpi = GetDpiForWindow(g_host);
    if (!dpi) dpi = 96;
    int pw = MulDiv(800, dpi, 96), ph = MulDiv(g_pageHeight, dpi, 96);
    if (pw > w - 32) pw = w - 32;
    if (ph > h * 8 / 10) ph = h * 8 / 10;
    if (g_dim) SetWindowPos(g_dim, nullptr, o.x, o.y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    if (g_pop) SetWindowPos(g_pop, nullptr, o.x + (w - pw) / 2, o.y + (h - ph) / 2, pw, ph, SWP_NOZORDER | SWP_NOACTIVATE);
    if (g_controller && g_pop) {
        RECT r;
        GetClientRect(g_pop, &r);
        vcall(g_controller, 6, r);
    }
}

std::wstring widen(const std::string& s);

void refreshPage() {
    uint64_t guild = g_openGuild;
    if (!guild || !g_webview) return;
    json d = buildData(guild);
    if (d.is_null()) return;
    std::wstring msg = widen(d.dump(-1, ' ', false, json::error_handler_t::replace));
    vcall(g_webview, 32, msg.c_str());
}

void __stdcall onTimer(HWND, UINT, UINT_PTR, DWORD) {
    place();
    uint64_t dirty = g_dirty;
    if (dirty && GetTickCount64() - dirty > 400) {
        g_dirty = 0;
        refreshPage();
    }
}

LRESULT CALLBACK overlayProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_LBUTTONDOWN && h == g_dim) {
        closeOverlay();
        return 0;
    }
    if (m == WM_MOUSEACTIVATE && h == g_dim) return MA_NOACTIVATE;
    if (m == WM_ERASEBKGND) {
        RECT r;
        GetClientRect(h, &r);
        HBRUSH b = CreateSolidBrush(h == g_dim ? RGB(0, 0, 0) : g_popBg);
        FillRect((HDC)wp, &r, b);
        DeleteObject(b);
        return 1;
    }
    return DefWindowProcW(h, m, wp, lp);
}

bool makeWindows() {
    static bool reg = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = overlayProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = L"PhoenixCordOverlay";
        reg = RegisterClassW(&wc) != 0;
    }
    g_dim = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW, L"PhoenixCordOverlay", L"", WS_POPUP, 0, 0, 1, 1, g_host, nullptr, inst, nullptr);
    if (!g_dim) return false;
    SetLayeredWindowAttributes(g_dim, 0, 178, LWA_ALPHA);
    g_pop = CreateWindowExW(WS_EX_TOOLWINDOW, L"PhoenixCordOverlay", L"Server Info", WS_POPUP | WS_CLIPCHILDREN, 0, 0, 1, 1, g_dim, nullptr, inst, nullptr);
    if (!g_pop) return false;
    int round = 2;
    DwmSetWindowAttribute(g_pop, 33, &round, sizeof round);
    g_shown = false;
    place();
    return true;
}

void openRoute(const std::wstring& url) {
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --url -- \"" + url + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else
        logf("ServerInfo: could not open the link (%lu)", GetLastError());
}

HRESULT __stdcall onMessage(Handler*, void*, void* args) {
    wchar_t* msg = nullptr;
    vcall(args, 5, &msg);
    std::wstring m = msg ? msg : L"";
    if (msg) CoTaskMemFree(msg);
    if (m.rfind(L"h:", 0) == 0) {
        int h = _wtoi(m.c_str() + 2);
        if (h > 100 && h != g_pageHeight) {
            g_pageHeight = h;
            place();
        }
        if (!g_shown && g_pop) {
            g_shown = true;
            place();
            ShowWindow(g_dim, SW_SHOWNOACTIVATE);
            ShowWindow(g_pop, SW_SHOW);
            SetForegroundWindow(g_pop);
            if (g_controller) vcall(g_controller, 12, 0);
        }
        return S_OK;
    }
    if (m == L"close") closeOverlay();
    if (m.rfind(L"user:", 0) == 0 || m.rfind(L"invite:", 0) == 0) {
        bool user = m[0] == L'u';
        std::wstring v = m.substr(user ? 5 : 7);
        bool ok = !v.empty() && v.size() <= 100;
        for (wchar_t c : v) ok = ok && (user ? iswdigit(c) : (iswalnum(c) || c == L'-'));
        if (ok) {
            closeOverlay();
            openRoute((user ? L"discord://-/users/" : L"discord://-/invite/") + v);
        }
    }
    return S_OK;
}
void* g_msgVt[4] = {(void*)&hQuery, (void*)&hAdd, (void*)&hRelease, (void*)&onMessage};
Handler g_msgHandler{g_msgVt, 1, {0x57213f19, 0x00e6, 0x49fa, {0x8e, 0x07, 0x89, 0x8e, 0xa0, 0x1e, 0xcb, 0xd2}}};

HRESULT __stdcall onController(Handler*, HRESULT hr, void* controller) {
    g_creating = false;
    if (FAILED(hr) || !controller) {
        logf("ServerInfo: webview not created (0x%08lx)", (unsigned long)hr);
        closeOverlay();
        return S_OK;
    }
    if (!g_pop) return S_OK;
    vcall<ULONG>(controller, 1);
    g_controller = controller;
    vcall(controller, 25, &g_webview);
    if (!g_webview) return S_OK;
    void* settings = nullptr;
    vcall(g_webview, 3, &settings);
    if (settings) {
        vcall(settings, 12, (BOOL)FALSE);
        vcall(settings, 14, (BOOL)FALSE);
        vcall(settings, 18, (BOOL)FALSE);
        vcall(settings, 10, (BOOL)FALSE);
        release(settings);
    }
    int64_t tok = 0;
    vcall(g_webview, 34, (void*)&g_msgHandler, &tok);
    place();
    vcall(controller, 4, (BOOL)TRUE);
    vcall(g_webview, 6, g_html.c_str());
    vcall(controller, 12, 0);
    g_timer = SetTimer(nullptr, 0, 100, onTimer);
    logf("ServerInfo: webview opened");
    return S_OK;
}
void* g_ctlVt[4] = {(void*)&hQuery, (void*)&hAdd, (void*)&hRelease, (void*)&onController};
Handler g_ctlHandler{g_ctlVt, 1, {0x6c4819f3, 0xc9b7, 0x4260, {0x81, 0x27, 0xc9, 0xf5, 0xbd, 0xe7, 0xf6, 0x8c}}};

void createController() {
    if (!makeWindows()) {
        g_creating = false;
        closeOverlay();
        logf("ServerInfo: overlay window not created");
        return;
    }
    HRESULT hr = vcall(g_env, 3, g_pop, (void*)&g_ctlHandler);
    if (FAILED(hr)) {
        g_creating = false;
        closeOverlay();
        logf("ServerInfo: webview request failed (0x%08lx)", (unsigned long)hr);
    }
}

HRESULT __stdcall onEnvironment(Handler*, HRESULT hr, void* env) {
    if (FAILED(hr) || !env) {
        g_creating = false;
        logf("ServerInfo: webview environment failed (0x%08lx)", (unsigned long)hr);
        return S_OK;
    }
    vcall<ULONG>(env, 1);
    g_env = env;
    createController();
    return S_OK;
}
void* g_envVt[4] = {(void*)&hQuery, (void*)&hAdd, (void*)&hRelease, (void*)&onEnvironment};
Handler g_envHandler{g_envVt, 1, {0x4e8a3389, 0xc9d8, 0x4bd2, {0xb6, 0xb5, 0x12, 0x4f, 0xee, 0x6c, 0xc1, 0x4d}}};

BOOL CALLBACK pickWindow(HWND h, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
    RECT r;
    GetClientRect(h, &r);
    auto best = (std::pair<HWND, long>*)lp;
    long area = (r.right - r.left) * (r.bottom - r.top);
    if (area > best->second) *best = {h, area};
    return TRUE;
}

struct Rgb {
    int r, g, b;
};

std::string hex(Rgb c) {
    char b[8];
    snprintf(b, sizeof b, "#%02x%02x%02x", c.r, c.g, c.b);
    return b;
}

Rgb mix(Rgb a, Rgb b, float t) {
    return {(int)(a.r + (b.r - a.r) * t), (int)(a.g + (b.g - a.g) * t), (int)(a.b + (b.b - a.b) * t)};
}

float luma(Rgb c) { return (0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b) / 255.f; }

json sampleTheme(HWND host) {
    RECT rc;
    GetClientRect(host, &rc);
    int w = rc.right, h = rc.bottom;
    if (w < 200 || h < 200) return {};
    POINT o{0, 0};
    ClientToScreen(host, &o);
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, w, h, screen, o.x, o.y, SRCCOPY);
    SelectObject(mem, old);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    std::vector<uint32_t> px((size_t)w * h);
    bool ok = GetDIBits(mem, bmp, 0, h, px.data(), &bi, DIB_RGB_COLORS) == h;
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    if (!ok) return {};
    auto mode = [&](int x0, int x1, int y0, int y1) {
        std::unordered_map<uint32_t, int> count;
        for (int y = y0; y < y1; y += 3)
            for (int x = x0; x < x1; x += 3) count[px[(size_t)y * w + x] & 0xffffff]++;
        uint32_t best = 0;
        int n = 0;
        for (auto& [c, k] : count)
            if (k > n) best = c, n = k;
        return Rgb{(int)(best >> 16) & 255, (int)(best >> 8) & 255, (int)best & 255};
    };
    Rgb bg = mode(w * 45 / 100, w * 75 / 100, h / 5, h * 4 / 5);
    UINT dpi = GetDpiForWindow(host);
    if (!dpi) dpi = 96;
    int side0 = MulDiv(90, dpi, 96), side1 = std::min(MulDiv(300, dpi, 96), w / 3);
    Rgb bg2 = mode(side0, side1, h / 4, h * 3 / 4);
    Rgb chat = bg;
    if (luma(bg2) > 0.02f || luma(bg) < 0.02f) bg = bg2;
    bg2 = mix(bg, luma(bg) < 0.5f ? Rgb{255, 255, 255} : Rgb{0, 0, 0}, 0.08f);
    (void)chat;
    bool dark = luma(bg) < 0.5f;
    Rgb white{255, 255, 255}, black{0, 0, 0};
    Rgb head = dark ? Rgb{242, 243, 245} : Rgb{6, 6, 7};
    Rgb text = dark ? mix(bg, white, 0.82f) : mix(bg, black, 0.78f);
    Rgb muted = dark ? mix(bg, white, 0.6f) : mix(bg, black, 0.55f);
    Rgb panel = bg2;
    json t;
    t["bg"] = hex(bg);
    t["bg2"] = hex(panel);
    t["head"] = hex(head);
    t["text"] = hex(text);
    t["muted"] = hex(muted);
    t["hover"] = dark ? "rgba(255,255,255,.06)" : "rgba(0,0,0,.05)";
    t["line"] = dark ? "rgba(255,255,255,.08)" : "rgba(0,0,0,.08)";
    t["accent"] = "#5865f2";
    t["border-subtle"] = t["line"];
    t["interactive"] = hex(muted);
    t["interactive-active"] = hex(head);
    t["text-default"] = hex(text);
    t["chip"] = "rgba(88,101,242,.3)";
    t["chiptext"] = dark ? "#c9cdfb" : "#4752c4";
    t["link"] = dark ? "#00a8fc" : "#006ce7";
    g_popBg = RGB(bg.r, bg.g, bg.b);
    logf("ServerInfo: theme sample bg %s side %s (%dx%d)", hex(bg).c_str(), hex(bg2).c_str(), w, h);
    return t;
}

std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

void openOverlay(uint64_t guild) {
    if (g_creating) return;
    closeOverlay();
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId() && !GetWindow(fg, GW_OWNER)) g_host = fg;
    else {
        std::pair<HWND, long> best{nullptr, 0};
        EnumWindows(pickWindow, (LPARAM)&best);
        g_host = best.first;
    }
    if (!g_host) return;
    json d = buildData(guild);
    if (d.is_null()) return;
    g_openGuild = guild;
    {
        std::vector<uint64_t> want;
        std::set<uint64_t> have;
        for (auto& l : d["lists"])
            for (auto& u : l) have.insert(idOf(u.value("id", json())));
        if (d.contains("owner") && d["owner"].is_object() && d["owner"].value("name", std::string()) == "Unknown user")
            want.push_back(idOf(d["owner"].value("id", json())));
        {
            std::lock_guard lk(g_mu);
            for (auto& [id, t] : g_relations)
                if ((t == 1 || t == 2) && !have.count(id)) want.push_back(id);
            for (auto id : g_ignored)
                if (!have.count(id)) want.push_back(id);
        }
        requestMembers(guild, std::move(want));
    }
    d["theme"] = sampleTheme(g_host);
    std::string data = d.dump(-1, ' ', false, json::error_handler_t::replace);
    for (size_t i = 0; (i = data.find("</", i)) != std::string::npos; i += 3) data.replace(i, 2, "<\\/");
    std::string page = kPage;
    page.replace(page.find("__DATA__"), 8, data);
    g_html = widen(page);
    g_creating = true;
    if (g_env) return createController();
    wchar_t dir[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, dir))) dir[0] = 0;
    std::wstring folder = std::wstring(dir) + L"\\PhoenixCord\\WebView";
    CreateDirectoryW((std::wstring(dir) + L"\\PhoenixCord").c_str(), nullptr);
    CreateDirectoryW(folder.c_str(), nullptr);
    HRESULT hr = at<CreateEnvFn>(kCreateEnv)(nullptr, folder.c_str(), nullptr, &g_envHandler);
    if (FAILED(hr)) {
        g_creating = false;
        logf("ServerInfo: webview environment request failed (0x%08lx)", (unsigned long)hr);
    }
}

uint64_t clickDetour(void* a1, void* a2, void* a3, void* a4, const char* id, size_t len, void* a7, uint64_t a8) {
    if (len != sizeof(kItemId) - 1 || memcmp(id, kItemId, len) != 0)
        return g_origClick(a1, a2, a3, a4, id, len, a7, a8);
    uint64_t guild = (uint64_t)a4;
    bool known;
    {
        std::lock_guard lk(g_mu);
        known = g_guilds.count(guild) > 0;
    }
    if (known) openOverlay(guild);
    else logf("ServerInfo: clicked, but the server was not found");
    return 0xff;
}

std::thread g_probe;
std::atomic<bool> g_run{false};

class ServerInfo : public Plugin {
public:
    int handle_ = 0;
    const char* name() const override { return "ServerInfo"; }
    const char* description() const override { return "Allows you to view info about a server"; }
    const char* authors() const override { return "Ven, Nuckyz"; }
    bool enabledByDefault() const override { return true; }

    void start() override {
        g_base = (uintptr_t)GetModuleHandleW(nullptr);
        handle_ = onDispatch(onEvent);
        auto push = (const uint8_t*)(g_base + kPush);
        auto click = (const uint8_t*)(g_base + kClick);
        auto make = (const uint8_t*)(g_base + kMakeItem);
        if (memcmp(push, "\x55\x41\x56\x56\x57\x53\x48\x83\xec\x30", 10) || memcmp(click, "\x55\x41\x57\x41\x56\x41\x55\x41\x54\x56\x57\x53\x48\x81\xec\x28\x03", 17) ||
            memcmp(make, "\x55\x56\x48\x83\xec\x48", 6)) {
            logf("ServerInfo: server menu code changed, plugin off");
            return;
        }
        if (memcmp((const void*)(g_base + kCreateEnv), "\x41\x57\x41\x56\x41\x54\x56\x57\x53\x48\x81\xec\x38\x01\x00\x00", 16)) {
            logf("ServerInfo: webview loader changed, plugin off");
            return;
        }
        hook((void*)push, (void*)&pushDetour, (void**)&g_origPush, "ServerInfo menu items");
        g_run = true;
        g_probe = std::thread([] {
            for (int t = 0; t < 30 && g_run; t++) Sleep(1000);
            if (g_run) scanRecords();
        });
        hook((void*)click, (void*)&clickDetour, (void**)&g_origClick, "ServerInfo menu click");
        auto recv = (const uint8_t*)(g_base + kRecv);
        if (!memcmp(recv, "\x55\x41\x57\x41\x56\x56\x57\x53\x48\x81\xec\x88\x01\x00\x00", 15))
            hook((void*)recv, (void*)&recvDetour, (void**)&g_origRecv, "ServerInfo member requests");
    }
    void stop() override {
        offDispatch(handle_);
        g_run = false;
        if (g_probe.joinable()) g_probe.join();
        unhook((void*)(g_base + kPush));
        unhook((void*)(g_base + kClick));
        if (g_origRecv) unhook((void*)(g_base + kRecv));
    }
};
PC_REGISTER_PLUGIN(ServerInfo);
}
}
