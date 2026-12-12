#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include "win_shim.h"
#endif

[[noreturn]] void fail(const char* msg);

static const char kSectionName[8] = {'.', 'p', 'c', 'o', 'r', 'd', 0, 0};
static const char kDllName[] = "phoenixcord.dll";
static const char kImportFn[] = "PhoenixCordInit";

static const uint32_t kDependentLoadFlagsOff = 0x4E;
static const uint16_t kLoadLibrarySearchApplicationDir = 0x200;
#ifndef IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG
#define IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG 10
#endif

static uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

static uint32_t peChecksum(const std::vector<uint8_t>& b) {
    auto dos = (const IMAGE_DOS_HEADER*)b.data();
    size_t csOff = dos->e_lfanew + 4 + sizeof(IMAGE_FILE_HEADER) + offsetof(IMAGE_OPTIONAL_HEADER64, CheckSum);
    uint64_t sum = 0;
    for (size_t i = 0; i < b.size(); i += 2) {
        if (i == csOff || i == csOff + 2) continue;
        uint16_t w = b[i] | (i + 1 < b.size() ? b[i + 1] << 8 : 0);
        sum += w;
        sum = (sum & 0xffff) + (sum >> 16);
    }
    sum = (sum & 0xffff) + (sum >> 16);
    return (uint32_t)sum + (uint32_t)b.size();
}

struct Pe {
    std::vector<uint8_t>& b;
    IMAGE_NT_HEADERS64* nt;
    IMAGE_SECTION_HEADER* sec;
    WORD nsec;

    explicit Pe(std::vector<uint8_t>& buf) : b(buf) {
        if (b.size() < sizeof(IMAGE_DOS_HEADER)) fail("File too small to be an EXE.");
        auto dos = (IMAGE_DOS_HEADER*)b.data();
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) fail("Not an EXE (no MZ header).");
        nt = (IMAGE_NT_HEADERS64*)(b.data() + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) fail("Not a PE file.");
        if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) fail("Expected a 64-bit Discord.exe.");
        sec = IMAGE_FIRST_SECTION(nt);
        nsec = nt->FileHeader.NumberOfSections;
    }

    IMAGE_DATA_DIRECTORY& dir(int i) { return nt->OptionalHeader.DataDirectory[i]; }

    std::optional<uint32_t> rvaToOff(uint32_t rva) const {
        for (WORD i = 0; i < nsec; i++) {
            uint32_t va = sec[i].VirtualAddress;
            uint32_t sz = std::max<uint32_t>(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData);
            if (rva >= va && rva < va + sz) {
                uint32_t off = rva - va;
                if (off >= sec[i].SizeOfRawData) return std::nullopt;
                return sec[i].PointerToRawData + off;
            }
        }
        if (rva < nt->OptionalHeader.SizeOfHeaders) return rva;
        return std::nullopt;
    }

    bool isPatched() const {
        for (WORD i = 0; i < nsec; i++)
            if (std::memcmp(sec[i].Name, kSectionName, 8) == 0) return true;
        return false;
    }
};

