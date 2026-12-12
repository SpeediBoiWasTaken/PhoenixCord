#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"

namespace pc {
using json = nlohmann::json;

void logf(const char* fmt, ...);
std::wstring dataDir();

namespace settings {
void load();
void save();
json get(const std::string& plugin, const std::string& key, const json& def);
void set(const std::string& plugin, const std::string& key, const json& value);
bool enabled(const std::string& plugin, bool def);
void setEnabled(const std::string& plugin, bool on);
}

enum class OptionType { Boolean, String, Select };

struct SelectChoice {
    std::string label, value;
};

struct Option {
    std::string key;
    OptionType type;
    std::string description;
    json def;
    std::vector<SelectChoice> choices;
    bool multiline = false;
    bool restartNeeded = false;
};

class Plugin {
public:
    virtual ~Plugin() = default;
    virtual const char* name() const = 0;
    virtual const char* description() const = 0;
    virtual const char* authors() const { return ""; }
    virtual std::vector<Option> options() const { return {}; }
    virtual bool enabledByDefault() const { return false; }
    virtual void start() {}
    virtual void stop() {}

    json opt(const std::string& key) const;
    bool optBool(const std::string& key) const { return opt(key).get<bool>(); }
    std::string optStr(const std::string& key) const { return opt(key).get<std::string>(); }

    bool running = false;
};

std::vector<Plugin*>& plugins();
void registerPlugin(Plugin* p);
void setPluginEnabled(Plugin* p, bool on);
void startEnabledPlugins();

#define PC_REGISTER_PLUGIN(T) \
    static int pc_reg_##T = (::pc::registerPlugin(new T()), 0)

uintptr_t findPattern(std::string_view pattern);
bool hook(void* target, void* detour, void** original, const char* name);
bool unhook(void* target);
void beginHookBatch();
void endHookBatch();

enum class Dispatch { Pass, Drop };
using DispatchHandler = std::function<Dispatch(const std::string& type, const json& payload)>;
int onDispatch(DispatchHandler h);
void offDispatch(int handle);
Dispatch runDispatch(const std::string& type, const json& payload);
bool gatewayHookInstalled();
void installGatewayHook();

void startUi();
void installFastCommandBar();
void openSettings();
}
