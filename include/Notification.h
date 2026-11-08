#pragma once

#include <string>
#include <vector>

namespace Notification {
    void Load();
    void Show(const std::string& key);
    void ShowDisguiseOn(const std::vector<std::string>& factionEditorIDs);
    void ShowItemTaken(int remaining);
    void ShowRemovedArmor(int timeRemainingSeconds);
    void ShowRequippedArmor();
}