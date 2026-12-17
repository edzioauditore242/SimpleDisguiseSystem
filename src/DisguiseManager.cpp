#include "DisguiseManager.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Configuration.h"
#include "Logger.h"
#include "Notification.h"

namespace DisguiseManager {
    static bool g_playerWasInCombat = false;
    static bool g_pendingPostCombatEvaluate = false;
    static bool g_pendingSoftDiscover = false;

    static RE::FormID g_lastPlayerActivateRef = 0;
    static float g_lastPlayerActivateRealTime = -1.0f;
    static RE::TESObjectCELL* g_lastPlayerCell = nullptr;

    static float GetRealTimeSeconds() {
        using namespace std::chrono;
        static const auto start = steady_clock::now();
        return duration<float>(steady_clock::now() - start).count();
    }

    static float GetCurrentGameTimeSeconds() {
        auto calendar = RE::Calendar::GetSingleton();
        if (!calendar) return 0.0f;
        return calendar->GetCurrentGameTime() * 24.0f * 3600.0f;
    }

    static float RealSecondsToGameSeconds(float realSeconds) {
        auto calendar = RE::Calendar::GetSingleton();
        float timescale = 20.0f;
        if (calendar) {
            timescale = calendar->GetTimescale();
            if (timescale <= 0.0f) timescale = 20.0f;
        }
        return realSeconds * timescale;
    }

    static std::string GetFactionLabel(RE::TESFaction* faction) {
        if (!faction) return "<null>";
        const char* fullName = faction->GetFullName();
        if (fullName && fullName[0] != '\0') return fullName;
        const char* editorID = faction->GetFormEditorID();
        if (editorID && editorID[0] != '\0') return editorID;
        return std::format("FormID:{:08X}", faction->GetFormID());
    }

    static float GetDistance(RE::Actor* player, RE::TESObjectREFR* refr) {
        if (!player || !refr) return 999999.0f;
        const auto p = player->GetPosition();
        const auto r = refr->GetPosition();
        const float dx = p.x - r.x;
        const float dy = p.y - r.y;
        const float dz = p.z - r.z;
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    static bool IsWeaponDrawn(RE::Actor* actor) {
        if (!actor) return false;
        if (auto* state = actor->AsActorState()) {
            return state->IsWeaponDrawn();
        }
        return false;
    }

    static bool IsPlayerSneaking(RE::Actor* actor) { return actor && actor->IsSneaking(); }

    static bool IsDetectedByNpc(RE::Actor* npc, RE::Actor* player) {
        if (!npc || !player) return false;
        const std::int32_t level = npc->RequestDetectionLevel(player, RE::DETECTION_PRIORITY::kNormal);
        return level > 0;
    }

    static bool MatchesSuspicionStance(RE::Actor* player) {
        if (!player) return false;
        if (Configuration::SuspicionWeaponDrawn && IsWeaponDrawn(player)) return true;
        if (Configuration::SuspicionSneaking && IsPlayerSneaking(player)) return true;
        return false;
    }

    static int CountWornKeywords(RE::Actor* actor, const std::vector<std::string>& required) {
        if (!actor || required.empty()) return 0;
        int count = 0;
        std::vector<bool> found(required.size(), false);
        auto inv = actor->GetInventory([](RE::TESBoundObject& obj) { return obj.IsArmor(); });
        for (auto& [item, data] : inv) {
            if (!data.second->IsWorn()) continue;
            auto armor = item->As<RE::TESObjectARMO>();
            if (!armor) continue;
            for (size_t i = 0; i < required.size(); ++i) {
                if (!found[i] && armor->HasKeywordString(required[i])) {
                    found[i] = true;
                    count++;
                }
            }
        }
        return count;
    }

    static void AddFactionToActor(RE::Actor* actor, RE::TESFaction* faction, std::int8_t rank) {
        if (!actor || !faction) return;
        if (actor->IsInFaction(faction)) {
            auto currentRank = actor->GetFactionRank(faction, false);
            if (currentRank != rank) {
                actor->RemoveFromFaction(faction);
                actor->AddToFaction(faction, rank);
                if (Configuration::DebugMode) {
                    logger::info("Updated faction {} rank {} → {} on {}", GetFactionLabel(faction), currentRank, rank, actor->GetDisplayFullName());
                }
            }
            return;
        }
        actor->AddToFaction(faction, rank);
        if (Configuration::DebugMode) {
            logger::info("Added faction {} (rank {}) to {}", GetFactionLabel(faction), rank, actor->GetDisplayFullName());
        }
    }

    static void RemoveFactionFromActor(RE::Actor* actor, RE::TESFaction* faction) {
        if (!actor || !faction) return;
        if (actor->IsInFaction(faction)) {
            actor->RemoveFromFaction(faction);
            if (Configuration::DebugMode) {
                logger::info("Removed faction {} from {}", GetFactionLabel(faction), actor->GetDisplayFullName());
            }
        }
    }

    static RE::Actor* LookupActorByFormID(RE::FormID formID) {
        auto* form = RE::TESForm::LookupByID(formID);
        if (!form) return nullptr;
        return form->As<RE::Actor>();
    }

    static void ApplyAdd(ActiveDisguise& state, RE::TESFaction* faction, std::int8_t rank) {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player || !faction) return;
        AddFactionToActor(player, faction, rank);
        state.appliedActors.insert(player->GetFormID());
        if (Configuration::FollowerSupport) {
            auto processLists = RE::ProcessLists::GetSingleton();
            if (processLists) {
                for (auto& handle : processLists->highActorHandles) {
                    auto actor = handle.get();
                    if (actor && actor->IsPlayerTeammate()) {
                        AddFactionToActor(actor.get(), faction, rank);
                        state.appliedActors.insert(actor->GetFormID());
                    }
                }
            }
        }
    }