static std::vector<uint8_t> patchImage(std::vector<uint8_t> buf) {
    Pe pe(buf);
    if (pe.isPatched()) fail("This Discord.exe is already patched.");

    auto& oh = pe.nt->OptionalHeader;
    const uint32_t fa = oh.FileAlignment, sa = oh.SectionAlignment;

    uint32_t secTableOff = (uint32_t)((uint8_t*)pe.sec - buf.data());
    uint32_t needEnd = secTableOff + (pe.nsec + 1) * sizeof(IMAGE_SECTION_HEADER);
    uint32_t firstRaw = UINT32_MAX;
    for (WORD i = 0; i < pe.nsec; i++)
        if (pe.sec[i].PointerToRawData) firstRaw = std::min<uint32_t>(firstRaw, pe.sec[i].PointerToRawData);
    if (needEnd > oh.SizeOfHeaders || needEnd > firstRaw)
        fail("No room for a new section header in Discord.exe.");

    auto& impDir = pe.dir(IMAGE_DIRECTORY_ENTRY_IMPORT);
    auto impOff = pe.rvaToOff(impDir.VirtualAddress);
    if (!impOff) fail("Could not locate the import table.");
    std::vector<IMAGE_IMPORT_DESCRIPTOR> descs;
    for (auto d = (IMAGE_IMPORT_DESCRIPTOR*)(buf.data() + *impOff);; d++) {
        if ((uint8_t*)(d + 1) > buf.data() + buf.size()) fail("Import table runs past end of file.");
        if (d->Name == 0 && d->FirstThunk == 0) break;
        descs.push_back(*d);
    }

    auto& secDir = pe.dir(IMAGE_DIRECTORY_ENTRY_SECURITY);
    if (secDir.VirtualAddress && secDir.Size &&
        (size_t)secDir.VirtualAddress + secDir.Size >= buf.size() - 8) {
        buf.resize(secDir.VirtualAddress);
    }
    Pe p2(buf);
    auto& oh2 = p2.nt->OptionalHeader;
    p2.dir(IMAGE_DIRECTORY_ENTRY_SECURITY) = {0, 0};
    p2.dir(IMAGE_DIRECTORY_ENTRY_BOUND_IMPORT) = {0, 0};

    auto& lcDir = p2.dir(IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG);
    if (lcDir.VirtualAddress) {
        if (auto lcOff = p2.rvaToOff(lcDir.VirtualAddress)) {
            uint32_t lcSize = 0;
            if (*lcOff + 4 <= buf.size()) std::memcpy(&lcSize, buf.data() + *lcOff, 4);
            if (lcSize >= kDependentLoadFlagsOff + 2 && *lcOff + kDependentLoadFlagsOff + 2 <= buf.size()) {
                uint16_t flags;
                std::memcpy(&flags, buf.data() + *lcOff + kDependentLoadFlagsOff, 2);
                if (flags) {
                    flags |= kLoadLibrarySearchApplicationDir;
                    std::memcpy(buf.data() + *lcOff + kDependentLoadFlagsOff, &flags, 2);
                }
            }
        }
    }

    uint32_t lastVaEnd = 0;
    for (WORD i = 0; i < p2.nsec; i++)
        lastVaEnd = std::max<uint32_t>(lastVaEnd, p2.sec[i].VirtualAddress + alignUp(std::max<uint32_t>(p2.sec[i].Misc.VirtualSize, 1u), sa));
    const uint32_t newVa = alignUp(lastVaEnd, sa);
    const uint32_t newRaw = alignUp((uint32_t)buf.size(), fa);

    const uint32_t nDesc = (uint32_t)descs.size() + 2;
    uint32_t o = 0;
    const uint32_t oDescs = o;  o += nDesc * sizeof(IMAGE_IMPORT_DESCRIPTOR);
    o = alignUp(o, 8);
    const uint32_t oIlt = o;    o += 16;
    const uint32_t oIat = o;    o += 16;
    const uint32_t oHint = o;   o += 2 + sizeof(kImportFn);
    o = alignUp(o, 2);
    const uint32_t oName = o;   o += sizeof(kDllName);
    const uint32_t vsize = o;
    const uint32_t rawSize = alignUp(vsize, fa);

    std::vector<uint8_t> data(rawSize, 0);
    auto* nd = (IMAGE_IMPORT_DESCRIPTOR*)(data.data() + oDescs);
    for (size_t i = 0; i < descs.size(); i++) nd[i] = descs[i];
    auto& mine = nd[descs.size()];
    mine.OriginalFirstThunk = newVa + oIlt;
    mine.FirstThunk = newVa + oIat;
    mine.Name = newVa + oName;
    *(uint64_t*)(data.data() + oIlt) = newVa + oHint;
    *(uint64_t*)(data.data() + oIat) = newVa + oHint;
    std::memcpy(data.data() + oHint + 2, kImportFn, sizeof(kImportFn));
    std::memcpy(data.data() + oName, kDllName, sizeof(kDllName));

    IMAGE_SECTION_HEADER sh{};
    std::memcpy(sh.Name, kSectionName, 8);
    sh.Misc.VirtualSize = vsize;
    sh.VirtualAddress = newVa;
    sh.SizeOfRawData = rawSize;
    sh.PointerToRawData = newRaw;
    sh.Characteristics = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE;
    p2.sec[p2.nsec] = sh;
    p2.nt->FileHeader.NumberOfSections++;

    oh2.SizeOfImage = alignUp(newVa + vsize, sa);
    oh2.SizeOfInitializedData += rawSize;
    p2.dir(IMAGE_DIRECTORY_ENTRY_IMPORT) = {newVa + oDescs, nDesc * (uint32_t)sizeof(IMAGE_IMPORT_DESCRIPTOR)};
    oh2.DllCharacteristics &= ~IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY;

    buf.resize(newRaw, 0);
    buf.insert(buf.end(), data.begin(), data.end());

    Pe p3(buf);
    p3.nt->OptionalHeader.CheckSum = 0;
    p3.nt->OptionalHeader.CheckSum = peChecksum(buf);
    return buf;
}

