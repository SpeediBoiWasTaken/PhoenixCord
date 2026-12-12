#include "core.h"
#include <thread>
#include <chrono>

#include <deque>

#include "gateway.h"
#include "plugins/message_logger.h"
#include "red_text.h"

namespace pc {
namespace {
bool g_installed = false;

constexpr const char* kFrameParsePattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC B8 00 00 00 48 8D AC 24 80 00 00 00 48 C7 45 30 FE FF FF FF 48 89 "
    "CE 48 8D 4D F0 E8 A1";
constexpr const char* kStoreEventPattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 48 03 00 00 48 8D AC 24 80 00 00 00 66 0F 29 B5 B0";

bool readable(const void* p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!p || !VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return (uintptr_t)p + n <= (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
}

template <class F>
void guarded(const char* what, F&& f) {
    try {
        f();
    } catch (const std::exception& e) {
        logf("%s failed: %s", what, e.what());
    } catch (...) {
        logf("%s failed", what);
    }
}

size_t neuterText(uint8_t* p, size_t n, const std::string& id) {
    if (id.empty()) return 0;
    std::string needle = "\"" + id + "\"";
    std::string_view s((const char*)p, n);
    size_t hits = 0;
    for (size_t at = s.find(needle); at != std::string_view::npos; at = s.find(needle, at + needle.size())) {
        std::memset(p + at + 1, '1', id.size());
        hits++;
    }
    return hits;
}

std::vector<std::string> deleteIds(const std::string& type, const json& d) {
    std::vector<std::string> ids;
    if (type == "MESSAGE_DELETE") {
        if (auto id = d.find("id"); id != d.end() && id->is_string()) ids.push_back(id->get<std::string>());
    } else if (type == "MESSAGE_DELETE_BULK") {
        if (auto a = d.find("ids"); a != d.end() && a->is_array())
            for (auto& id : *a)
                if (id.is_string()) ids.push_back(id.get<std::string>());
    }
    return ids;
}

std::mutex g_seenMx;
std::deque<std::string> g_seenDeletes;

void markSeen(const std::vector<std::string>& ids) {
    std::lock_guard lk(g_seenMx);
    for (auto& id : ids) g_seenDeletes.push_back(id);
    while (g_seenDeletes.size() > 512) g_seenDeletes.pop_front();
}

std::deque<uint64_t> g_localDeletes;

bool takeLocalDelete(const std::string& id) {
    uint64_t v = std::strtoull(id.c_str(), nullptr, 10);
    std::lock_guard lk(g_seenMx);
    auto it = std::find(g_localDeletes.begin(), g_localDeletes.end(), v);
    return it != g_localDeletes.end();
}

struct Removal {
    std::string id, channel, guild;
    std::string update;
};
std::deque<Removal> g_removals;
std::deque<std::string> g_allowed;

bool allowed(const std::string& id) {
    std::lock_guard lk(g_seenMx);
    return std::find(g_allowed.begin(), g_allowed.end(), id) != g_allowed.end();
}

bool seen(const std::string& id) {
    std::lock_guard lk(g_seenMx);
    return std::find(g_seenDeletes.begin(), g_seenDeletes.end(), id) != g_seenDeletes.end();
}

using FrameParseFn = uintptr_t (*)(uintptr_t, uint8_t*, size_t);
FrameParseFn g_origFrame = nullptr;

void onFrame(uint8_t* p, size_t n, std::string& replacement) {
    static constexpr std::string_view kReady = "{\"t\":\"READY\",";
    static constexpr std::string_view kDelete = "{\"t\":\"MESSAGE_DELETE";
    static constexpr std::string_view kUpdate = "{\"t\":\"MESSAGE_UPDATE\"";
    static constexpr std::string_view kReaction = "{\"t\":\"MESSAGE_REACTION_";
    std::string_view sv((const char*)p, n);
    bool ready = sv.rfind(kReady, 0) == 0;
    bool update = sv.rfind(kUpdate, 0) == 0;
    bool reaction = sv.rfind(kReaction, 0) == 0;
    static constexpr std::string_view kPresence[] = {
        "{\"t\":\"PRESENCE_UPDATE\"", "{\"t\":\"PRESENCES_REPLACE\"", "{\"t\":\"READY_SUPPLEMENTAL\"",
        "{\"t\":\"SESSIONS_REPLACE\"", "{\"t\":\"GUILD_MEMBER_LIST_UPDATE\"", "{\"t\":\"GUILD_MEMBERS_CHUNK\"",
        "{\"t\":\"GUILD_CREATE\"", "{\"t\":\"GUILD_UPDATE\"", "{\"t\":\"GUILD_DELETE\"", "{\"t\":\"CHANNEL_CREATE\"",
        "{\"t\":\"CHANNEL_DELETE\"", "{\"t\":\"GUILD_ROLE_CREATE\"", "{\"t\":\"GUILD_ROLE_DELETE\"",
        "{\"t\":\"RELATIONSHIP_ADD\"", "{\"t\":\"RELATIONSHIP_UPDATE\"", "{\"t\":\"RELATIONSHIP_REMOVE\"",
        "{\"t\":\"GUILD_MEMBER_ADD\"", "{\"t\":\"GUILD_MEMBER_REMOVE\""};
    bool presence = false;
    for (auto k : kPresence) presence = presence || sv.rfind(k, 0) == 0;
    bool deletion = sv.rfind(kDelete, 0) == 0;
    if (!ready && !update && !reaction && !deletion && !presence)
        presence = sv.rfind("{\"t\":\"", 0) == 0 && sv.find("\"client_status\"") != std::string_view::npos;
    if (!ready && !update && !reaction && !presence && !deletion) return;

    json j = json::parse(p, p + n, nullptr, false);
    if (j.is_discarded() || !j.is_object() || j.value("op", -1) != 0) return;
    auto d = j.find("d");
    if (d == j.end()) return;
    if (ready) {
            runDispatch("READY", *d);
        return;
    }
    const std::string type = j.value("t", std::string());
    if (reaction || presence) {
        runDispatch(type, *d);
        return;
    }
    if (update) {
        if (!d->is_object() || !d->contains("content")) return;
        if (hasDeletedMarker(d->value("content", std::string()))) return;
        runDispatch(type, *d);
        if (auto c = ml::editedContent(d->value("id", std::string()))) {
            (*d)["content"] = *c;
            replacement = j.dump(-1, ' ', false, json::error_handler_t::replace);
        }
        return;
    }
    auto ids = deleteIds(type, *d);
    markSeen(ids);
    if (runDispatch(type, *d) != Dispatch::Drop) return;

    if (type == "MESSAGE_DELETE" && ids.size() == 1) {
        std::string channel = d->value("channel_id", std::string());
        bool fromStore = true;
        if (auto msg = ml::deletedView(channel, ids[0], &fromStore)) {
            if (!msg->contains("guild_id") && d->contains("guild_id")) (*msg)["guild_id"] = (*d)["guild_id"];
            bool local = takeLocalDelete(ids[0]);
            const char* as = (fromStore || local) ? "MESSAGE_UPDATE" : "MESSAGE_CREATE";
            json ev = {{"t", as}, {"s", j.value("s", json())}, {"op", 0}, {"d", std::move(*msg)}};
            replacement = ev.dump(-1, ' ', false, json::error_handler_t::replace);
            logf("events: gateway MESSAGE_DELETE shown as deleted (red text, %s)", as);
            return;
        }
    }
    size_t hits = 0;
    for (auto& id : ids) hits += neuterText(p, n, id);
    logf("events: gateway %s kept on screen (%zu ids)", type.c_str(), hits);
}

std::mutex g_framesMx;
std::deque<std::string> g_frames;

std::deque<std::string> g_held;

bool dispatchFrame(std::string_view sv) { return sv.rfind("{\"t\":\"", 0) == 0; }
bool harmlessFrame(std::string_view sv) {
    return sv.rfind("{\"t\":\"TYPING_START\"", 0) == 0 || sv.rfind("{\"t\":\"PRESENCE_UPDATE\"", 0) == 0;
}

std::string removalFrame(std::string_view displaced) {
    Removal r;
    {
        std::lock_guard lk(g_seenMx);
        if (g_removals.empty()) return {};
        r = g_removals.front();
        g_removals.pop_front();
        if (r.update.empty()) {
            g_allowed.push_back(r.id);
            while (g_allowed.size() > 64) g_allowed.pop_front();
        }
    }
    json j = json::parse(displaced, nullptr, false);
    if (!r.update.empty()) {
        json m = json::parse(r.update, nullptr, false);
        if (!m.is_object()) return {};
        json ev = {{"t", "MESSAGE_UPDATE"}, {"s", j.is_object() ? j.value("s", json()) : json()}, {"op", 0}, {"d", m}};
        logf("events: refreshed message %s in the chat", r.id.c_str());
        return ev.dump(-1, ' ', false, json::error_handler_t::replace);
    }
    json d = {{"id", r.id}, {"channel_id", r.channel}};
    if (!r.guild.empty()) d["guild_id"] = r.guild;
    json ev = {{"t", "MESSAGE_DELETE"}, {"s", j.is_object() ? j.value("s", json()) : json()}, {"op", 0}, {"d", d}};
    logf("events: removed deleted message %s from the chat", r.id.c_str());
    return ev.dump();
}

uintptr_t frameDetour(uintptr_t out, uint8_t* p, size_t n) {
    if (p && n >= 8 && n < (256u << 20) && dispatchFrame(std::string_view((const char*)p, n))) {
        std::string_view cur((const char*)p, n);
        bool pending;
        {
            std::lock_guard lk(g_seenMx);
            pending = !g_removals.empty();
        }
        std::string deliver;
        if (pending) {
            deliver = removalFrame(cur);
            if (!deliver.empty()) {
                g_held.emplace_back(cur);
                std::lock_guard lk(g_framesMx);
                g_frames.push_back(std::move(deliver));
                if (g_frames.size() > 64) g_frames.pop_front();
                auto& f = g_frames.back();
                return g_origFrame(out, (uint8_t*)f.data(), f.size());
            }
        }
        if (!g_held.empty()) {
            if (!harmlessFrame(cur)) g_held.emplace_back(cur);
            std::string held = std::move(g_held.front());
            g_held.pop_front();
            std::lock_guard lk(g_framesMx);
            g_frames.push_back(std::move(held));
            if (g_frames.size() > 64) g_frames.pop_front();
            p = (uint8_t*)g_frames.back().data();
            n = g_frames.back().size();
        }
    }
    std::string replacement;
    if (p && n >= 16 && n < (256u << 20) && p[0] == '{')
        guarded("gateway frame", [&] { onFrame(p, n, replacement); });
    if (replacement.empty()) return g_origFrame(out, p, n);
    std::lock_guard lk(g_framesMx);
    g_frames.push_back(std::move(replacement));
    if (g_frames.size() > 64) g_frames.pop_front();
    auto& f = g_frames.back();
    return g_origFrame(out, (uint8_t*)f.data(), f.size());
}

using StoreFn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, const char*, size_t, uint8_t*, size_t, uintptr_t,
                              uintptr_t, uintptr_t);
StoreFn g_origStore = nullptr;

constexpr size_t kOpSize = 0xa8;

size_t neuterParsed(uintptr_t ops, size_t count, const std::vector<uint64_t>& ids) {
    if (!ops || count == 0 || count > 4096 || !readable((void*)ops, count * kOpSize)) return 0;
    size_t hits = 0;
    for (size_t i = 0; i < count; i++) {
        auto op = (uint64_t*)(ops + i * kOpSize);
        auto list = (uint64_t*)op[2];
        size_t len = (size_t)op[3];
        if (len == 0 || len > 1000) len = 1;
        if ((uintptr_t)list < 0x10000 || ((uintptr_t)list & 7) || !readable(list, len * 8)) continue;
        for (size_t j = 0; j < len; j++)
            for (uint64_t id : ids)
                if (list[j] == id) { list[j] = 1; hits++; break; }
    }
    return hits;
}

void onStoreEvent(const char* name, size_t nlen, uint8_t* p, size_t n, uintptr_t ops, size_t count) {
    if (nlen < 8 || nlen > 64 || std::memcmp(name, "MESSAGE_", 8) != 0) return;
    if (!p || n < 2 || n > (64u << 20) || !readable(p, n) || p[0] != '{') return;
    const std::string type(name, nlen);

    json d = json::parse(p, p + n, nullptr, false);
    if (d.is_discarded() || !d.is_object()) return;
    if ((type == "MESSAGE_UPDATE" || type == "MESSAGE_CREATE") && hasDeletedMarker(d.value("content", std::string())))
        return;
    auto ids = deleteIds(type, d);
    if (!ids.empty() && allowed(ids[0])) return;
    bool kept = false;
    if (!ids.empty()) {
        bool all = true;
        for (auto& id : ids) {
            all &= seen(id);
            kept |= ml::isDeleted(std::strtoull(id.c_str(), nullptr, 10));
        }
        if (all && !kept) return;
    }
    if (!kept && (runDispatch(type, d) != Dispatch::Drop || ids.empty())) return;

    std::vector<uint64_t> nums;
    for (auto& id : ids) {
        neuterText(p, n, id);
        nums.push_back(std::strtoull(id.c_str(), nullptr, 10));
    }
    size_t hits = neuterParsed(ops, count, nums);
    logf("events: local %s kept in store (%zu of %zu ids)", type.c_str(), hits, nums.size());
}

uintptr_t storeDetour(uintptr_t a, uintptr_t b, uintptr_t c, const char* name, size_t nlen, uint8_t* p, size_t n,
                      uintptr_t a8, uintptr_t a9, uintptr_t a10) {
    if (name && readable(name, nlen)) guarded("store event", [&] { onStoreEvent(name, nlen, p, n, a9, (size_t)a10); });
    return g_origStore(a, b, c, name, nlen, p, n, a8, a9, a10);
}

constexpr const char* kDeleteOpPattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 28 0A 00 00 48 8D AC 24 80 00 00 00 48 C7 85 A0 09 00 00 FE FF "
    "FF FF 4C 89 8D 60 09 00";
}

extern "C" void* g_deleteOpOrig;
void* g_deleteOpOrig;

extern "C" void onDeleteOp(uint64_t* regs) {
    if (!ml::keepOwnDeletes()) return;
    guarded("delete snapshot", [&] { ml::snapshot(regs[2], regs[1]); });
    std::lock_guard lk(g_seenMx);
    g_localDeletes.push_back(regs[1]);
    while (g_localDeletes.size() > 64) g_localDeletes.pop_front();
}

extern "C" void deleteOpStub();
asm(".globl deleteOpStub\ndeleteOpStub:\n"
    "push %rcx\npush %rdx\npush %r8\npush %r9\nsub $0x68,%rsp\n"
    "movdqu %xmm0,0x20(%rsp)\nmovdqu %xmm1,0x30(%rsp)\nmovdqu %xmm2,0x40(%rsp)\nmovdqu %xmm3,0x50(%rsp)\n"
    "lea 0x68(%rsp),%rcx\ncall onDeleteOp\n"
    "movdqu 0x20(%rsp),%xmm0\nmovdqu 0x30(%rsp),%xmm1\nmovdqu 0x40(%rsp),%xmm2\nmovdqu 0x50(%rsp),%xmm3\n"
    "add $0x68,%rsp\npop %r9\npop %r8\npop %rdx\npop %rcx\n"
    "jmp *g_deleteOpOrig(%rip)\n");

constexpr const char* kLocalDeletePattern =
    "55 41 57 41 56 56 57 53 48 81 EC 38 01 00 00 48 8D AC 24 80 00 00 00 48 C7 85 B0 00 00 00 FE FF FF FF 4C 89 C3 48 89 D7 48 89 CE C6";
constexpr uint8_t kWrapperAfterCall[] = {0x48, 0xB8, 0x0E, 0, 0, 0, 0, 0, 0, 0x80};
using LocalDeleteFn = void (*)(void*, uint64_t, uint64_t);
LocalDeleteFn g_origLocalDelete = nullptr;

bool isLocalDelete(uint64_t id) {
    std::lock_guard lk(g_seenMx);
    return std::find(g_localDeletes.begin(), g_localDeletes.end(), id) != g_localDeletes.end();
}

void localDeleteDetour(void* ctx, uint64_t channel, uint64_t message) {
    auto ret = (const uint8_t*)__builtin_return_address(0);
    if (memcmp(ret, kWrapperAfterCall, sizeof kWrapperAfterCall) == 0 && isLocalDelete(message)) {
        logf("events: kept your deleted message in place");
        std::string id = std::to_string(message), ch = std::to_string(channel);
        std::thread([id, ch] {
            for (int ms : {0, 1500, 2500}) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                if (!seen(id)) continue;
                if (!ml::isDeleted(std::strtoull(id.c_str(), nullptr, 10))) return;
                guarded("delete reshow", [&] {
                    if (auto m = ml::deletedView(ch, id))
                        queueUpdate(id, m->dump(-1, ' ', false, json::error_handler_t::replace));
                });
            }
        }).detach();
        return;
    }
    g_origLocalDelete(ctx, channel, message);
}

