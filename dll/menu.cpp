#include <mutex>
#include <unordered_map>

#include "core.h"
#include "gateway.h"
#include "plugins/message_logger.h"
#include "red_text.h"

extern "C" void* g_menuBuilderOrig;
void* g_menuBuilderOrig;

namespace pc {
namespace {
constexpr const char* kBuilderPattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC D8 0B 00 00 48 8D AC 24 80 00 00 00 0F 29 BD 40 0B 00 00 0F 29 "
    "B5 30 0B 00 00 48 C7 85 28 0B 00 00 FE FF FF FF 44 89";
constexpr const char* kPushPattern =
    "56 57 48 81 EC 38 02 00 00 48 89 C8 4C 8D 44 24 28 B9 10 02 00 00 4C 89 C7 48 89 D6 F3 A4 48 89 C1 4C 89 C2 E8 06";
constexpr const char* kLabelPattern = "56 48 83 EC 50 48 89 CE 0F B6 C2 48 8D 0D B1 41";
constexpr const char* kLookupPattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 68 01 00 00 48 8D AC 24 80 00 00 00 48 C7 85 E0 00 00 00 FE FF "
    "FF FF 4D 89 CC 4C 89 C7";
constexpr uintptr_t kBuilderRva = 0x6c5c038;
constexpr uintptr_t kCopyIdPushRet = 0x6d83cae;
constexpr uint8_t kCopyId = 0x1c, kDelete = 0x18;
constexpr size_t kItemSize = 0x210;

using BuilderFn = void (*)(void*, void*, uint64_t, uint64_t);
using PushFn = void (*)(void*, void*);
using LabelFn = void* (*)(void*, uint64_t, uint64_t);
using LookupFn = void (*)(void*, const char*, size_t, uint64_t, const void*);

PushFn g_origPush = nullptr;
LabelFn g_origLabel = nullptr;
LookupFn g_lookup = nullptr;
uintptr_t g_base = 0;

void* g_ctx = nullptr;
uint64_t g_flags = 0;

std::mutex g_mx;
std::unordered_map<const void*, void**> g_vtables;
uint64_t g_lastId = 0;
bool g_lastDeleted = false;

struct Fallback {
    const char* ptr;
    size_t len, one, zero;
};
struct OurItem {
    uint8_t kind;
    const char* baseId;
    const char* elementId;
    uint16_t icon;
    const char* key;
    uint64_t keyHash;
    Fallback label;
};
constexpr char kToggleText[] = "Toggle Deleted Highlight";
constexpr char kRemoveText[] = "Remove Message History";
const OurItem kToggle{kCopyId, "copy-id", "pc-togl", 0x118  , "PHOENIXCORD_TOGGLE_DELETED_HIGHLIGHT",
                      0x50435447444c4821ull, {kToggleText, sizeof(kToggleText) - 1, 1, 0}};
const OurItem kRemove{kDelete, "delete", "pc-rmh", 0  , "PHOENIXCORD_REMOVE_MESSAGE_HISTORY",
                      0x50434d52484d5321ull, {kRemoveText, sizeof(kRemoveText) - 1, 1, 0}};
const OurItem* g_building = nullptr;
constexpr size_t kIconOffset = 0x1e8, kIdOffset = 0xc8;

bool readable(const void* p, size_t n) {
    MEMORY_BASIC_INFORMATION m;
    if ((uintptr_t)p < 0x10000 || !VirtualQuery(p, &m, sizeof m) || m.State != MEM_COMMIT) return false;
    if (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return (uintptr_t)p + n <= (uintptr_t)m.BaseAddress + m.RegionSize;
}

bool snowflake(uint64_t v) { return v > 100000000000000000ull && v < 4000000000000000000ull; }

uint64_t loggedMessageIn(const void* ctx, bool* deleted) {
    if (!readable(ctx, 0x200)) return 0;
    auto check = [&](uint64_t v) {
        if (!snowflake(v)) return false;
        if (ml::isDeleted(v)) return *deleted = true;
        if (ml::hasEdits(v)) return !(*deleted = false);
        return false;
    };
    auto q = (const uint64_t*)ctx;
    for (int i = 0; i < 64; i++) {
        if (check(q[i])) return q[i];
        auto p = (const uint64_t*)q[i];
        if (!readable(p, 0x100)) continue;
        for (int j = 0; j < 32; j++)
            if (check(p[j])) return p[j];
    }
    return 0;
}

extern "C" uint64_t removeAction(void*, void*, void*, void*) {
    uint64_t id;
    bool deleted;
    {
        std::lock_guard lk(g_mx);
        id = g_lastId;
        deleted = g_lastDeleted;
    }
    logf("menu: Remove Message History clicked (%llu)", (unsigned long long)id);
    if (id && deleted) ml::removeFromChat(id);
    else if (id) ml::clearEdits(id);
    return 1;
}

extern "C" uint64_t toggleAction(void*, void*, void*, void*) {
    toggleRedHighlight();
    return 1;
}

void** ourVtable(void** orig, void* action) {
    std::lock_guard lk(g_mx);
    auto& v = g_vtables[(const char*)orig + (action == (void*)&toggleAction)];
    if (!v) {
        v = new void*[8];
        for (int i = 0; i < 8; i++) v[i] = orig[i];
        v[3] = v[4] = v[5] = action;
    }
    return v;
}

void addItem(void* section, const OurItem& it, void* action) {
    alignas(16) uint8_t item[0x400] = {};
    g_building = &it;
    ((BuilderFn)g_menuBuilderOrig)(item, g_ctx, it.kind, g_flags);
    g_building = nullptr;
    auto vt = *(void***)(item + 0x18);
    if (!readable(vt, 8 * 8)) return;
    *(void***)(item + 0x18) = ourVtable(vt, action);
    size_t n = strlen(it.baseId);
    if (item[kIdOffset] == n && memcmp(item + kIdOffset + 1, it.baseId, n) == 0)
        memcpy(item + kIdOffset + 1, it.elementId, n);
    else
        logf("menu: unexpected item id layout; hover may not highlight");
    if (it.icon) *(uint16_t*)(item + kIconOffset) = it.icon;
    g_origPush(section, item);
}

void addItems(void* section) {
    bool deleted = false;
    uint64_t id = loggedMessageIn(g_ctx, &deleted);
    if (!id) return;
    {
        std::lock_guard lk(g_mx);
        g_lastId = id;
        g_lastDeleted = deleted;
    }
    if (deleted) addItem(section, kToggle, (void*)&toggleAction);
    addItem(section, kRemove, (void*)&removeAction);
}

void pushDetour(void* section, void* item) {
    g_origPush(section, item);
    if ((uintptr_t)__builtin_return_address(0) == g_base + kCopyIdPushRet && g_ctx) {
        try {
            addItems(section);
        } catch (...) {
        }
        g_ctx = nullptr;
    }
}

void* labelDetour(void* out, uint64_t kind, uint64_t flags) {
    if (g_building && (uint8_t)kind == g_building->kind && g_lookup) {
        g_lookup(out, g_building->key, strlen(g_building->key), g_building->keyHash, &g_building->label);
        return out;
    }
    return g_origLabel(out, kind, flags);
}
}

extern "C" void onMenuBuilder(uint64_t* regs) {
    if (!g_building && (uint8_t)regs[1] == kCopyId) {
        g_ctx = (void*)regs[2];
        g_flags = regs[0];
    }
}

extern "C" void menuBuilderStub();
asm(".globl menuBuilderStub\nmenuBuilderStub:\n"
    "push %rcx\npush %rdx\npush %r8\npush %r9\nsub $0x68,%rsp\n"
    "movdqu %xmm0,0x20(%rsp)\nmovdqu %xmm1,0x30(%rsp)\nmovdqu %xmm2,0x40(%rsp)\nmovdqu %xmm3,0x50(%rsp)\n"
    "lea 0x68(%rsp),%rcx\ncall onMenuBuilder\n"
    "movdqu 0x20(%rsp),%xmm0\nmovdqu 0x30(%rsp),%xmm1\nmovdqu 0x40(%rsp),%xmm2\nmovdqu 0x50(%rsp),%xmm3\n"
    "add $0x68,%rsp\npop %r9\npop %r8\npop %rdx\npop %rcx\n"
    "jmp *g_menuBuilderOrig(%rip)\n");

void installMessageMenu() {
    g_base = (uintptr_t)GetModuleHandleW(nullptr);
    uintptr_t builder = findPattern(kBuilderPattern), push = findPattern(kPushPattern);
    uintptr_t label = findPattern(kLabelPattern), lookup = findPattern(kLookupPattern);
    if (!builder || !push || !label || !lookup || builder != g_base + kBuilderRva) {
        logf("menu: message menu not found; no Remove Message History item");
        return;
    }
    g_lookup = (LookupFn)lookup;
    hook((void*)label, (void*)&labelDetour, (void**)&g_origLabel, "menu labels");
    hook((void*)push, (void*)&pushDetour, (void**)&g_origPush, "menu items");
    hook((void*)builder, (void*)&menuBuilderStub, &g_menuBuilderOrig, "menu item builder");
}
}