    static void ApplyRemoveTracked(ActiveDisguise& state) {
        if (!state.faction) {
            state.appliedActors.clear();
            return;
        }
        for (auto formID : state.appliedActors) {
            if (auto* actor = LookupActorByFormID(formID)) {
                RemoveFactionFromActor(actor, state.faction);
            }
        }
        state.appliedActors.clear();
    }

    static void CleanupDismissedFollowers(ActiveDisguise& state) {
        if (!state.faction || state.appliedActors.empty()) return;
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;
        const RE::FormID playerID = player->GetFormID();
        std::vector<RE::FormID> toErase;
        for (auto formID : state.appliedActors) {
            if (formID == playerID) continue;
            auto* actor = LookupActorByFormID(formID);
            if (!actor) {
                toErase.push_back(formID);
                continue;
            }
            if (!actor->IsPlayerTeammate()) {
                RemoveFactionFromActor(actor, state.faction);
                toErase.push_back(formID);
                if (Configuration::DebugMode) {
                    logger::info("Cleaned disguise faction {} from dismissed follower {}", GetFactionLabel(state.faction), actor->GetDisplayFullName());
                }
            }
        }
        for (auto id : toErase) state.appliedActors.erase(id);
    }

    static void SyncCurrentFollowers(ActiveDisguise& state, std::int8_t rank) {
        if (!Configuration::FollowerSupport || !state.isActive || !state.faction) return;
        auto processLists = RE::ProcessLists::GetSingleton();
        if (!processLists) return;
        for (auto& handle : processLists->highActorHandles) {
            auto actor = handle.get();
            if (!actor || !actor->IsPlayerTeammate()) continue;
            const auto id = actor->GetFormID();
            AddFactionToActor(actor.get(), state.faction, rank);
            if (!state.appliedActors.contains(id)) {
                state.appliedActors.insert(id);
                if (Configuration::DebugMode) {
                    logger::info("Added disguise faction {} to new follower {}", GetFactionLabel(state.faction), actor->GetDisplayFullName());
                }
            }
        }
    }

    static void ClearSuspicionTimer(ActiveDisguise& state, bool notifyClear) {
        if (state.suspicionAtGameTime > 0.0f) {
            if (Configuration::DebugMode) {
                logger::info("Suspicion timer cancelled for {}", GetFactionLabel(state.faction));
            }
            if (notifyClear) {
                Notification::Show("SuspicionClear");
            }
        }
        state.suspicionAtGameTime = -1.0f;
    }

