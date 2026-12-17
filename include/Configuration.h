#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_set>
#include <vector>

namespace Configuration {
    struct FactionTarget {
        std::string editorID;
        std::int8_t rank = 0;
        RE::TESFaction* faction = nullptr;
    };

    struct DisguiseEntry {
        std::vector<std::string> keywords;
        std::vector<FactionTarget> factions;
    };

    inline bool EnableMod = true;
    inline float TimeoutDuration = 5.0f;
    inline bool FollowerSupport = true;
    inline bool DebugMode = false;

    inline bool EnableSuspicionTimer = false;
    inline float SuspicionTimerDuration = 5.0f;
    inline bool SuspicionWeaponDrawn = true;
    inline bool SuspicionSneaking = true;

    inline bool EnableNotifications = true;

    inline bool EnableItemRestriction = false;
    inline int ItemRestrictionLimit = 3;
    inline bool EnableItemCounterResetOnCellChange = true;

    // Item restriction allowlist
    inline std::vector<std::string> AllowlistKeywords;
    inline std::vector<std::string> AllowlistEditorIDs;
    inline std::unordered_set<RE::FormID> AllowlistFormIDs;

    inline std::vector<DisguiseEntry> DisguiseEntries;
    inline std::filesystem::path IniPath;

    void Load();
    void ResolveForms();
    bool IsItemAllowlisted(RE::FormID baseFormID);
}