constexpr const char* kLocalEditPattern =
    "55 41 56 56 57 53 48 81 EC 10 02 00 00 48 8D AC 24 80 00 00 00 48 C7 85 88 01 00 00 FE FF FF FF 4D 89 CE 48 89 D7 48 89 CE";
using LocalEditFn = void (*)(void*, uint64_t, uint64_t, uint8_t*);
LocalEditFn g_origLocalEdit = nullptr;

std::string cleanText(std::string_view in) {
    std::string_view m(kDeletedMarker, kDeletedMarkerLen);
    std::string out;
    bool first = true;
    for (size_t pos = 0; pos <= in.size();) {
        size_t nl = in.find('\n', pos);
        std::string_view line = in.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        pos = nl == std::string_view::npos ? in.size() + 1 : nl + 1;
        if (isEditedLine(line)) continue;
        std::string l(line);
        for (size_t at; (at = l.find(m)) != std::string::npos;) {
            size_t from = at > 0 && l[at - 1] == ' ' ? at - 1 : at;
            l.erase(from, at + kDeletedMarkerLen - from);
        }
        if (!first) out += '\n';
        out += l;
        first = false;
    }
    return out;
}

bool hasMarker(const char* p, size_t n) {
    return n >= kDeletedMarkerLen && n < (1u << 20) && readable((void*)p, n) &&
           std::string_view(p, n).find(std::string_view(kDeletedMarker, kDeletedMarkerLen)) != std::string_view::npos;
}