    static void RemoveFactionAndLinked(RE::FormID triggerId, bool fromDiscover) {
        std::unordered_set<RE::FormID> toRemove;
        toRemove.insert(triggerId);

        for (auto& entry : Configuration::DisguiseEntries) {
            bool contains = false;
            for (auto& ft : entry.factions) {
                if (ft.faction && ft.faction->GetFormID() == triggerId) {
                    contains = true;
                    break;
                }
            }
            if (!contains) continue;
            for (auto& ft : entry.factions) {
                if (ft.faction) toRemove.insert(ft.faction->GetFormID());
            }
        }

        bool anyWasActive = false;
        for (auto id : toRemove) {
            auto it = ActiveDisguises.find(id);
            if (it == ActiveDisguises.end()) continue;
            auto& state = it->second;
            if (state.isActive) anyWasActive = true;
            ApplyRemoveTracked(state);
            state.isActive = false;
            state.removeAtGameTime = -1.0f;
            state.suspicionAtGameTime = -1.0f;
            state.itemTakeCount = 0;
            state.appliedRank = 0;
        }

        if (anyWasActive) {
            if (fromDiscover) {
                Notification::Show("Discovered");
            } else {
                Notification::Show("DisguiseOff");
            }
        }
    }

    static void SoftDiscover(RE::FormID triggerId) {
        if (Configuration::DebugMode) {
            logger::info("Soft discover triggered");
        }
        RemoveFactionAndLinked(triggerId, true);
        g_pendingSoftDiscover = true;

        std::thread([]() {
            std::this_thread::sleep_for(std::chrono::seconds(3));
            SKSE::GetTaskInterface()->AddTask([]() {
                if (!Configuration::EnableMod) return;
                if (!g_pendingSoftDiscover) return;

                auto player = RE::PlayerCharacter::GetSingleton();
                if (!player) return;

                if (player->IsInCombat()) {
                    g_pendingSoftDiscover = false;
                    if (Configuration::DebugMode) {
                        logger::info("Soft discover: combat started → stay discovered");
                    }
                    return;
                }

                g_pendingSoftDiscover = false;
                if (Configuration::DebugMode) {
                    logger::info("Soft discover: no combat → re-evaluating disguise");
                }
                Evaluate(false);
            });
        }).detach();
    }

    void RemoveAllActiveDisguises() {
        if (Configuration::DebugMode) {
            logger::info("Removing all active disguise factions (mod disabled or cleanup)");
        }
        bool any = false;
        for (auto& [formID, state] : ActiveDisguises) {
            if (state.faction && (state.isActive || state.removeAtGameTime > 0.0f || state.suspicionAtGameTime > 0.0f || !state.appliedActors.empty())) {
                ApplyRemoveTracked(state);
                if (state.isActive) any = true;
            }
            state.isActive = false;
            state.removeAtGameTime = -1.0f;
            state.suspicionAtGameTime = -1.0f;
            state.itemTakeCount = 0;
            state.appliedRank = 0;
        }
        if (any) {
            Notification::Show("DisguiseOff");
        }
    }

    static bool HasDetectedWatcher(RE::Actor* player, RE::TESFaction* faction) {
        if (!player || !faction) return false;
        auto processLists = RE::ProcessLists::GetSingleton();
        if (!processLists) return false;
        for (auto& handle : processLists->highActorHandles) {
            auto npc = handle.get();
            if (!npc || npc.get() == player) continue;
            if (npc->IsDead()) continue;
            if (npc->IsPlayerTeammate()) continue;
            if (!npc->IsInFaction(faction)) continue;
            if (npc->IsInCombat()) continue;
            if (!IsDetectedByNpc(npc.get(), player)) continue;
            return true;
        }
        return false;
    }

    static bool PassesSuspicionGates(RE::Actor* player, ActiveDisguise& state) {
        if (!player || !state.isActive || !state.faction) return false;
        if (state.removeAtGameTime > 0.0f) return false;
        if (player->IsInCombat()) return false;
        if (!MatchesSuspicionStance(player)) return false;
        if (!HasDetectedWatcher(player, state.faction)) return false;
        return true;
    }

