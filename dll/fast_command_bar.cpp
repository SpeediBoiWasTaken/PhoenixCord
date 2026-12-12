#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>

#include "core.h"

extern "C" {
void* g_cmdListOrig = nullptr;
void cmdListDetour();
int cmdListLookup(const uint64_t* regs, const uint64_t* stack, uint64_t* out);
void cmdListStore(const uint64_t* regs, const uint64_t* stack, const uint64_t* result);
}

asm(R"(
.intel_syntax noprefix
.globl cmdListDetour
cmdListDetour:
    push rbx
    push rsi
    push rdi
    sub rsp, 0x80
    mov [rsp+0x50], rcx
    mov [rsp+0x58], rdx
    mov [rsp+0x60], r8
    mov [rsp+0x68], r9
    lea rsi, [rsp+0xc0]
    lea rcx, [rsp+0x50]
    mov rdx, rsi
    lea r8, [rsp+0x70]
    call cmdListLookup
    test eax, eax
    jz 1f
    mov rax, [rsp+0x70]
    mov rdx, [rsp+0x78]
    jmp 2f
1:
    mov rax, [rsi]
    mov [rsp+0x20], rax
    mov rax, [rsi+0x08]
    mov [rsp+0x28], rax
    mov rax, [rsi+0x10]
    mov [rsp+0x30], rax
    mov rax, [rsi+0x18]
    mov [rsp+0x38], rax
    mov rax, [rsi+0x20]
    mov [rsp+0x40], rax
    mov rax, [rsi+0x28]
    mov [rsp+0x48], rax
    mov rcx, [rsp+0x50]
    mov rdx, [rsp+0x58]
    mov r8, [rsp+0x60]
    mov r9, [rsp+0x68]
    call [rip+g_cmdListOrig]
    mov [rsp+0x70], rax
    mov [rsp+0x78], rdx
    lea rcx, [rsp+0x50]
    mov rdx, rsi
    lea r8, [rsp+0x70]
    call cmdListStore
    mov rax, [rsp+0x70]
    mov rdx, [rsp+0x78]
2:
    add rsp, 0x80
    pop rdi
    pop rsi
    pop rbx
    ret
.att_syntax prefix
)");

namespace pc {
namespace {

constexpr uintptr_t kBuild = 0xc6abb40;
constexpr uintptr_t kDropSlow = 0xc6dae40;
constexpr uint8_t kBuildBytes[] = {0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x53,
                                   0x48, 0x81, 0xec, 0x08, 0x02, 0x00, 0x00, 0x48, 0x8d, 0xac, 0x24, 0x80};
constexpr uint8_t kDropBytes[] = {0x55, 0x48, 0x83, 0xec, 0x40, 0x48, 0x8d, 0x6c, 0x24, 0x40, 0x48, 0xc7,
                                  0x45, 0xf8, 0xfe, 0xff, 0xff, 0xff, 0x48, 0x8b, 0x01, 0x48, 0x8b, 0x51};
constexpr ULONGLONG kMaxAge = 5000;
constexpr ULONGLONG kIdle = 2000;

struct Key {
    uint64_t v[9];
    bool operator==(const Key& o) const { return !memcmp(v, o.v, sizeof v); }
};

struct Entry {
    Key key{};
    uint64_t ptr = 0, len = 0;
    ULONGLONG built = 0, used = 0;
};

using DropFn = void (*)(uint64_t*);
DropFn g_drop = nullptr;
std::mutex g_mu;
Entry g_cache[4];
std::atomic<bool> g_on{false};
uint64_t g_hits = 0, g_misses = 0;
ULONGLONG g_lastReport = 0;

Key makeKey(const uint64_t* regs, const uint64_t* stack) {
    return Key{{regs[0], regs[1] & 0xff, regs[2], regs[3], stack[0], stack[1], stack[2],
                stack[2] ? stack[3] : 0, stack[4] & 0xff}};
}

void release(Entry& e) {
    if (!e.ptr) return;
    if (InterlockedDecrement64((volatile LONG64*)e.ptr) == 0) {
        uint64_t fat[2] = {e.ptr, e.len};
        g_drop(fat);
    }
    e = Entry{};
}

void report(ULONGLONG now) {
    if (now - g_lastReport < 60000 || g_hits + g_misses == 0) return;
    g_lastReport = now;
    logf("FastCommandBar: reused the command list %llu times, built it %llu times",
         (unsigned long long)g_hits, (unsigned long long)g_misses);
}

}
}

using namespace pc;

extern "C" int cmdListLookup(const uint64_t* regs, const uint64_t* stack, uint64_t* out) {
    if (!g_on) return 0;
    Key k = makeKey(regs, stack);
    ULONGLONG now = GetTickCount64();
    std::lock_guard lk(g_mu);
    for (auto& e : g_cache) {
        if (!e.ptr || !(e.key == k)) continue;
        if (now - e.built > kMaxAge || now - e.used > kIdle) {
            release(e);
            return 0;
        }
        InterlockedIncrement64((volatile LONG64*)e.ptr);
        e.used = now;
        out[0] = e.ptr;
        out[1] = e.len;
        g_hits++;
        report(now);
        return 1;
    }
    return 0;
}

extern "C" void cmdListStore(const uint64_t* regs, const uint64_t* stack, const uint64_t* result) {
    if (!g_on || !result[0]) return;
    Key k = makeKey(regs, stack);
    ULONGLONG now = GetTickCount64();
    std::lock_guard lk(g_mu);
    Entry* slot = nullptr;
    for (auto& e : g_cache)
        if (e.ptr && e.key == k) slot = &e;
    if (!slot)
        for (auto& e : g_cache)
            if (!e.ptr) {
                slot = &e;
                break;
            }
    if (!slot) {
        slot = &g_cache[0];
        for (auto& e : g_cache)
            if (e.used < slot->used) slot = &e;
    }
    release(*slot);
    InterlockedIncrement64((volatile LONG64*)result[0]);
    *slot = Entry{k, result[0], result[1], now, now};
    g_misses++;
    report(now);
}

namespace pc {

void installFastCommandBar() {
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    if (memcmp(base + kBuild, kBuildBytes, sizeof kBuildBytes) ||
        memcmp(base + kDropSlow, kDropBytes, sizeof kDropBytes)) {
        logf("FastCommandBar: command list code not found; Phoenix probably updated");
        return;
    }
    g_drop = (DropFn)(base + kDropSlow);
    g_on = hook(base + kBuild, (void*)&cmdListDetour, &g_cmdListOrig, "FastCommandBar command list");
}

}
