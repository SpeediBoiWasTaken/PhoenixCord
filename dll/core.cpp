#include "core.h"

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <functional>
#include <map>
#include <unordered_map>

#include "MinHook.h"

namespace fs = std::filesystem;

namespace pc {

std::wstring dataDir() {
    static std::wstring dir = [] {
        wchar_t buf[MAX_PATH];
        GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
        std::wstring d = std::wstring(buf) + L"\\PhoenixCord";
        CreateDirectoryW(d.c_str(), nullptr);
        return d;
    }();
    return dir;
}

static std::mutex g_logMx;
void logf(const char* fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    std::lock_guard lk(g_logMx);
    static FILE* f = _wfopen((dataDir() + L"\\phoenixcord.log").c_str(), L"a");
    time_t t = time(nullptr);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&t));
    if (f) {
        fprintf(f, "[%s] %s\n", ts, msg);
        fflush(f);
    }
    OutputDebugStringA(msg);
}

namespace settings {
static std::recursive_mutex mx;
static json root = json::object();

static std::wstring path() { return dataDir() + L"\\settings.json"; }

void load() {
    std::lock_guard lk(mx);
    std::ifstream f{fs::path(path())};
    if (!f) return;
    try {
        root = json::parse(f);
    } catch (const std::exception& e) {
        logf("settings.json is invalid (%s); starting fresh", e.what());
        root = json::object();
    }
}

void save() {
    std::lock_guard lk(mx);
    std::wstring tmp = path() + L".tmp";
    {
        std::ofstream f{fs::path(tmp)};
        f << root.dump(4);
    }
    MoveFileExW(tmp.c_str(), path().c_str(), MOVEFILE_REPLACE_EXISTING);
}

json get(const std::string& plugin, const std::string& key, const json& def) {
    std::lock_guard lk(mx);
    auto& p = root["plugins"][plugin];
    if (p.is_object() && p.contains(key)) return p[key];
    return def;
}

void set(const std::string& plugin, const std::string& key, const json& value) {
    {
        std::lock_guard lk(mx);
        root["plugins"][plugin][key] = value;
    }
    save();
}

bool enabled(const std::string& plugin, bool def) {
    auto v = get(plugin, "enabled", def);
    return v.is_boolean() ? v.get<bool>() : def;
}

void setEnabled(const std::string& plugin, bool on) { set(plugin, "enabled", on); }
}

json Plugin::opt(const std::string& key) const {
    for (auto& o : options())
        if (o.key == key) {
            json v = settings::get(name(), key, o.def);
            return v.type() == o.def.type() ? v : o.def;
        }
    return nullptr;
}

std::vector<Plugin*>& plugins() {
    static std::vector<Plugin*> v;
    return v;
}

void registerPlugin(Plugin* p) { plugins().push_back(p); }

void setPluginEnabled(Plugin* p, bool on) {
    settings::setEnabled(p->name(), on);
    if (on && !p->running) {
        try {
            p->start();
            p->running = true;
            logf("started %s", p->name());
        } catch (const std::exception& e) {
            logf("failed to start %s: %s", p->name(), e.what());
        }
    } else if (!on && p->running) {
        p->stop();
        p->running = false;
        logf("stopped %s", p->name());
    }
}

void startEnabledPlugins() {
    for (auto* p : plugins())
        if (settings::enabled(p->name(), p->enabledByDefault())) setPluginEnabled(p, true);
}