    static bool PassesLootGates(RE::Actor* player, ActiveDisguise& state) {
        if (!player || !state.isActive || !state.faction) return false;
        if (state.removeAtGameTime > 0.0f) return false;
        if (player->IsInCombat()) return false;
        if (!HasDetectedWatcher(player, state.faction)) return false;
        return true;
    }

    struct FactionNeed {
        RE::TESFaction* faction = nullptr;
        std::string editorID;
        bool needed = false;
        std::int8_t bestRank = 0;
        int bestWorn = 0;
        int bestRequired = 0;
    };

    void Evaluate(bool isLoadEvaluation) {
        if (!Configuration::EnableMod) {
            if (Configuration::DebugMode) logger::info("Mod is disabled – skipping evaluation");
            return;
        }

        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;

        if (Configuration::DebugMode) {
            logger::info("=== Running Disguise Evaluation {}===", isLoadEvaluation ? "(LOAD) " : "");
        }

        const float now = GetCurrentGameTimeSeconds();
        std::unordered_map<RE::FormID, FactionNeed> needs;

        for (auto& entry : Configuration::DisguiseEntries) {
            for (auto& ft : entry.factions) {
                if (!ft.faction) continue;
                auto& n = needs[ft.faction->GetFormID()];
                n.faction = ft.faction;
                n.editorID = ft.editorID;
            }
        }

        for (auto& entry : Configuration::DisguiseEntries) {
            if (entry.keywords.empty() || entry.factions.empty()) continue;
            const int required = static_cast<int>(entry.keywords.size());
            const int worn = CountWornKeywords(player, entry.keywords);
            const bool conditionMet = (worn >= required);

            for (auto& ft : entry.factions) {
                if (!ft.faction) continue;
                auto& n = needs[ft.faction->GetFormID()];
                n.faction = ft.faction;
                n.editorID = ft.editorID;
                if (worn > n.bestWorn) {
                    n.bestWorn = worn;
                    n.bestRequired = required;
                }
                if (conditionMet) {
                    if (!n.needed || ft.rank > n.bestRank) n.bestRank = ft.rank;
                    n.needed = true;
                    n.bestWorn = worn;
                    n.bestRequired = required;
                }
            }
        }

        bool anyNewlyApplied = false;
        bool startedRemovalTimer = false;
        bool cancelledRemovalTimer = false;

        for (auto& [formID, n] : needs) {
            if (!n.faction) continue;
            auto& state = ActiveDisguises[formID];
            state.faction = n.faction;

            if (Configuration::DebugMode) {
                logger::info("Faction: {} | Best Worn: {}/{} | Condition: {} | Active: {} | Timer: {} | Suspicion: {} | Items: {} | Rank: {}", n.editorID, n.bestWorn, n.bestRequired, n.needed, state.isActive,
                             state.removeAtGameTime > 0.0f ? "YES" : "no", state.suspicionAtGameTime > 0.0f ? "YES" : "no", state.itemTakeCount, n.needed ? n.bestRank : state.appliedRank);
            }

            if (n.needed) {
                if (state.removeAtGameTime > 0.0f) {
                    state.removeAtGameTime = -1.0f;
                    cancelledRemovalTimer = true;
                    if (Configuration::DebugMode) logger::info("  → Cancelled removal timer");
                }

                const bool needApply = !state.isActive || !player->IsInFaction(n.faction) || state.appliedRank != n.bestRank;
                if (needApply) {
                    const bool wasInactive = !state.isActive;
                    ApplyAdd(state, n.faction, n.bestRank);
                    state.isActive = true;
                    state.appliedRank = n.bestRank;
                    if (wasInactive) {
                        state.itemTakeCount = 0;
                        anyNewlyApplied = true;
                    }
                } else {
                    CleanupDismissedFollowers(state);
                    SyncCurrentFollowers(state, n.bestRank);
                }
            } else {
                ClearSuspicionTimer(state, false);

                if (isLoadEvaluation) {
                    if (Configuration::DebugMode) {
                        logger::info("  → Load evaluation: condition not met → removing faction from player/followers");
                    }
                    RemoveFactionFromActor(player, n.faction);
                    if (Configuration::FollowerSupport) {
                        auto processLists = RE::ProcessLists::GetSingleton();
                        if (processLists) {
                            for (auto& handle : processLists->highActorHandles) {
                                auto actor = handle.get();
                                if (actor && actor->IsPlayerTeammate()) {
                                    RemoveFactionFromActor(actor.get(), n.faction);
                                }
                            }
                        }
                    }
                    ApplyRemoveTracked(state);
                    state.isActive = false;
                    state.removeAtGameTime = -1.0f;
                    state.suspicionAtGameTime = -1.0f;
                    state.itemTakeCount = 0;
                    state.appliedRank = 0;
                } else {
                    if (state.isActive && state.removeAtGameTime < 0.0f) {
                        const float gameDuration = RealSecondsToGameSeconds(Configuration::TimeoutDuration);
                        state.removeAtGameTime = now + gameDuration;
                        startedRemovalTimer = true;
                        if (Configuration::DebugMode) {
                            logger::info("  → Started removal timer ({:.0f} real sec ≈ {:.0f} game sec)", Configuration::TimeoutDuration, gameDuration);
                        }
                    }
                }
            }
        }

        // DisguiseOn: INI editor IDs only
        if (anyNewlyApplied && !isLoadEvaluation) {
            std::vector<std::string> allActive;
            std::unordered_set<RE::FormID> seen;

            for (auto& entry : Configuration::DisguiseEntries) {
                for (auto& ft : entry.factions) {
                    if (!ft.faction) continue;
                    const RE::FormID id = ft.faction->GetFormID();
                    if (seen.contains(id)) continue;

                    auto it = ActiveDisguises.find(id);
                    if (it == ActiveDisguises.end() || !it->second.isActive) continue;

                    seen.insert(id);
                    if (!ft.editorID.empty()) {
                        allActive.push_back(ft.editorID);
                    }
                }
            }

            if (!allActive.empty()) {
                Notification::ShowDisguiseOn(allActive);
            }
        }

        if (startedRemovalTimer && !isLoadEvaluation) {
            Notification::ShowRemovedArmor(static_cast<int>(Configuration::TimeoutDuration));
        }

        if (cancelledRemovalTimer && !isLoadEvaluation) {
            Notification::ShowRequippedArmor();
        }

        UpdateTimers();
        if (Configuration::DebugMode) logger::info("=== Evaluation finished ===");
    }

