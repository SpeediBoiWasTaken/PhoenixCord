#include <cctype>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "core.h"
#include "settings_native.h"

namespace pc {
namespace {
constexpr size_t kSection = 0x40;
constexpr char kStaffKey[] = "USER_SETTINGS_STAFF_ONLY_SECTION";

struct Fallback {
    const char* ptr;
    size_t len, one, zero;
};
struct Page {
    uint8_t page;
    const char* key;
    uint64_t hash;
    const char* label;
};
const Page kPages[] = {
    {kPageGeneral, "PHOENIXCORD_SETTINGS_GENERAL", 0x5043534554474e31ull, "PhoenixCord"},
    {kPagePlugins, "PHOENIXCORD_SETTINGS_PLUGINS", 0x50435345544c5032ull, "Plugins"},
};
const uint8_t kOurPages[] = {kPageGeneral, kPagePlugins};
constexpr char kSectionKey[] = "PHOENIXCORD_SETTINGS_SECTION";
constexpr char kSectionLabel[] = "PhoenixCord";

using LabelFn = void* (*)(void*, uint64_t);
using LookupFn = void (*)(void*, const char*, size_t, uint64_t, const void*);
LabelFn g_origLabel = nullptr;
LookupFn g_lookup = nullptr;

constexpr const char* kPageLabelPattern = "56 48 83 EC 50 48 89 CE 0F B6 C2 48 8D 0D 31 FE A5 0C 48 63 04 81";
constexpr const char* kLookupPattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 68 01 00 00 48 8D AC 24 80 00 00 00 48 C7 85 E0 00 00 00 FE FF "
    "FF FF 4D 89 CC 4C 89 C7";

constexpr const char* kPageVisiblePattern = "49 B8 00 00 00 00 00 00 01 00 48 89 D0 48 C1 E8 28 83 E0 01 F6 C2 01 74";
using VisibleFn = bool (*)(uint64_t, uint64_t);
VisibleFn g_origVisible = nullptr;

bool visibleDetour(uint64_t page, uint64_t flags) {
    for (auto p : kOurPages)
        if ((uint8_t)page == p) return true;
    return g_origVisible(page, flags);
}

void* labelDetour(void* out, uint64_t page) {
    for (auto& p : kPages)
        if ((uint8_t)page == p.page && g_lookup) {
            Fallback f{p.label, strlen(p.label), 1, 0};
            g_lookup(out, p.key, strlen(p.key), p.hash, &f);
            return out;
        }
    return g_origLabel(out, page);
}

int patchSections() {
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    int patched = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        if (memcmp(sec->Name, ".rdata", 6) != 0) continue;
        uint8_t* p = base + sec->VirtualAddress;
        size_t n = sec->Misc.VirtualSize;
        for (size_t o = 0; o + kSection <= n; o += 8) {
            auto q = (uint64_t*)(p + o);
            if (q[2] != sizeof(kStaffKey) - 1 || q[0] > 1) continue;
            auto key = (const uint8_t*)q[1];
            if (key < p || key + q[2] > p + n || memcmp(key, kStaffKey, q[2]) != 0) continue;
            DWORD old;
            if (!VirtualProtect(q, kSection, PAGE_READWRITE, &old)) continue;
            q[0] = 0;
            q[1] = (uint64_t)kSectionKey;
            q[2] = sizeof(kSectionKey) - 1;
            q[3] = (uint64_t)kSectionLabel;
            q[4] = sizeof(kSectionLabel) - 1;
            q[5] = 0x50435345435431ull;
            q[6] = (uint64_t)kOurPages;
            q[7] = sizeof(kOurPages);
            VirtualProtect(q, kSection, old, &old);
            patched++;
        }
    }
    return patched;
}

constexpr const char* kDevOptionsPattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC D8 0A 00 00 48 8D AC 24 80 00 00 00 48 C7 85 50 0A 00 00 FE FF "
    "FF FF 4C 89 CF 4C 89 C3 48 89 CE 89 D1 E8 8A F1 2B 0E";
constexpr uintptr_t kDevOptionsRva = 0x3332b0;

using PageFn = void* (*)(void* out, uint32_t, void*, void*, void* cx);
PageFn g_origDevOptions = nullptr;
uintptr_t g_base = 0;
template <typename F>
F at(uintptr_t rva) { return (F)(g_base + rva); }

using DivFn = void (*)(void* out, const void* location);
using MapFn = void (*)(void* out, void* in);
using ChildFn = void (*)(void* out, void* in, void* child);
using HeadingFn = void (*)(void* out, const char*, size_t);
using LengthFn = double (*)(uint8_t);
using GapFn = void (*)(void* out, void* in, double);
using SwitchFn = void (*)(void* out, const char* id, size_t, bool checked);
using WrapFn = void (*)(void* out, const char* key, size_t, void* element, void* cx);
using AllocFn = void* (*)(size_t align, size_t size);

struct alignas(16) Buf {
    uint8_t b[0x800];
};

struct SelectEntry {
    const char* value;
    size_t valueLen;
    const char* label;
    size_t labelLen;
    uint64_t tag;
};
enum class RowKind { Plugin, Switch, Select };
struct Row {
    RowKind kind;
    size_t plugin;
    std::string key, id, searchKey, label, desc;
    std::vector<SelectChoice> choices;
    std::vector<SelectEntry> table;
};

std::string titleOf(const std::string& key) {
    std::string t;
    for (char ch : key) {
        if (isupper((unsigned char)ch) && !t.empty()) t += ' ', t += (char)tolower(ch);
        else t += ch;
    }
    if (!t.empty()) t[0] = (char)toupper((unsigned char)t[0]);
    return t;
}

std::vector<Row>& rows() {
    static std::vector<Row> v;
    if (!v.empty()) return v;
    for (size_t i = 0; i < plugins().size(); i++) {
        Plugin* p = plugins()[i];
        std::string base = "pc-" + std::string(p->name());
        v.push_back({RowKind::Plugin, i, "", base, "pc_plugin_" + std::string(p->name()), p->name(), p->description()});
        for (auto& o : p->options()) {
            if (o.type == OptionType::String) continue;
            Row r{o.type == OptionType::Boolean ? RowKind::Switch : RowKind::Select, i, o.key, base + "-" + o.key,
                  "pc_" + std::string(p->name()) + "_" + o.key, titleOf(o.key), o.description};
            if (o.restartNeeded) r.desc += ". Restart Discord to apply";
            r.choices = o.choices;
            v.push_back(std::move(r));
        }
    }
    for (auto& r : v)
        for (auto& c : r.choices)
            r.table.push_back({c.value.c_str(), c.value.size(), c.label.c_str(), c.label.size(), r.table.size()});
    return v;
}

struct Handler {
    uint64_t strong, weak;
    uint64_t magic, index;
};
constexpr uint64_t kHandlerMagic = 0x50434e5357495443ull;

Row* handlerRow(void* data) {
    auto h = (uint64_t*)data;
    if (h[0] != kHandlerMagic || h[1] >= rows().size()) return nullptr;
    return &rows()[h[1]];
}

bool g_restartPending = false;

bool needsRestart(const Row& r) {
    for (auto& o : plugins()[r.plugin]->options())
        if (o.restartNeeded && (r.kind == RowKind::Plugin || o.key == r.key)) return true;
    return false;
}

void switchChanged(void* data, uint64_t value, void*, void*) {
    bool on = value & 1;
    Row* r = handlerRow(data);
    if (!r) return;
    if (needsRestart(*r)) g_restartPending = true;
    Plugin* p = plugins()[r->plugin];
    if (r->kind == RowKind::Plugin) {
        logf("settings: %s switched %s", p->name(), on ? "on" : "off");
        setPluginEnabled(p, on);
    } else {
        logf("settings: %s.%s = %s", p->name(), r->key.c_str(), on ? "true" : "false");
        settings::set(p->name(), r->key, on);
    }
}

using DropFn = void (*)(void*);
void selectChanged(void* data, uint8_t* value, void*, void*) {
    std::string v;
    uint8_t tag = value[0];
    if (tag < 0x18) v.assign((const char*)value + 1, tag);
    else if (tag == 0x18) v.assign(*(const char**)(value + 8), *(size_t*)(value + 0x10));
    else v.assign(*(const char**)(value + 8) + 0x10, *(size_t*)(value + 0x10));
    at<DropFn>(0x8200)(value);
    Row* r = handlerRow(data);
    if (!r) return;
    if (needsRestart(*r)) g_restartPending = true;
    Plugin* p = plugins()[r->plugin];
    logf("settings: %s.%s = %s", p->name(), r->key.c_str(), v.c_str());
    settings::set(p->name(), r->key, v);
}
void* g_switchVtable[6] = {nullptr, (void*)0x10, (void*)8, (void*)&switchChanged, (void*)&switchChanged,
                           (void*)&switchChanged};
void* g_selectVtable[6] = {nullptr, (void*)0x10, (void*)8, (void*)&selectChanged, (void*)&selectChanged,
                           (void*)&selectChanged};

void setHandler(uint8_t* at_, void** vtable, size_t index) {
    auto rc = (Handler*)at<AllocFn>(0x14f126)(8, sizeof(Handler));
    *rc = {1, 1, kHandlerMagic, index};
    *(void**)at_ = rc;
    *(void***)(at_ + 8) = vtable;
}

constexpr size_t kList = SIZE_MAX;
size_t g_openPlugin = kList;

constexpr uint64_t kButtonMagic = 0x50434e42555454ull;
constexpr uint64_t kBack = UINT64_MAX;
constexpr uint64_t kRestartLater = UINT64_MAX - 1, kRestartNow = UINT64_MAX - 2;

void restartDiscord() {
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    std::wstring cmd = L"cmd.exe /c ping -n 3 127.0.0.1 >nul & start \"\" \"" + std::wstring(exe) + L"\"";
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr,
                        nullptr, &si, &pi)) {
        logf("settings: couldn't start the relauncher (error %lu)", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    logf("settings: restarting Discord");
    TerminateProcess(GetCurrentProcess(), 0);
}

void buttonClicked(void* data, void*, void*, void*) {
    auto h = (uint64_t*)data;
    if (h[0] != kButtonMagic) return;
    if (h[1] == kRestartLater) {
        g_restartPending = false;
        logf("settings: restart later");
        return;
    }
    if (h[1] == kRestartNow) return restartDiscord();
    if (h[1] == kBack) g_openPlugin = kList;
    else if (h[1] < plugins().size()) g_openPlugin = h[1];
    logf("settings: showing %s", g_openPlugin == kList ? "the plugin list" : plugins()[g_openPlugin]->name());
}
void* g_buttonVtable[6] = {nullptr, (void*)0x10, (void*)8, (void*)&buttonClicked, (void*)&buttonClicked,
                           (void*)&buttonClicked};

uint64_t fnv(const char* s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
    return h;
}

void localized(void* out, const char* text) {
    Fallback f{text, strlen(text), 1, 0};
    std::string key = std::string("PHOENIXCORD_") + text;
    g_lookup(out, text, strlen(text), fnv(key.c_str()), &f);
}

using FormatFn = void (*)(void* out, const char* key, size_t, uint64_t hash, const void* fallback,
                          const void* args, size_t argCount);
void richText(void* out, const char* text) {
    Fallback f{text, strlen(text), 1, 0};
    std::string key = std::string("PHOENIXCORD_") + text;
    static const uint64_t noArgs[8] = {};
    at<FormatFn>(0x95b3ce0)(out, text, strlen(text), fnv(key.c_str()), &f, noArgs, 0);
}

void switchRow(void* out, size_t index, bool checked, void* cx) {
    static Buf a, b, label, desc;
    Row& r = rows()[index];
    at<SwitchFn>(0xcf20c8e)(&a, r.id.c_str(), r.id.size(), checked);
    localized(&label, r.label.c_str());
    at<ChildFn>(0x1fe1f4)(&b, &a, &label);
    richText(&desc, r.desc.c_str());
    at<ChildFn>(0x30095c)(&a, &b, &desc);
    setHandler(a.b + 0x240, g_switchVtable, index);
    at<MapFn>(0x227776)(&b, &a);
    at<WrapFn>(0xd511628)(out, r.searchKey.c_str(), r.searchKey.size(), &b, cx);
}

using StrArgFn = void (*)(void* out, void* in, const char*, size_t);
using NewSelectFn = void (*)(void* out, const char*, size_t);
using RangeFn = void (*)(void* out, void* in, const void* begin, const void* end);
void selectRow(void* out, size_t index, const std::string& current, void* cx) {
    static Buf a, b;
    Row& r = rows()[index];
    at<NewSelectFn>(0xd173465)(&a, r.id.c_str(), r.id.size());
    at<StrArgFn>(0xd173d3f)(&b, &a, r.label.c_str(), r.label.size());
    at<StrArgFn>(0x1dec9c)(&a, &b, r.desc.c_str(), r.desc.size());
    at<RangeFn>(0x1e0e9a)(&b, &a, r.table.data(), r.table.data() + r.table.size());
    at<StrArgFn>(0xd173f0d)(&a, &b, current.c_str(), current.size());
    setHandler(a.b + 0x398, g_selectVtable, index);
    at<WrapFn>(0x2472d1)(out, r.searchKey.c_str(), r.searchKey.size(), &a, cx);
}

using ButtonFn = void (*)(void* out, const char* id, size_t, void* label);
constexpr uint16_t kNoIcon = 0xffff;
void button(void* out, const char* id, uint16_t icon, const char* text, uint64_t what, uint8_t style = 1) {
    static Buf label;
    localized(&label, text);
    at<ButtonFn>(0x84898bf)(out, id, strlen(id), &label);
    auto b = (uint8_t*)out;
    *(uint16_t*)(b + 0x312) = icon;
    b[0x32c] = style;
    auto rc = (Handler*)at<AllocFn>(0x14f126)(8, sizeof(Handler));
    *rc = {1, 1, kButtonMagic, what};
    *(void**)(b + 0x2c0) = rc;
    *(void***)(b + 0x2c8) = g_buttonVtable;
}

constexpr uint16_t kIconSettings = 0x223, kIconBack = 0x1b;

constexpr const char* kFieldPattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 18 0C 00 00 48 8D AC 24 80 00 00 00 48 C7 85 90 0B 00 00 FE FF "
    "FF FF 44 89 CF 4C 89 85 D8 0A 00 00";
constexpr uintptr_t kFieldRva = 0x881cc10;
using FieldFn = void* (*)(void* out, uint8_t* field, void* control, uint64_t flag, void* window, void* cx);
FieldFn g_origField = nullptr;
using ToElementFn = void (*)(void* out, void* div);

std::string fieldLabel(const uint8_t* field) {
    const uint8_t* v = field + 0x98;
    uint8_t tag = v[0];
    if (tag == 0xff) return {};
    if (tag < 0x18) return std::string((const char*)v + 1, tag);
    const char* p = *(const char**)(v + 8);
    size_t n = *(const size_t*)(v + 0x10);
    if (!p || n > 256) return {};
    return std::string(tag == 0x18 ? p : p + 0x10, n);
}

void* fieldDetour(void* out, uint8_t* field, void* control, uint64_t flag, void* window, void* cx) {
    std::string label = fieldLabel(field);
    auto& all = rows();
    for (size_t i = 0; i < all.size() && !label.empty(); i++) {
        Row& r = all[i];
        if (r.kind != RowKind::Plugin || r.label != label) continue;
        Plugin* p = plugins()[r.plugin];
        bool hasOptions = i + 1 < all.size() && all[i + 1].kind != RowKind::Plugin;
        if (!p->running || !hasOptions) break;
        static std::vector<std::string> cogIds;
        if (cogIds.empty())
            for (auto* q : plugins()) cogIds.push_back("pc-cog-" + std::string(q->name()));
        static Buf a, b, btn, element;
        const void* loc = (void*)(g_base + 0x11646ee8);
        at<DivFn>(0x9df0510)(&a, loc);
        at<MapFn>(0x9e16740)(&b, &a);
        std::swap(a, b);
        uint8_t* style = *(uint8_t**)(*(uint8_t**)(a.b + 8) + 0x410);
        style[0x279] = 4;
        double raw = at<LengthFn>(0xd90866c)(0xc);
        uint64_t rawBits;
        memcpy(&rawBits, &raw, 8);
        uint64_t len = (rawBits & 0xffffffffull) << 32;
        *(uint64_t*)(style + 0x1b8) = len;
        *(uint64_t*)(style + 0x1c0) = len;
        button(&btn, cogIds[r.plugin].c_str(), kIconSettings, "", r.plugin);
        at<ChildFn>(0x8702b00)(&b, &a, &btn);
        at<ChildFn>(0x9a432b0)(&a, &b, control);
        at<ToElementFn>(0x9cd5020)(&element, &a);
        return g_origField(out, field, &element, flag, window, cx);
    }
    return g_origField(out, field, control, flag, window, cx);
}

uint8_t* styleOf(Buf& div) { return *(uint8_t**)(*(uint8_t**)(div.b + 8) + 0x410); }
void setGap(uint8_t* style, uint8_t size) {
    double raw = at<LengthFn>(0xd90866c)(size);
    uint64_t rawBits;
    memcpy(&rawBits, &raw, 8);
    uint64_t len = (rawBits & 0xffffffffull) << 32;
    *(uint64_t*)(style + 0x1b8) = len;
    *(uint64_t*)(style + 0x1c0) = len;
}

using TextFn = void (*)(void* out, const char*, size_t);
using TextSizeFn = float (*)(uint8_t);
using SizedFn = void (*)(void* out, void* label, float size);
void restartBar(void* out) {
    static Buf a, b, text, sized, group, group2, btn, groupEl;
    const void* loc = (void*)(g_base + 0x11646ee8);
    static const char kText[] = "Restart Discord to view the changes!";
    at<TextFn>(0x224218)(&text, kText, sizeof(kText) - 1);
    at<SizedFn>(0x776baaf)(&sized, &text, at<TextSizeFn>(0x300b95)(1));

    at<DivFn>(0x9df0510)(&group, loc);
    at<MapFn>(0x9e16740)(&group2, &group);
    styleOf(group2)[0x279] = 4;
    setGap(styleOf(group2), 8);
    button(&btn, "pc-restart-later", kNoIcon, "Restart later", kRestartLater, 1);
    at<ChildFn>(0x8702b00)(&group, &group2, &btn);
    button(&btn, "pc-restart-now", kNoIcon, "Restart Now", kRestartNow, 4);
    at<ChildFn>(0x8702b00)(&group2, &group, &btn);
    at<ToElementFn>(0x9cd5020)(&groupEl, &group2);

    at<DivFn>(0x9df0510)(&a, loc);
    at<MapFn>(0x9e16740)(&b, &a);
    uint8_t* style = styleOf(b);
    style[0x279] = 4;
    style[0x27c] = 6;
    setGap(style, 0xc);
    at<ChildFn>(0x94de1a0)(&a, &b, &sized);
    at<ChildFn>(0x9a432b0)(&b, &a, &groupEl);
    at<ToElementFn>(0x9cd5020)(out, &b);
}

constexpr const char* kSettingsRenderPattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 B8 D8 1A 00 00 E8 A3 2F B9 10 48 29 C4 48 8D AC 24 80 00 00 00 44 0F 29 A5 40 1A 00 00";
constexpr uintptr_t kSettingsRenderRva = 0x2f45a7;
using RenderFn = void* (*)(void* out, void* self, void* r8, void* window, void* ctx);
RenderFn g_origSettingsRender = nullptr;
void* g_window = nullptr;
void* settingsRenderDetour(void* out, void* self, void* r8, void* window, void* ctx) {
    g_window = window;
    return g_origSettingsRender(out, self, r8, window, ctx);
}

using InputNewFn = void (*)(void* out, void* window, void* ctx);
void searchInit(void* out, void*, void* window, void* ctx) { at<InputNewFn>(0x956eab0)(out, window, ctx); }
void* g_searchInitVtable[6] = {nullptr, (void*)8, (void*)8, (void*)&searchInit, (void*)&searchInit,
                               (void*)&searchInit};
using KeyedStateFn = void (*)(void* out, void* window, const void* key, void* app, void* data, void** vtable);
using ReadInputFn = uint8_t* (*)(const void* entity, void* app);
using InputFn = void (*)(void* out, const void* entity);
using InputIdFn = void (*)(void* out, void* in, const char*, size_t);
using DropFn2 = void (*)(void*);

std::string g_search;

std::string lower(std::string s) {
    for (auto& ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}

std::string sharedString(const uint8_t* v) {
    uint8_t tag = v[0];
    if (tag < 0x18) return std::string((const char*)v + 1, tag);
    const char* p = *(const char* const*)(v + 8);
    size_t n = *(const size_t*)(v + 0x10);
    if (!p || n > 4096) return {};
    return std::string(tag == 0x18 ? p : p + 0x10, n);
}

bool searchBar(void* out, void* app) {
    if (!g_window || !app) return false;
    static const char kId[] = "pc-plugin-search";
    alignas(16) uint8_t key[0x28] = {};
    key[0] = 2;
    key[8] = 0x18;
    *(const char**)(key + 0x10) = kId;
    *(size_t*)(key + 0x18) = sizeof(kId) - 1;
    alignas(16) uint8_t handle[0x40] = {};
    static uint64_t data = 0;
    void* dataPtr = &data;
    at<KeyedStateFn>(0xcf207be)(handle, g_window, key, app, &dataPtr, g_searchInitVtable);

    if (uint8_t* state = at<ReadInputFn>(0x63919e)(handle, app)) g_search = lower(sharedString(state + 0x98));

    static Buf input, input2, a, b;
    at<InputFn>(0x8f70a90)(&input, handle);
    at<InputIdFn>(0xcef87b9)(&input2, &input, kId, sizeof(kId) - 1);
    at<DropFn2>(0x90f1)(handle);
    const void* loc = (void*)(g_base + 0x11646ee8);
    at<DivFn>(0x9df0510)(&a, loc);
    at<ChildFn>(0xd1bb4d7)(&b, &a, &input2);
    at<ToElementFn>(0x9cd5020)(out, &b);
    return true;
}

bool matchesSearch(Plugin* p) {
    if (g_search.empty()) return true;
    return lower(p->name()).find(g_search) != std::string::npos ||
           lower(p->description()).find(g_search) != std::string::npos;
}

void* pluginsPage(void* out, uint32_t, void*, void*, void* cx) {
    static Buf a, b, c, heading, list, list2, el, btn;
    const void* loc1 = (void*)(g_base + 0x11646ec0);
    const void* loc2 = (void*)(g_base + 0x11646ee8);
    bool list_ = g_openPlugin == kList || g_openPlugin >= plugins().size();
    const char* title = list_ ? "Plugins" : plugins()[g_openPlugin]->name();
    at<DivFn>(0x9df0510)(&a, loc1);
    at<MapFn>(0x9e16740)(&b, &a);
    at<MapFn>(0x9e16ae0)(&c, &b);
    at<HeadingFn>(0x223ba9)(&heading, title, strlen(title));
    at<ChildFn>(0x94de1a0)(&a, &c, &heading);

    at<DivFn>(0x9df0510)(&list, loc2);
    double gap = at<LengthFn>(0xd90866c)(0x10);
    at<GapFn>(0x9a42a20)(&list2, &list, gap);
    Buf* cur = &list2;
    Buf* next = &list;
    auto add = [&](void* element, ChildFn child) {
        child(next, cur, element);
        std::swap(cur, next);
    };
    if (g_restartPending) {
        static Buf bar, blank, sized, box, box2, spacer;
        restartBar(&bar);
        add(&bar, at<ChildFn>(0x9a432b0));
        at<TextFn>(0x224218)(&blank, " ", 1);
        at<SizedFn>(0x776baaf)(&sized, &blank, at<TextSizeFn>(0x300b95)(1));
        at<DivFn>(0x9df0510)(&box, loc2);
        at<MapFn>(0x9e16740)(&box2, &box);
        at<ChildFn>(0x94de1a0)(&box, &box2, &sized);
        at<ToElementFn>(0x9cd5020)(&spacer, &box);
        add(&spacer, at<ChildFn>(0x9a432b0));
    }
    if (list_) {
        static Buf search;
        if (searchBar(&search, cx)) add(&search, at<ChildFn>(0x9a432b0));
    }
    if (!list_) {
        button(&btn, "pc-back", kIconBack, "Back", kBack);
        add(&btn, at<ChildFn>(0x8702b00));
    }
    auto& all = rows();
    for (size_t i = 0; i < all.size(); i++) {
        Row& r = all[i];
        Plugin* p = plugins()[r.plugin];
        if (list_ && r.kind == RowKind::Plugin && matchesSearch(p)) {
            switchRow(&el, i, p->running, cx);
            add(&el, at<ChildFn>(0x9a432b0));
        } else if (!list_ && r.plugin == g_openPlugin && r.kind != RowKind::Plugin) {
            if (r.kind == RowKind::Switch) switchRow(&el, i, p->opt(r.key).get<bool>(), cx);
            else selectRow(&el, i, p->opt(r.key).get<std::string>(), cx);
            add(&el, at<ChildFn>(0x9a432b0));
        }
    }
    at<ChildFn>(0x9d6a570)(&b, &a, cur);
    static const char kKey[] = "pc_plugins";
    at<WrapFn>(0xd511628)(out, kKey, sizeof(kKey) - 1, &b, cx);
    return out;
}

void* devOptionsDetour(void* out, uint32_t e, void* r8, void* r9, void* cx) {
    if (!g_lookup) return g_origDevOptions(out, e, r8, r9, cx);
    return pluginsPage(out, e, r8, r9, cx);
}
}

void installNativeSettings() {
    int sections = patchSections();
    if (sections) logf("settings: PhoenixCord section added to Discord's settings (%d tables)", sections);
    else logf("settings: Phoenix's settings sidebar not found; Phoenix probably updated");
}

void installSettingsPages() {
    uintptr_t label = findPattern(kPageLabelPattern), lookup = findPattern(kLookupPattern);
    if (!label || !lookup) {
        logf("settings: Phoenix's settings pages not found; Phoenix probably updated");
        return;
    }
    g_lookup = (LookupFn)lookup;
    hook((void*)label, (void*)&labelDetour, (void**)&g_origLabel, "settings page labels");
    if (uintptr_t vis = findPattern(kPageVisiblePattern))
        hook((void*)vis, (void*)&visibleDetour, (void**)&g_origVisible, "settings page visibility");
    else
        logf("settings: page visibility not found; PhoenixCord's settings may not show");
    uintptr_t dev = findPattern(kDevOptionsPattern);
    g_base = (uintptr_t)GetModuleHandleW(nullptr);
    if (dev == g_base + kDevOptionsRva)
        hook((void*)dev, (void*)&devOptionsDetour, (void**)&g_origDevOptions, "PhoenixCord plugins page");
    if (dev == g_base + kDevOptionsRva && findPattern(kFieldPattern) == g_base + kFieldRva)
        hook((void*)(g_base + kFieldRva), (void*)&fieldDetour, (void**)&g_origField, "settings field layout");
    else
        logf("settings: unknown Phoenix build; the Plugins page shows Phoenix's own content");
    if (dev == g_base + kDevOptionsRva && findPattern(kSettingsRenderPattern) == g_base + kSettingsRenderRva)
        hook((void*)(g_base + kSettingsRenderRva), (void*)&settingsRenderDetour, (void**)&g_origSettingsRender,
             "settings render (search bar)");
    else if (dev == g_base + kDevOptionsRva)
        logf("settings: settings render not found; no plugin search bar");
}
}