bool cleanEditString(uint64_t* str) {
    auto ptr = (char*)str[1];
    size_t cap = str[0], len = str[2];
    if (len > cap || !hasMarker(ptr, len)) return false;
    std::string out = cleanText(std::string_view(ptr, len));
    if (out.size() > len) return false;
    memcpy(ptr, out.data(), out.size());
    str[2] = out.size();
    return true;
}

constexpr const char* kEditBoxTextPattern =
    "55 56 57 53 48 81 EC 98 00 00 00 48 8D AC 24 80 00 00 00 48 C7 45 10 FE FF FF FF 48 89 CE 48 8D 05 ?? ?? ?? ?? "
    "48 89 44 24 28 48 C7 44 24 30 01 00 00 00 48 C7 44 24 20 02 00 00 00 4C 8D 0D";
using EditBoxTextFn = void* (*)(void*, const char*, size_t);
EditBoxTextFn g_origEditBoxText = nullptr;

constexpr const char* kStartEditPattern =
    "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 98 06 00 00 48 8D AC 24 80 00 00 00 44 0F 29 95 00 06 00 00 "
    "44 0F 29 8D F0 05 00 00 44 0F 29 85 E0 05 00 00 0F 29 BD D0 05 00 00 0F 29 B5 C0 05 00 00 48 C7 85 B8 05 00 00 "
    "FE FF FF FF 4D 89 CE 4D 89 C5 49 89 D7 48 89 8D";