    void OnCombatEnd() {
        if (Configuration::DebugMode) logger::info("Combat ended → re-evaluating disguise");
        Evaluate(false);
    }

    void UpdateTimers() {
        if (!Configuration::EnableMod) return;

        const float now = GetCurrentGameTimeSeconds();
        auto player = RE::PlayerCharacter::GetSingleton();

        if (player) {
            auto* cell = player->GetParentCell();
            if (cell != g_lastPlayerCell) {
                const bool hadCell = g_lastPlayerCell != nullptr;
                g_lastPlayerCell = cell;

                if (hadCell && Configuration::EnableItemCounterResetOnCellChange) {
                    for (auto& [formID, state] : ActiveDisguises) {
                        if (state.itemTakeCount != 0) {
                            if (Configuration::DebugMode) {
                                logger::info("Cell change → reset item counter for {} (was {})", GetFactionLabel(state.faction), state.itemTakeCount);
                            }
                            state.itemTakeCount = 0;
                        }
                    }
                }
            }

            bool isInCombat = player->IsInCombat();
            if (g_pendingPostCombatEvaluate && !isInCombat) {
                g_pendingPostCombatEvaluate = false;
                g_playerWasInCombat = false;
                if (Configuration::DebugMode) logger::info("Pending post-combat evaluate → re-evaluating disguise");
                OnCombatEnd();
            } else if (g_playerWasInCombat && !isInCombat) {
                static float lastCombatEndTime = -9999.0f;
                if (now - lastCombatEndTime > 3.0f) {
                    lastCombatEndTime = now;
                    g_playerWasInCombat = false;
                    if (Configuration::DebugMode) logger::info("Player left combat → re-evaluating disguise");
                    OnCombatEnd();
                }
            } else {
                g_playerWasInCombat = isInCombat;
            }
        }

        for (auto& [formID, state] : ActiveDisguises) {
            if (state.isActive) {
                CleanupDismissedFollowers(state);
                SyncCurrentFollowers(state, state.appliedRank);
            }
        }

        std::vector<RE::FormID> removalExpired;
        for (auto& [formID, state] : ActiveDisguises) {
            if (state.isActive && state.removeAtGameTime > 0.0f && now >= state.removeAtGameTime) {
                removalExpired.push_back(formID);
            }
        }
        for (auto id : removalExpired) {
            if (Configuration::DebugMode) logger::info("Removal timer expired → removing faction (and linked)");
            RemoveFactionAndLinked(id, false);
        }

        if (!Configuration::EnableSuspicionTimer || !player) {
            for (auto& [formID, state] : ActiveDisguises) {
                ClearSuspicionTimer(state, false);
            }
        } else {
            const bool playerInCombat = player->IsInCombat();
            const bool stanceOk = MatchesSuspicionStance(player);
            std::vector<RE::FormID> suspicionExpired;

            for (auto& [formID, state] : ActiveDisguises) {
                if (!state.isActive || !state.faction) {
                    ClearSuspicionTimer(state, false);
                    continue;
                }
                if (state.removeAtGameTime > 0.0f) {
                    ClearSuspicionTimer(state, false);
                    continue;
                }
                if (playerInCombat || !stanceOk) {
                    ClearSuspicionTimer(state, true);
                    continue;
                }

                if (HasDetectedWatcher(player, state.faction)) {
                    if (state.suspicionAtGameTime < 0.0f) {
                        const float gameDuration = RealSecondsToGameSeconds(Configuration::SuspicionTimerDuration);
                        state.suspicionAtGameTime = now + gameDuration;
                        if (Configuration::DebugMode) {
                            logger::info("Suspicion timer started for {} ({:.0f} real sec)", GetFactionLabel(state.faction), Configuration::SuspicionTimerDuration);
                        }
                        Notification::Show("SuspicionStart");
                    } else if (now >= state.suspicionAtGameTime) {
                        suspicionExpired.push_back(formID);
                    }
                } else {
                    ClearSuspicionTimer(state, true);
                }
            }

            for (auto id : suspicionExpired) {
                if (Configuration::DebugMode) logger::info("Suspicion timer expired → removing faction (and linked)");
                RemoveFactionAndLinked(id, true);
            }
        }
    }

