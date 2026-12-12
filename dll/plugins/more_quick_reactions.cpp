#include <cstring>
#include <string>

#include "core.h"

namespace pc {
namespace {
constexpr const char* kTakePattern =
    "48 8B 45 40 48 8B 4D 48 4C 6B 45 50 78 49 01 C8 48 8D 55 A0 48 89 0A 48 89 4A 08 48 89 42 10 4C 89 42 18 "
    "48 C7 42 20 03 00 00 00";
constexpr size_t kCountOffset = 0x27;
constexpr uint32_t kPhoenixCount = 3;
constexpr int kMax = 42;

bool writeCount(uintptr_t at, uint32_t n) {
    DWORD old;
    if (!VirtualProtect((void*)at, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy((void*)at, &n, 4);
    VirtualProtect((void*)at, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)at, 4);
    return true;
}

class MoreQuickReactions : public Plugin {
public:
    const char* name() const override { return "MoreQuickReactions"; }
    const char* description() const override {
        return "Increases the number of reactions available in the Quick React hover menu.";
    }
    const char* authors() const override { return "iamme"; }

    std::vector<Option> options() const override {
        Option o{"reactionCount", OptionType::Select, "Number of reactions (0-42)", "5"};
        for (int i = 0; i <= kMax; i++) o.choices.push_back({std::to_string(i), std::to_string(i)});
        o.restartNeeded = true;
        return {o};
    }

    void start() override {
        if (!site_) {
            uintptr_t found = findPattern(kTakePattern);
            if (!found) {
                logf("MoreQuickReactions: quick reactions code not found; Phoenix probably updated");
                return;
            }
            site_ = found + kCountOffset;
        }
        int n = kPhoenixCount;
        try {
            n = std::stoi(optStr("reactionCount"));
        } catch (...) {
        }
        if (n < 0) n = 0;
        if (n > kMax) n = kMax;
        if (writeCount(site_, (uint32_t)n)) logf("MoreQuickReactions: showing %d quick reactions", n);
    }

    void stop() override {
        if (site_) writeCount(site_, kPhoenixCount);
    }

private:
    uintptr_t site_ = 0;
};
PC_REGISTER_PLUGIN(MoreQuickReactions);
}
}