using StartEditFn = void (*)(void*, uint64_t, void*, void*);
StartEditFn g_origStartEdit = nullptr;

void startEditDetour(void* pane, uint64_t message, void* a3, void* cx) {
    uint64_t id = message;
    if (!(id > 100000000000000000ull && id < 4000000000000000000ull) && readable((void*)message, 8))
        id = *(const uint64_t*)message;
    if (ml::isDeleted(id)) {
        logf("events: not editing deleted message %llu", (unsigned long long)id);
        return;
    }
    g_origStartEdit(pane, message, a3, cx);
}

void* editBoxTextDetour(void* out, const char* text, size_t len) {
    if (hasMarker(text, len)) {
        thread_local std::string clean;
        clean = cleanText(std::string_view(text, len));
        return g_origEditBoxText(out, clean.data(), clean.size());
    }
    return g_origEditBoxText(out, text, len);
}

void localEditDetour(void* ctx, uint64_t channel, uint64_t message, uint8_t* edit) {
    guarded("local edit", [&] {
        if (!readable(edit, 0x38)) return;
        auto q = (uint64_t*)edit;
        for (int i = 0; i + 3 <= 7; i++)
            if (cleanEditString(q + i)) {
                logf("events: took PhoenixCord's lines out of your edit (field %d)", i);
                break;
            }
    });
    g_origLocalEdit(ctx, channel, message, edit);
}

