#pragma once
#include <deque>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"

namespace pc::ml {
struct Edit {
    std::string timestamp, content;
};

struct Entry {
    std::string id, channelId, guildId, authorId, authorName, content, timestamp;
    bool bot = false;
    bool deleted = false;
    std::vector<std::string> attachments;
    std::vector<std::string> deletedAttachments;
    std::vector<Edit> edits;
};

std::vector<Entry> history();
void clearHistory(const std::string& messageId);

bool isDeleted(uint64_t id);
bool hasEdits(uint64_t id);
bool keepOwnDeletes();
void clearEdits(uint64_t id);
void purgeStoredViews();
std::optional<std::string> editedContent(const std::string& id);
void snapshot(uint64_t channelId, uint64_t id);
void removeFromChat(uint64_t id);

std::optional<nlohmann::json> deletedView(const std::string& channelId, const std::string& id, bool* fromStore = nullptr);
}
