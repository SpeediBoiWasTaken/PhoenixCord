#pragma once
#include <string>

namespace pc {
void queueRemoval(const std::string& id, const std::string& channelId, const std::string& guildId);
void queueUpdate(const std::string& id, std::string messageJson);
}