namespace {
struct PatternCache {
    std::mutex mx;
    bool loaded = false;
    std::string key;
    std::unordered_map<uint64_t, uint32_t> rvas;
};
PatternCache g_pc;

uint64_t fnv64(std::string_view s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (char c : s) h = (h ^ (uint8_t)c) * 0x100000001b3ull;
    return h;
}

std::wstring patternCachePath() { return dataDir() + L"\\pattern_cache.txt"; }

void loadPatternCacheLocked(uint8_t* base) {
    if (g_pc.loaded) return;
    g_pc.loaded = true;
    auto nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    char key[64];
    snprintf(key, sizeof key, "%08lx-%08lx", (unsigned long)nt->FileHeader.TimeDateStamp,
             (unsigned long)nt->OptionalHeader.SizeOfImage);
    g_pc.key = key;
    FILE* f = _wfopen(patternCachePath().c_str(), L"r");
    if (!f) return;
    char line[128];
    bool match = fgets(line, sizeof line, f) && std::string(line).rfind(g_pc.key, 0) == 0;
    while (match && fgets(line, sizeof line, f)) {
        unsigned long long h = 0;
        unsigned long rva = 0;
        if (sscanf(line, "%llx %lx", &h, &rva) == 2) g_pc.rvas[h] = (uint32_t)rva;
    }
    fclose(f);
}

void savePatternCacheLocked() {
    FILE* f = _wfopen(patternCachePath().c_str(), L"w");
    if (!f) return;
    fprintf(f, "%s\n", g_pc.key.c_str());
    for (auto& [h, rva] : g_pc.rvas) fprintf(f, "%016llx %08lx\n", (unsigned long long)h, (unsigned long)rva);
    fclose(f);
}

bool matchesAt(const uint8_t* p, const std::vector<int>& bytes) {
    for (size_t j = 0; j < bytes.size(); j++)
        if (bytes[j] != -1 && p[j] != bytes[j]) return false;
    return true;
}

uintptr_t scan(uint8_t* base, const std::vector<int>& bytes) {
    size_t bestStart = 0, bestLen = 0;
    for (size_t i = 0; i < bytes.size();) {
        if (bytes[i] == -1) { i++; continue; }
        size_t j = i;
        while (j < bytes.size() && bytes[j] != -1) j++;
        if (j - i > bestLen) bestStart = i, bestLen = j - i;
        i = j;
    }
    std::vector<uint8_t> needle;
    for (size_t i = bestStart; i < bestStart + bestLen; i++) needle.push_back((uint8_t)bytes[i]);
    std::boyer_moore_horspool_searcher search(needle.begin(), needle.end());
    auto nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; s++) {
        if (!(sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        uint8_t* p = base + sec[s].VirtualAddress;
        uint8_t* end = p + sec[s].Misc.VirtualSize;
        for (uint8_t* from = p + bestStart; from < end;) {
            uint8_t* hit = std::search(from, end, search);
            if (hit == end) break;
            uint8_t* start = hit - bestStart;
            if (start + bytes.size() <= end && matchesAt(start, bytes)) return (uintptr_t)start;
            from = hit + 1;
        }
    }
    return 0;
}

bool g_batching = false;
}

uintptr_t findPattern(std::string_view pattern) {
    std::vector<int> bytes;
    for (size_t i = 0; i < pattern.size();) {
        if (pattern[i] == ' ') { i++; continue; }
        if (pattern[i] == '?') {
            bytes.push_back(-1);
            i += (i + 1 < pattern.size() && pattern[i + 1] == '?') ? 2 : 1;
        } else {
            bytes.push_back((int)strtoul(std::string(pattern.substr(i, 2)).c_str(), nullptr, 16));
            i += 2;
        }
    }
    if (bytes.empty()) return 0;
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    uint64_t h = fnv64(pattern);
    std::lock_guard lk(g_pc.mx);
    loadPatternCacheLocked(base);
    auto nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (auto it = g_pc.rvas.find(h);
        it != g_pc.rvas.end() && it->second + bytes.size() <= nt->OptionalHeader.SizeOfImage &&
        matchesAt(base + it->second, bytes))
        return (uintptr_t)(base + it->second);
    uintptr_t found = scan(base, bytes);
    if (found) {
        g_pc.rvas[h] = (uint32_t)(found - (uintptr_t)base);
        savePatternCacheLocked();
    }
    return found;
}

bool hook(void* target, void* detour, void** original, const char* name) {
    static bool init = (MH_Initialize() == MH_OK);
    if (!init || !target) {
        logf("hook %s: %s", name, target ? "MinHook init failed" : "target not found");
        return false;
    }
    if (MH_CreateHook(target, detour, original) != MH_OK ||
        (g_batching ? MH_QueueEnableHook(target) : MH_EnableHook(target)) != MH_OK) {
        logf("hook %s: failed at %p", name, target);
        return false;
    }
    logf("hook %s: ok at %p", name, target);
    return true;
}

void beginHookBatch() { g_batching = true; }

void endHookBatch() {
    g_batching = false;
    if (MH_ApplyQueued() != MH_OK) logf("hooks: applying queued hooks failed");
}

bool unhook(void* target) {
    return MH_DisableHook(target) == MH_OK && MH_RemoveHook(target) == MH_OK;
}

static std::mutex g_dispMx;
static std::map<int, DispatchHandler> g_handlers;
static int g_nextHandle = 1;

int onDispatch(DispatchHandler h) {
    std::lock_guard lk(g_dispMx);
    g_handlers[g_nextHandle] = std::move(h);
    return g_nextHandle++;
}

void offDispatch(int handle) {
    std::lock_guard lk(g_dispMx);
    g_handlers.erase(handle);
}

Dispatch runDispatch(const std::string& type, const json& payload) {
    std::vector<DispatchHandler> hs;
    {
        std::lock_guard lk(g_dispMx);
        for (auto& [_, h] : g_handlers) hs.push_back(h);
    }
    Dispatch result = Dispatch::Pass;
    for (auto& h : hs) {
        try {
            if (h(type, payload) == Dispatch::Drop) result = Dispatch::Drop;
        } catch (const std::exception& e) {
            logf("dispatch handler threw on %s: %s", type.c_str(), e.what());
        }
    }
    return result;
}
}