    class EquipEventSink : public RE::BSTEventSink<RE::TESEquipEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* ev, RE::BSTEventSource<RE::TESEquipEvent>*) override {
            if (!ev || !ev->actor) return RE::BSEventNotifyControl::kContinue;
            if (!Configuration::EnableMod) return RE::BSEventNotifyControl::kContinue;
            auto player = RE::PlayerCharacter::GetSingleton();
            if (ev->actor.get() != player) return RE::BSEventNotifyControl::kContinue;
            auto form = RE::TESForm::LookupByID(ev->baseObject);
            if (!form || !form->IsArmor()) return RE::BSEventNotifyControl::kContinue;
            if (Configuration::DebugMode) logger::info("Armor equip/unequip detected (equipped = {})", ev->equipped);
            SKSE::GetTaskInterface()->AddTask([]() { Evaluate(false); });
            return RE::BSEventNotifyControl::kContinue;
        }
    };
    static EquipEventSink g_equipSink;

    class HitEventSink : public RE::BSTEventSink<RE::TESHitEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* ev, RE::BSTEventSource<RE::TESHitEvent>*) override {
            if (!ev || !ev->cause || !ev->target) return RE::BSEventNotifyControl::kContinue;
            if (!Configuration::EnableMod) return RE::BSEventNotifyControl::kContinue;
            auto player = RE::PlayerCharacter::GetSingleton();
            if (ev->cause.get() != player) return RE::BSEventNotifyControl::kContinue;
            auto target = ev->target->As<RE::Actor>();
            if (!target || target->IsDead()) return RE::BSEventNotifyControl::kContinue;

            std::unordered_set<RE::FormID> toRemove;
            for (auto& entry : Configuration::DisguiseEntries) {
                bool targetInThisEntry = false;
                for (auto& ft : entry.factions) {
                    if (ft.faction && target->IsInFaction(ft.faction)) {
                        targetInThisEntry = true;
                        break;
                    }
                }
                if (!targetInThisEntry) continue;
                for (auto& ft : entry.factions) {
                    if (!ft.faction) continue;
                    auto id = ft.faction->GetFormID();
                    auto it = ActiveDisguises.find(id);
                    if (it != ActiveDisguises.end() && it->second.isActive) toRemove.insert(id);
                }
            }
            if (toRemove.empty()) return RE::BSEventNotifyControl::kContinue;

            if (Configuration::DebugMode) {
                logger::info("Player attacked member of active disguise faction → removing linked disguise faction(s)");
            }
            for (auto id : toRemove) {
                RemoveFactionAndLinked(id, true);
            }

            g_pendingPostCombatEvaluate = true;
            std::thread([]() {
                std::this_thread::sleep_for(std::chrono::seconds(4));
                SKSE::GetTaskInterface()->AddTask([]() {
                    if (!Configuration::EnableMod) return;
                    auto player = RE::PlayerCharacter::GetSingleton();
                    if (!player) return;
                    if (player->IsInCombat()) {
                        if (Configuration::DebugMode) logger::info("Post-hit check: still in combat → keep waiting");
                        return;
                    }
                    g_pendingPostCombatEvaluate = false;
                    if (Configuration::DebugMode) logger::info("Post-hit check: not in combat → re-evaluating");
                    Evaluate(false);
                });
            }).detach();

            return RE::BSEventNotifyControl::kContinue;
        }
    };
    static HitEventSink g_hitSink;

    class ContainerChangedSink : public RE::BSTEventSink<RE::TESContainerChangedEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* ev, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override {
            if (!ev || !Configuration::EnableMod || !Configuration::EnableItemRestriction) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto player = RE::PlayerCharacter::GetSingleton();
            if (!player) return RE::BSEventNotifyControl::kContinue;

            const auto playerID = player->GetFormID();
            if (ev->newContainer != playerID) return RE::BSEventNotifyControl::kContinue;
            if (ev->oldContainer == playerID) return RE::BSEventNotifyControl::kContinue;
            if (ev->itemCount <= 0) return RE::BSEventNotifyControl::kContinue;

            if (RE::UI::GetSingleton() && RE::UI::GetSingleton()->IsMenuOpen(RE::BarterMenu::MENU_NAME)) {
                return RE::BSEventNotifyControl::kContinue;
            }

            // Allowlist: ignore ingredients / gold / custom allowed items
            if (Configuration::IsItemAllowlisted(ev->baseObj)) {
                if (Configuration::DebugMode) {
                    logger::info("  Item take ignored (allowlisted) base={:08X}", ev->baseObj);
                }
                return RE::BSEventNotifyControl::kContinue;
            }

            if (Configuration::DebugMode) {
                logger::info("ContainerChanged → player gained item (old={:08X}, base={:08X}, count={})", ev->oldContainer, ev->baseObj, ev->itemCount);
            }

            bool anyActive = false;
            for (auto& [formID, state] : ActiveDisguises) {
                if (!state.isActive) continue;
                anyActive = true;

                if (!PassesLootGates(player, state)) {
                    if (Configuration::DebugMode) {
                        logger::info("  Item take ignored for {} (need detected, not combat, no timeout)", GetFactionLabel(state.faction));
                    }
                    continue;
                }

                state.itemTakeCount += 1;
                if (Configuration::DebugMode) {
                    logger::info("Item take counted for {} → {} / limit {}", GetFactionLabel(state.faction), state.itemTakeCount, Configuration::ItemRestrictionLimit);
                }

                const int limit = Configuration::ItemRestrictionLimit;
                if (limit <= 0 || state.itemTakeCount > limit) {
                    SoftDiscover(formID);
                    break;
                }

                Notification::ShowItemTaken(limit - state.itemTakeCount);
                break;
            }

            if (Configuration::DebugMode && !anyActive) {
                logger::info("  Item take ignored (no active disguise)");
            }

            return RE::BSEventNotifyControl::kContinue;
        }
    };
    static ContainerChangedSink g_containerSink;

    class ActivateEventSink : public RE::BSTEventSink<RE::TESActivateEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* ev, RE::BSTEventSource<RE::TESActivateEvent>*) override {
            if (!ev || !ev->objectActivated || !ev->actionRef) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto player = RE::PlayerCharacter::GetSingleton();
            if (!player || ev->actionRef.get() != player) {
                return RE::BSEventNotifyControl::kContinue;
            }

            g_lastPlayerActivateRef = ev->objectActivated->GetFormID();
            g_lastPlayerActivateRealTime = GetRealTimeSeconds();

            if (Configuration::DebugMode) {
                logger::info("Player activated ref {:08X}", g_lastPlayerActivateRef);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };
    static ActivateEventSink g_activateSink;

    class LockChangedSink : public RE::BSTEventSink<RE::TESLockChangedEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESLockChangedEvent* ev, RE::BSTEventSource<RE::TESLockChangedEvent>*) override {
            if (!ev || !ev->lockedObject) return RE::BSEventNotifyControl::kContinue;
            if (!Configuration::EnableMod || !Configuration::EnableItemRestriction) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto player = RE::PlayerCharacter::GetSingleton();
            if (!player) return RE::BSEventNotifyControl::kContinue;

            auto* refr = ev->lockedObject.get();
            if (!refr) return RE::BSEventNotifyControl::kContinue;

            auto* lock = refr->GetLock();
            if (!lock || lock->IsLocked()) {
                return RE::BSEventNotifyControl::kContinue;
            }

            const RE::FormID refID = refr->GetFormID();
            const float nowR = GetRealTimeSeconds();
            const bool recentActivate = (refID == g_lastPlayerActivateRef && (nowR - g_lastPlayerActivateRealTime) <= 2.0f);

            const float dist = GetDistance(player, refr);
            const bool closeEnough = dist <= 200.0f;

            if (!recentActivate && !closeEnough) {
                if (Configuration::DebugMode && dist < 500.0f) {
                    logger::info("LockChanged ignored (not player unlock) ref={:08X} dist={:.0f}", refID, dist);
                }
                return RE::BSEventNotifyControl::kContinue;
            }

            for (auto& [formID, state] : ActiveDisguises) {
                if (!PassesLootGates(player, state)) continue;

                if (Configuration::DebugMode) {
                    logger::info("Player unlock while detected by {} → soft discover", GetFactionLabel(state.faction));
                }
                SoftDiscover(formID);
                break;
            }

            return RE::BSEventNotifyControl::kContinue;
        }
    };
    static LockChangedSink g_lockSink;

    static void ScheduleTimerCheck() {
        std::thread([]() {
            std::this_thread::sleep_for(std::chrono::seconds(3));
            SKSE::GetTaskInterface()->AddTask([]() {
                UpdateTimers();
                ScheduleTimerCheck();
            });
        }).detach();
    }

    void Register() {
        auto source = RE::ScriptEventSourceHolder::GetSingleton();
        if (source) {
            source->AddEventSink<RE::TESEquipEvent>(&g_equipSink);
            source->AddEventSink<RE::TESHitEvent>(&g_hitSink);
            source->AddEventSink<RE::TESContainerChangedEvent>(&g_containerSink);
            source->AddEventSink<RE::TESActivateEvent>(&g_activateSink);
            source->AddEventSink<RE::TESLockChangedEvent>(&g_lockSink);
            logger::info("Equip + Hit + Container + Activate + Lock event sinks registered");
        }
        ScheduleTimerCheck();
        logger::info("Automatic timer checker started");
        logger::info("DisguiseManager fully registered");
    }
}