void queueRemoval(const std::string& id, const std::string& channelId, const std::string& guildId) {
    std::lock_guard lk(g_seenMx);
    g_removals.push_back({id, channelId, guildId, {}});
}

void queueUpdate(const std::string& id, std::string messageJson) {
    std::lock_guard lk(g_seenMx);
    for (auto& r : g_removals)
        if (r.id == id) return;
    g_removals.push_back({id, {}, {}, std::move(messageJson)});
}

bool gatewayHookInstalled() { return g_installed; }

void installGatewayHook() {
    uintptr_t frame = findPattern(kFrameParsePattern);
    uintptr_t store = findPattern(kStoreEventPattern);
    if (!frame) logf("events: gateway frame parser pattern not found; Phoenix probably updated");
    if (!store) logf("events: store pattern not found; Phoenix probably updated");
    bool ok = true;
    if (frame) ok &= hook((void*)frame, (void*)&frameDetour, (void**)&g_origFrame, "gateway frame parser");
    if (store) ok &= hook((void*)store, (void*)&storeDetour, (void**)&g_origStore, "store events");
    g_installed = frame && store && ok;
    if (uintptr_t del = findPattern(kDeleteOpPattern))
        hook((void*)del, (void*)&deleteOpStub, &g_deleteOpOrig, "delete message");
    else
        logf("events: delete operation not found; your own deletes here will not stay visible");
    if (uintptr_t se = findPattern(kStartEditPattern))
        hook((void*)se, (void*)&startEditDetour, (void**)&g_origStartEdit, "start edit");
    if (uintptr_t eb = findPattern(kEditBoxTextPattern))
        hook((void*)eb, (void*)&editBoxTextDetour, (void**)&g_origEditBoxText, "edit box text");
    if (uintptr_t ed = findPattern(kLocalEditPattern))
        hook((void*)ed, (void*)&localEditDetour, (void**)&g_origLocalEdit, "local message edit");
    if (uintptr_t rm = findPattern(kLocalDeletePattern))
        hook((void*)rm, (void*)&localDeleteDetour, (void**)&g_origLocalDelete, "local message delete");
}
}
