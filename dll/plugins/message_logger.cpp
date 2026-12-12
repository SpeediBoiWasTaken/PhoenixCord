#include "message_logger.h"

#include <functional>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

#include "../core.h"
#include "../gateway.h"
#include "../red_text.h"
#include "sqlite3.h"
#include <fstream>
#include <unordered_set>

namespace pc::ml {
namespace {
constexpr size_t kCacheMax = 50000;
constexpr int kEphemeral = 64;

std::mutex mx;
std::atomic<bool> inlineEdits{true};
std::unordered_map<std::string, Entry> cache;
std::deque<std::string> order;
std::string selfId;

constexpr size_t kRawMax = 20000;
std::unordered_map<std::string, std::string> rawJson;
std::deque<std::string> rawOrder;

std::unordered_set<std::string> deletedIds;

void saveDeleted(const std::string& id) { deletedIds.insert(id); }

void forgetDeleted(const std::string& id) {
    if (id.empty()) deletedIds.clear();
    else deletedIds.erase(id);
}

void keepRaw(const json& d) {
    std::string id = d.value("id", std::string());
    if (id.empty()) return;
    if (!rawJson.count(id)) rawOrder.push_back(id);
    rawJson[id] = d.dump(-1, ' ', false, json::error_handler_t::replace);
    while (rawOrder.size() > kRawMax) {
        rawJson.erase(rawOrder.front());
        rawOrder.pop_front();
    }
}

std::string stripEdited(const std::string& text) {
    std::string out;
    size_t start = 0;
    while (start <= text.size()) {
        size_t nl = text.find('\n', start);
        size_t end = nl == std::string::npos ? text.size() : nl;
        std::string_view line(text.data() + start, end - start);
        if (!isEditedLine(line)) {
            if (!out.empty()) out += '\n';
            out += line;
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return out;
}

std::string str(const json& j, const char* k) {
    auto it = j.find(k);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

std::vector<std::string> attachmentUrls(const json& d) {
    std::vector<std::string> v;
    if (auto it = d.find("attachments"); it != d.end() && it->is_array())
        for (auto& a : *it) v.push_back(str(a, "url").empty() ? str(a, "filename") : str(a, "url"));
    return v;
}

bool listHas(const std::string& csv, const std::string& id) {
    if (id.empty()) return false;
    std::stringstream ss(csv);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item.erase(std::remove_if(item.begin(), item.end(), ::isspace), item.end());
        if (item == id) return true;
    }
    return false;
}

bool hasHistory(const Entry& e) { return e.deleted || !e.edits.empty() || !e.deletedAttachments.empty(); }

std::filesystem::path phoenixDb(const std::string& userId) {
    namespace fs = std::filesystem;
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    fs::path store = fs::path(buf) / L"Discord" / L"phoenix" / L"store";
    std::error_code ec;
    if (!userId.empty() && fs::exists(store / userId / L"cache.sqlite", ec)) return store / userId / L"cache.sqlite";
    fs::path best;
    fs::file_time_type bestTime{};
    for (auto& e : fs::directory_iterator(store, ec)) {
        fs::path db = e.path() / L"cache.sqlite";
        auto t = fs::last_write_time(db, ec);
        if (!ec && (best.empty() || t > bestTime)) best = db, bestTime = t;
    }
    return best;
}
}

class MessageLogger : public Plugin {
    int handle_ = 0;
    std::atomic<bool> polling_{false};
    std::thread poller_;

public:
    const char* name() const override { return "MessageLogger"; }
    const char* description() const override { return "Temporarily logs deleted and edited messages."; }
    const char* authors() const override { return "rushii, Ven, AutumnVN, Nickyux, Kyuuhachi, sadan, f3tch (Vencord); PhoenixCord port"; }
    bool enabledByDefault() const override { return true; }

    std::vector<Option> options() const override {
        return {
            {"logDeletes", OptionType::Boolean, "Whether to log deleted messages", true},
            {"logEdits", OptionType::Boolean, "Whether to log edited messages", true},
            {"logDeletedAttachments", OptionType::Boolean, "Whether to log deleted attachments", true, {}, false, true},
            {"inlineEdits", OptionType::Boolean, "Whether to display edit history as part of message content", true},
            {"ignoreBots", OptionType::Boolean, "Whether to ignore messages by bots", true},
            {"ignoreSelf", OptionType::Boolean, "Whether to ignore messages by yourself", false},
            {"ignoreUsers", OptionType::String, "Comma-separated list of user IDs to ignore", "", {}, true},
            {"ignoreChannels", OptionType::String, "Comma-separated list of channel IDs to ignore", "", {}, true},
            {"ignoreGuilds", OptionType::String, "Comma-separated list of guild IDs to ignore", "", {}, true},
        };
    }

    static const std::string& self() {
        if (selfId.empty()) {
            auto db = phoenixDb("");
            if (!db.empty()) {
                selfId = db.parent_path().filename().u8string();
                logf("MessageLogger: account found from Phoenix's data folder");
            }
        }
        return selfId;
    }

    bool shouldIgnore(const Entry& e, bool isEdit) const {
        return (optBool("ignoreBots") && e.bot) ||
               (optBool("ignoreSelf") && !self().empty() && e.authorId == self()) ||
               listHas(optStr("ignoreUsers"), e.authorId) ||
               listHas(optStr("ignoreChannels"), e.channelId) ||
               listHas(optStr("ignoreGuilds"), e.guildId) ||
               (isEdit ? !optBool("logEdits") : !optBool("logDeletes"));
    }

    void remember(const json& d, bool onlyIfNew = false) {
        std::string id = str(d, "id");
        if (id.empty()) return;
        if (auto it = cache.find(id); it != cache.end() && (onlyIfNew || hasHistory(it->second))) return;
        Entry e;
        e.id = id;
        e.channelId = str(d, "channel_id");
        e.guildId = str(d, "guild_id");
        e.content = stripEdited(str(d, "content"));
        e.timestamp = str(d, "timestamp");
        e.attachments = attachmentUrls(d);
        if (auto a = d.find("author"); a != d.end() && a->is_object()) {
            e.authorId = str(*a, "id");
            e.authorName = str(*a, "global_name").empty() ? str(*a, "username") : str(*a, "global_name");
            e.bot = a->value("bot", false);
        }
        e.deleted = deletedIds.count(id) > 0;
        if (!cache.count(id)) order.push_back(id);
        cache[id] = std::move(e);
        while (order.size() > kCacheMax) {
            auto& old = order.front();
            if (auto it = cache.find(old); it != cache.end() && !hasHistory(it->second)) cache.erase(it);
            order.pop_front();
        }
    }

    Dispatch onEvent(const std::string& type, const json& d) {
        inlineEdits = optBool("inlineEdits");
        std::lock_guard lk(mx);
        if (type == "READY") {
            if (auto u = d.find("user"); u != d.end()) {
                selfId = str(*u, "id");
                logf("MessageLogger: account found from login");
            }
        } else if (type == "MESSAGE_CREATE") {
            remember(d);
            keepRaw(d);
        } else if (type == "MESSAGE_UPDATE") {
            auto it = cache.find(str(d, "id"));
            if (it == cache.end()) return Dispatch::Pass;
            Entry& e = it->second;
            if ((d.value("flags", 0) & kEphemeral) || shouldIgnore(e, true)) return Dispatch::Pass;
            std::string now = stripEdited(str(d, "content"));
            if (d.contains("content") && !str(d, "edited_timestamp").empty() && now != e.content &&
                !hasDeletedMarker(str(d, "content"))) {
                if (e.edits.empty() || e.edits.back().content != e.content)
                    e.edits.push_back({str(d, "edited_timestamp"), e.content});
                e.content = now;
            }
            if (optBool("logDeletedAttachments") && d.contains("attachments")) {
                auto now = attachmentUrls(d);
                for (auto& a : e.attachments)
                    if (std::find(now.begin(), now.end(), a) == now.end()) e.deletedAttachments.push_back(a);
                e.attachments = now;
            }
        } else if (type == "MESSAGE_DELETE" || type == "MESSAGE_DELETE_BULK") {
            std::vector<std::string> ids;
            if (type == "MESSAGE_DELETE") ids.push_back(str(d, "id"));
            else if (auto a = d.find("ids"); a != d.end() && a->is_array())
                for (auto& x : *a) if (x.is_string()) ids.push_back(x.get<std::string>());

            bool keepAll = !ids.empty();
            for (auto& id : ids) {
                auto it = cache.find(id);
                if (it == cache.end()) { keepAll = false; continue; }
                if (shouldIgnore(it->second, false)) { keepAll = false; continue; }
                if (it->second.deleted) continue;
                it->second.deleted = true;
                saveDeleted(id);
                it->second.deletedAttachments.insert(it->second.deletedAttachments.end(),
                                                     it->second.attachments.begin(), it->second.attachments.end());
            }
            if (keepAll) return Dispatch::Drop;
        }
        return Dispatch::Pass;
    }

    void pollHistory() {
        int64_t lastRow = 0;
        std::filesystem::path dbPath;
        sqlite3* db = nullptr;
        sqlite3_stmt* st = nullptr;
        auto close = [&] {
            if (st) sqlite3_finalize(st), st = nullptr;
            if (db) sqlite3_close(db), db = nullptr;
        };
        while (polling_) {
            std::string self;
            {
                std::lock_guard lk(mx);
                self = selfId;
            }
            auto want = phoenixDb(self);
            if (want != dbPath) {
                close();
                dbPath = want;
                lastRow = 0;
                if (!dbPath.empty() &&
                    sqlite3_open_v2(dbPath.u8string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK &&
                    sqlite3_prepare_v2(db, "SELECT rowid, v FROM messages WHERE rowid > ? ORDER BY rowid LIMIT 2000", -1,
                                       &st, nullptr) == SQLITE_OK) {
                    sqlite3_busy_timeout(db, 250);
                    logf("MessageLogger: reading chat history from %ls", dbPath.c_str());
                } else {
                    if (!dbPath.empty()) logf("MessageLogger: could not open %ls", dbPath.c_str());
                    close();
                }
            }
            if (st) {
                size_t added = 0;
                for (bool more = true; more && polling_;) {
                    more = false;
                    sqlite3_reset(st);
                    sqlite3_bind_int64(st, 1, lastRow);
                    std::vector<json> rows;
                    while (sqlite3_step(st) == SQLITE_ROW) {
                        lastRow = sqlite3_column_int64(st, 0);
                        auto p = (const uint8_t*)sqlite3_column_blob(st, 1);
                        int n = sqlite3_column_bytes(st, 1);
                        if (p && n > 0) {
                            json d = json::parse(p, p + n, nullptr, false);
                            if (!d.is_discarded() && d.is_object()) rows.push_back(std::move(d));
                        }
                        more = true;
                    }
                    std::vector<std::pair<std::string, std::string>> reshow;
                    {
                        std::lock_guard lk(mx);
                        for (auto& d : rows) {
                            size_t before = cache.size();
                            remember(d, true);
                            added += cache.size() > before;
                            auto it = cache.find(str(d, "id"));
                            if (it != cache.end() && it->second.deleted && !hasDeletedMarker(str(d, "content")))
                                reshow.emplace_back(it->second.channelId, it->first);
                        }
                    }
                    for (auto& [channel, id] : reshow) {
                        static std::unordered_map<std::string, ULONGLONG> lastShown;
                        ULONGLONG now = GetTickCount64();
                        if (auto t = lastShown.find(id); t != lastShown.end() && now - t->second < 60000) continue;
                        lastShown[id] = now;
                        bool fromStore = false;
                        if (auto m = deletedView(channel, id, &fromStore))
                            queueUpdate(id, m->dump(-1, ' ', false, json::error_handler_t::replace));
                    }
                }
                static bool first = true;
                if (added && first) logf("MessageLogger: cached %zu messages from chat history", added), first = false;
            }
            for (int i = 0; i < 10 && polling_; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        close();
    }

    void start() override {
        {
            std::error_code ec;
            std::filesystem::remove(std::filesystem::path(dataDir() + L"\\deleted_messages.txt"), ec);
        }
        polling_ = true;
        poller_ = std::thread([this] { pollHistory(); });
        handle_ = onDispatch([this](const std::string& t, const json& d) { return onEvent(t, d); });
        if (!gatewayHookInstalled())
            logf("MessageLogger: gateway hook not available in this Phoenix build; logging is inactive");
    }

    void stop() override {
        offDispatch(handle_);
        polling_ = false;
        if (poller_.joinable()) poller_.join();
    }
};

PC_REGISTER_PLUGIN(MessageLogger);

std::vector<Entry> history() {
    std::lock_guard lk(mx);
    std::vector<Entry> v;
    for (auto& id : order)
        if (auto it = cache.find(id); it != cache.end() && hasHistory(it->second)) v.push_back(it->second);
    return v;
}

void clearHistory(const std::string& messageId) {
    std::lock_guard lk(mx);
    if (messageId.empty()) forgetDeleted("");
    for (auto& [id, e] : cache)
        if (messageId.empty() || id == messageId) {
            e.deleted = false;
            if (!messageId.empty()) forgetDeleted(id);
            e.edits.clear();
            e.deletedAttachments.clear();
        }
}

void snapshot(uint64_t channelId, uint64_t id) {
    bool fromStore = false;
    auto m = deletedView(std::to_string(channelId), std::to_string(id), &fromStore);
    if (!m || !fromStore) return;
    std::lock_guard lk(mx);
    keepRaw(*m);
}

std::optional<std::string> editedContentLocked(const std::string& id);

std::optional<std::string> editedContent(const std::string& id) {
    std::lock_guard lk(mx);
    return editedContentLocked(id);
}

std::optional<std::string> editedContentLocked(const std::string& id) {
    if (!inlineEdits) return std::nullopt;
    auto it = cache.find(id);
    if (it == cache.end() || it->second.edits.empty()) return std::nullopt;
    const std::string marker(kDeletedMarker, kDeletedMarkerLen);
    std::string out;
    for (auto& ed : it->second.edits) {
        std::string old = stripEdited(ed.content);
        if (old.empty()) continue;
        size_t start = 0;
        while (true) {
            size_t nl = old.find('\n', start);
            out += marker + old.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
            if (nl == std::string::npos) break;
            out += '\n';
            start = nl + 1;
        }
        out += '\n';
    }
    if (out.empty()) return std::nullopt;
    return out + it->second.content;
}

bool isDeleted(uint64_t id) {
    std::lock_guard lk(mx);
    auto it = cache.find(std::to_string(id));
    return it != cache.end() && it->second.deleted;
}

bool keepOwnDeletes() {
    for (Plugin* p : plugins())
        if (std::string(p->name()) == "MessageLogger")
            return p->running && p->optBool("logDeletes") && !p->optBool("ignoreSelf");
    return false;
}

bool hasEdits(uint64_t id) {
    std::lock_guard lk(mx);
    auto it = cache.find(std::to_string(id));
    return it != cache.end() && !it->second.deleted && !it->second.edits.empty();
}

std::optional<json> storedMessage(const std::string& channelId, const std::string& id, bool* channelLoaded);

void clearEdits(uint64_t id) {
    std::string sid = std::to_string(id), channel, content;
    {
        std::lock_guard lk(mx);
        auto it = cache.find(sid);
        if (it == cache.end() || it->second.edits.empty()) return;
        channel = it->second.channelId;
        content = it->second.content;
        it->second.edits.clear();
    }
    auto m = storedMessage(channel, sid, nullptr);
    if (!m) {
        std::lock_guard lk(mx);
        if (auto it = rawJson.find(sid); it != rawJson.end()) {
            json r = json::parse(it->second, nullptr, false);
            if (r.is_object()) m = std::move(r);
        }
    }
    if (!m) {
        logf("MessageLogger: edit history of %s cleared; it leaves the chat after a restart", sid.c_str());
        return;
    }
    (*m)["content"] = content;
    m->erase("nonce");
    logf("MessageLogger: removing edit history of %s from the chat", sid.c_str());
    queueUpdate(sid, m->dump(-1, ' ', false, json::error_handler_t::replace));
}

void removeFromChat(uint64_t id) {
    std::string sid = std::to_string(id), channel, guild;
    {
        std::lock_guard lk(mx);
        auto it = cache.find(sid);
        if (it == cache.end()) return;
        channel = it->second.channelId;
        guild = it->second.guildId;
        cache.erase(it);
        forgetDeleted(sid);
        rawJson.erase(sid);
    }
    logf("MessageLogger: removing deleted message %s from the chat", sid.c_str());
    queueRemoval(sid, channel, guild);
}

namespace {
std::string rowKey(const std::string& channelId, const std::string& id) {
    auto pad = [](const std::string& s) { return std::string(s.size() < 20 ? 20 - s.size() : 0, '0') + s; };
    return pad(channelId) + ":" + pad(id);
}

const std::string kMarkerSuffix = std::string(" ") + kDeletedMarker;

std::string redContent(const std::string& text) {
    if (hasDeletedMarker(text)) return text;
    std::string out;
    for (char c : text) {
        if (c == '\n') out += kMarkerSuffix;
        out += c;
    }
    if (text.empty()) out += "(deleted)";
    return out + kMarkerSuffix;
}

void redEmbeds(json& m) {
    auto mark = [](json& obj, const char* key) {
        if (!obj.is_object()) return;
        auto it = obj.find(key);
        if (it != obj.end() && it->is_string() && !it->get_ref<const std::string&>().empty())
            *it = redContent(it->get<std::string>());
    };
    std::function<void(json&)> walk = [&](json& c) {
        if (c.is_array()) {
            for (auto& x : c) walk(x);
        } else if (c.is_object()) {
            if (c.value("type", 0) == 10) mark(c, "content");
            for (const char* k : {"components", "accessory"})
                if (c.contains(k)) walk(c[k]);
        }
    };
    if (m.contains("components")) walk(m["components"]);
    auto embeds = m.find("embeds");
    if (embeds == m.end() || !embeds->is_array()) return;
    for (auto& e : *embeds) {
        if (!e.is_object()) continue;
        mark(e, "title");
        mark(e, "description");
        if (e.contains("author")) mark(e["author"], "name");
        if (e.contains("footer")) mark(e["footer"], "text");
        if (e.contains("provider")) mark(e["provider"], "name");
        if (e.contains("fields") && e["fields"].is_array())
            for (auto& f : e["fields"]) {
                mark(f, "name");
                mark(f, "value");
            }
    }
}
}

std::string withHistory(const std::string& id, const std::string& content, bool lock = true) {
    if (hasDeletedMarker(content)) return content;
    std::optional<std::string> h;
    if (lock) h = editedContent(id);
    else h = editedContentLocked(id);
    return h ? *h : content;
}

std::optional<json> storedMessage(const std::string& channelId, const std::string& id, bool* channelLoaded) {
    std::string self;
    {
        std::lock_guard lk(mx);
        self = selfId;
    }
    auto path = phoenixDb(self);
    if (path.empty()) return std::nullopt;
    sqlite3* db = nullptr;
    std::optional<json> out;
    if (sqlite3_open_v2(path.u8string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 200);
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT v FROM messages WHERE k = ?", -1, &st, nullptr) == SQLITE_OK) {
            std::string key = rowKey(channelId, id);
            sqlite3_bind_text(st, 1, key.c_str(), (int)key.size(), SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_ROW) {
                auto p = (const uint8_t*)sqlite3_column_blob(st, 0);
                int n = sqlite3_column_bytes(st, 0);
                json m = p ? json::parse(p, p + n, nullptr, false) : json();
                if (m.is_object()) {
                    const std::pair<const char*, json> defaults[] = {
                        {"attachments", json::array()}, {"embeds", json::array()},
                        {"mentions", json::array()},    {"mention_roles", json::array()},
                        {"components", json::array()},  {"mention_everyone", false},
                        {"pinned", false},              {"tts", false},
                        {"edited_timestamp", nullptr},  {"flags", 0},
                        {"type", 0}};
                    for (auto& [k, v] : defaults)
                        if (!m.contains(k)) m[k] = v;
                    out = std::move(m);
                }
            }
            sqlite3_finalize(st);
        }
        if (!out && channelLoaded && sqlite3_prepare_v2(db, "SELECT 1 FROM messages WHERE k > ? AND k < ? LIMIT 1", -1, &st, nullptr) ==
                        SQLITE_OK) {
            std::string key = rowKey(channelId, id), prefix = key.substr(0, key.find(':') + 1);
            std::string end = prefix.substr(0, prefix.size() - 1) + ";";
            sqlite3_bind_text(st, 1, prefix.c_str(), (int)prefix.size(), SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, end.c_str(), (int)end.size(), SQLITE_TRANSIENT);
            if (channelLoaded) *channelLoaded = sqlite3_step(st) == SQLITE_ROW;
            sqlite3_finalize(st);
        }
    }
    if (db) sqlite3_close(db);
    return out;
}

std::optional<json> deletedView(const std::string& channelId, const std::string& id, bool* fromStore) {
    if (fromStore) *fromStore = true;
    bool channelLoaded = false;
    auto out = storedMessage(channelId, id, &channelLoaded);
    if (out) {
        (*out)["content"] = redContent(withHistory(id, out->value("content", std::string())));
        redEmbeds(*out);
    }
    if (!out) {
        std::lock_guard lk(mx);
        if (auto it = rawJson.find(id); it != rawJson.end()) {
            json m = json::parse(it->second, nullptr, false);
            if (m.is_object()) {
                m["content"] = redContent(withHistory(id, m.value("content", std::string()), false));
                redEmbeds(m);
                m.erase("nonce");
                out = std::move(m);
                if (fromStore) *fromStore = false;
                logf("MessageLogger: deleted message %s not saved by Phoenix yet (chat %s)", id.c_str(),
                     channelLoaded ? "loaded" : "not loaded");
            }
        }
    }
    return out;
}
void purgeStoredViews() {
    namespace fs = std::filesystem;
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(fs::path(buf) / L"Discord" / L"phoenix" / L"store", ec)) {
        fs::path dbPath = e.path() / L"cache.sqlite";
        if (!fs::exists(dbPath, ec)) continue;
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(dbPath.u8string().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            continue;
        }
        sqlite3_busy_timeout(db, 2000);
        std::vector<std::string> removeKeys;
        std::vector<std::pair<std::string, std::string>> updates;
        bool textValues = true;
        sqlite3_stmt* st = nullptr;
        const char* q = "SELECT k, v FROM messages WHERE instr(v, ?) > 0 OR instr(v, '\\u2800') > 0";
        if (sqlite3_prepare_v2(db, q, -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, kDeletedMarker, (int)kDeletedMarkerLen, SQLITE_STATIC);
            while (sqlite3_step(st) == SQLITE_ROW) {
                auto k = (const char*)sqlite3_column_text(st, 0);
                textValues = sqlite3_column_type(st, 1) == SQLITE_TEXT;
                auto p = (const uint8_t*)sqlite3_column_blob(st, 1);
                int len = sqlite3_column_bytes(st, 1);
                if (!k || !p) continue;
                json m = json::parse(p, p + len, nullptr, false);
                if (!m.is_object()) continue;
                std::string c = m.value("content", std::string());
                if (hasDeletedMarker(c)) {
                    removeKeys.push_back(k);
                } else {
                    std::string plain = stripEdited(c);
                    if (plain != c) {
                        m["content"] = plain;
                        updates.emplace_back(k, m.dump(-1, ' ', false, json::error_handler_t::replace));
                    }
                }
            }
            sqlite3_finalize(st);
        }
        if (!removeKeys.empty() || !updates.empty()) {
            sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr);
            if (sqlite3_prepare_v2(db, "DELETE FROM messages WHERE k = ?", -1, &st, nullptr) == SQLITE_OK) {
                for (auto& k : removeKeys) {
                    sqlite3_bind_text(st, 1, k.c_str(), (int)k.size(), SQLITE_TRANSIENT);
                    sqlite3_step(st);
                    sqlite3_reset(st);
                }
                sqlite3_finalize(st);
            }
            if (sqlite3_prepare_v2(db, "UPDATE messages SET v = ? WHERE k = ?", -1, &st, nullptr) == SQLITE_OK) {
                for (auto& [k, v] : updates) {
                    if (textValues) sqlite3_bind_text(st, 1, v.c_str(), (int)v.size(), SQLITE_TRANSIENT);
                    else sqlite3_bind_blob(st, 1, v.data(), (int)v.size(), SQLITE_TRANSIENT);
                    sqlite3_bind_text(st, 2, k.c_str(), (int)k.size(), SQLITE_TRANSIENT);
                    sqlite3_step(st);
                    sqlite3_reset(st);
                }
                sqlite3_finalize(st);
            }
            sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
            logf("MessageLogger: cleared %zu deleted and %zu edited messages from Phoenix's cache", removeKeys.size(),
                 updates.size());
        }
        sqlite3_close(db);
    }
}
}
