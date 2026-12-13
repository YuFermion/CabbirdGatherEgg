#pragma once

#include "il2cpp_runtime.hpp"
#include "settings.hpp"

#include <cabbird/sdk/services/player_motion.h>
#include <cabbird/sdk/services/unity.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gather_egg {

enum class EnginePhase : std::uint8_t {
    Idle = 0,
    Syncing = 1,
    Teleporting = 2,
    Settling = 3,
    Collecting = 4,
    Returning = 5,
    Completed = 6,
    BagFull = 7,
    Stopped = 8,
    Error = 9
};

enum class EngineCommand : std::uint8_t {
    None = 0,
    ToggleRun = 1,
    Start = 2,
    Stop = 3,
    Rescan = 4
};

struct EngineStatus {
    EnginePhase phase{EnginePhase::Idle};
    std::int32_t sceneId{};
    std::uint32_t totalEggs{};
    std::uint32_t rareEggs{};
    std::uint32_t matchingEggs{};
    std::uint32_t collectedCount{};
    std::uint32_t skippedCount{};
    std::uint32_t remainingCount{};
    std::int32_t bagEggCount{-1};
    std::int32_t currentEggId{};
    std::string currentEggName;
    bool currentEggRare{};
    bool running{};
    bool worldReady{};
    bool hasRemoteSync{};
};

class EggEngine final {
public:
    static constexpr const char* kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
    static constexpr const char* kScene = "Azur.Gameplay.World.Service.SceneService";
    static constexpr const char* kMap = "Azur.Gameplay.World.Service.Map.MapService";
    static constexpr const char* kWorldMapMgr = "Azur.Gameplay.World.WorldMapMgr";
    static constexpr const char* kWorldAoiMgr = "Lens.Gameplay.Modules.Azur.WorldAOIMgr";
    static constexpr const char* kObjectType = "Lens.Gameplay.Modules.Azur.EWorldObjectType";
    static constexpr const char* kWireInteractType = "Protocal.Cs.WorldObjInteractType";
    static constexpr const char* kErrCodeType = "Protocal.ErrCode.ErrCodeType";
    static constexpr const char* kEntityMgr = "Lens.Gameplay.Modules.BigWorld.EntityManager";
    static constexpr const char* kEntityHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
    static constexpr const char* kEntity = "Lens.Gameplay.Modules.BigWorld.Entity";
    static constexpr const char* kBaseData = "Lens.Gameplay.Modules.BigWorld.BaseData";
    static constexpr const char* kObjServerData = "Azur.Gameplay.World.Service.Map.ObjectServerData";
    static constexpr const char* kObjCfgData = "Azur.Gameplay.Table.WorldMapObjCfgData";
    static constexpr const char* kNavMeshMgr = "Lens.Gameplay.Modules.BigWorld.NavMeshManager";
    static constexpr const char* kUiMgr = "Azur.Gameplay.UI.UIManager";
    static constexpr const char* kPlayerMgr = "Azur.Gameplay.PlayerModule.PlayerManager";
    static constexpr const char* kMyPlayerData = "Azur.Gameplay.PlayerModule.MyPlayerData";
    static constexpr const char* kPetStore = "Lens.Gameplay.UI.PetStore";
    static constexpr const char* kEggTakeupProc = "Azur.Gameplay.World.EggTakeupProcessor";

    void BindServices(const CabbirdUnityPlayerTeleportServiceV1* teleport,
                      const CabbirdUnityPlayerMotionServiceV1* motion) noexcept {
        teleport_ = teleport;
        motion_ = motion;
    }

    void Tick(const CabbirdIl2CppApiV2& api, const CabbirdUnityPlayerSnapshotV1& player,
              const Settings& settings, EngineCommand command, EngineStatus& outStatus,
              std::string& outWarning) {
        rt::Runtime r(api, &cache_);

        if (command == EngineCommand::Stop) {
            StopRun(r, EnginePhase::Stopped, false);
        }

        const bool playerOk = PlayerValid(player);
        auto* world = r.TryMethod(kWorld, "get_Instance", kWorld, {}, true)
                          ? r.Invoke(r.Method(kWorld, "get_Instance", kWorld, {}, true))
                          : nullptr;
        auto* service = r.TryMethod(kWorld, "get_service", kScene, {}, true)
                            ? r.Invoke(r.Method(kWorld, "get_service", kScene, {}, true))
                            : nullptr;
        auto* map = service ? r.Ref(service, "map", kMap) : nullptr;
        const bool inScene = service && r.PropertyValue<bool>(service, "inScene");
        const bool scenePrepared = map && IsScenePrepared(r, map);
        const bool loading = IsGameLoading(r);
        const std::int32_t city = world ? r.PropertyValue<std::int32_t>(world, "CurWorldId") : 0;

        const double now = TryGameTime(r).value_or(lastTime_);
        if (city != city_ || (now > 0.0 && lastTime_ > 0.0 && now + 1.0 < lastTime_)) {
            const bool wasRunning = IsRunActive();
            ResetScene(r);
            city_ = city;
            if (wasRunning) {
                phase_ = EnginePhase::Error;
                outWarning = "Scene changed while collecting Kibo eggs; stopped automatically";
            }
        }
        lastTime_ = now;

        // Maintain hold if currently active, even briefly across minor transitions, or release on invalid scene.
        if (!playerOk || !world || !map || !inScene || !scenePrepared || loading || city <= 0) {
            if (!IsRunActive()) {
                ReleaseHold();
            }
            outStatus = BuildStatus(settings, false);
            return;
        }

        BindEnums(r);
        PollReplies(r, settings, now, outWarning);

        // Auto-close reward popups during an active run and briefly after completion so UI never blocks progress.
        if (settings.autoClosePopups != 0 && (IsRunActive() || now < popupGraceUntil_)) {
            CloseRewardPopups(r, now);
        }

        const bool ready = WorldReady(r, map, IsRunActive());
        if (!ready) {
            if (holdHandle_.id != 0u) {
                MaintainHold(player);
            }
            outStatus = BuildStatus(settings, false);
            return;
        }

        // Periodically read current egg bag count (lightweight read every ~1.0s).
        if (now >= nextBagReadAt_) {
            nextBagReadAt_ = now + 1.0;
            bagEggCount_ = ReadBagEggCount(r);
        }

        // Update remote sync status and periodic passive map scan when idle.
        hasRemoteSync_ = HasRemoteDynamicData(r, map, city);
        if (!IsRunActive()) {
            if (!idleRemoteRequested_) {
                idleRemoteRequested_ = true;
                if (!hasRemoteSync_) {
                    RequestRemoteEggSync(r, map, city, false);
                }
            }
            const bool remoteJustArrived = hasRemoteSync_ && !passiveScanHadRemote_;
            if (command == EngineCommand::Rescan) {
                RequestRemoteEggSync(r, map, city, true);
                hasRemoteSync_ = HasRemoteDynamicData(r, map, city);
                passiveScanHadRemote_ = false;
                nextPassiveScanAt_ = now + 0.35;
                RebuildMapEggs(r, map, city, now);
            } else if (remoteJustArrived || now >= nextPassiveScanAt_) {
                RebuildMapEggs(r, map, city, now);
                passiveScanHadRemote_ = hasRemoteSync_;
                nextPassiveScanAt_ = now + (hasRemoteSync_ ? 5.0 : 1.0);
            }
        }

        // Interpret Start / ToggleRun commands.
        if (command == EngineCommand::ToggleRun) {
            if (IsRunActive()) {
                StopRun(r, EnginePhase::Stopped, false);
            } else {
                command = EngineCommand::Start;
            }
        }

        if (command == EngineCommand::Start) {
            BeginRun(r, map, player, settings, city, now, outWarning);
        }

        if (IsRunActive()) {
            StepActiveRun(r, map, player, settings, city, now, outWarning);
        }

        outStatus = BuildStatus(settings, true);
    }

    // Must be called from Game stop cleanup before Unload.
    void CleanupGame(const CabbirdIl2CppApiV2& api) noexcept {
        try {
            rt::Runtime r(api, &cache_);
            ResetScene(r);
        } catch (...) {
            ReleaseHold();
        }
        cache_.Clear();
        eggMetaCache_.clear();
        enumsBound_ = false;
        city_ = 0;
    }

    // Lifecycle-domain fallback if Game stop cleanup did not run.
    bool ReleaseHandlesLifecycle(const CabbirdIl2CppServiceV2* il2cpp) noexcept {
        bool ok = true;
        ReleaseHold();
        for (auto& req : activeReplies_) {
            if (req && !req->inbox.Release(il2cpp)) ok = false;
        }
        activeReplies_.clear();
        phase_ = EnginePhase::Idle;
        return ok;
    }

private:
    struct EggMeta {
        std::string name;
        bool rare{};
    };

    struct EggNode {
        std::int32_t id{};
        std::int32_t spawnerId{};
        rt::Vec3 position{};
        std::string name;
        bool rare{};
        bool dynamic{};
        bool live{};
    };

    struct ReplyTask {
        std::int32_t mapId{};
        double sentAt{};
        rt::ReplyInbox inbox;
    };

    static bool PlayerValid(const CabbirdUnityPlayerSnapshotV1& player) noexcept {
        return (player.flags & CABBIRD_UNITY_PLAYER_V1_VALID) != 0u &&
               std::isfinite(player.position[0]) && std::isfinite(player.position[1]) &&
               std::isfinite(player.position[2]);
    }

    static bool ValidPos(const rt::Vec3& p) noexcept {
        return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) &&
               std::abs(p.x) < 20000.0f && std::abs(p.z) < 20000.0f &&
               p.y > -500.0f && p.y < 3000.0f &&
               !(p.x == 0.0f && p.y == 0.0f && p.z == 0.0f);
    }

    static double DistanceSq(const rt::Vec3& a, const rt::Vec3& b) noexcept {
        const double dx = static_cast<double>(a.x) - b.x;
        const double dy = static_cast<double>(a.y) - b.y;
        const double dz = static_cast<double>(a.z) - b.z;
        return dx * dx + dy * dy + dz * dz;
    }

    static rt::Vec3 PlayerPos(const CabbirdUnityPlayerSnapshotV1& player) noexcept {
        return {static_cast<float>(player.position[0]),
                static_cast<float>(player.position[1]),
                static_cast<float>(player.position[2])};
    }

    static std::optional<double> TryGameTime(rt::Runtime& r) noexcept {
        try {
            const auto value = r.Value<float>(
                r.Invoke(r.Method("UnityEngine.Time", "get_realtimeSinceStartup", "System.Single", {}, true)));
            if (std::isfinite(value) && value >= 0.0f) return static_cast<double>(value);
        } catch (...) {}
        return std::nullopt;
    }

    static bool IsGameLoading(rt::Runtime& r) noexcept {
        try {
            if (const auto* inLoading =
                    r.TryMethod("Azur.Gameplay.Flows.GameFlow", "get_inLoading", "System.Boolean", {}, true)) {
                return r.Value<bool>(r.Invoke(inLoading));
            }
        } catch (...) {}
        return false;
    }

    static bool IsScenePrepared(rt::Runtime& r, rt::Object* map) noexcept {
        try {
            if (const auto* prepared = r.TryMethod(kMap, "get_IsScenePrepared", "System.Boolean")) {
                return r.Value<bool>(r.Invoke(prepared, map));
            }
            return true;
        } catch (...) {
            return false;
        }
    }

    static bool WorldReady(rt::Runtime& r, rt::Object* map, bool allowRewardUi) noexcept {
        try {
            if (!IsScenePrepared(r, map)) return false;
            if (const auto* getStory =
                    r.TryMethod(kWorld, "get_StoryMgr", "Lens.Gameplay.Story.StoryManager", {}, true)) {
                if (auto* story = r.Invoke(getStory)) {
                    if (const auto* playing = r.TryMethod(r.ClassOf(story), "get_IsPlaying", "System.Boolean")) {
                        if (r.Value<bool>(r.Invoke(playing, story))) return false;
                    }
                }
            }
            if (!allowRewardUi) {
                if (const auto* blocked = r.TryMethod("Lens.Gameplay.Modules.Azur.WorldAdapter",
                                                      "IsBlockBattleByUI", "System.Boolean", {}, true)) {
                    if (r.Value<bool>(r.Invoke(blocked))) return false;
                }
            }
            if (const auto* procRunning = r.TryMethod(kEggTakeupProc, "get_IsRunning", "System.Boolean", {}, true)) {
                if (r.Value<bool>(r.Invoke(procRunning))) return false;
            }
            return true;
        } catch (...) {
            return false;
        }
    }

    static std::optional<rt::Vec3> TryReadVector3(const rt::Runtime& r, rt::Object* boxed) noexcept {
        if (!boxed) return std::nullopt;
        try {
            const auto vec = r.Value<rt::Vec3>(boxed, "UnityEngine.Vector3");
            if (!ValidPos(vec)) return std::nullopt;
            return vec;
        } catch (...) {
            return std::nullopt;
        }
    }

    static rt::Object* TableRow(rt::Runtime& r, const char* owner, const char* rowType, std::int32_t id) noexcept {
        if (id <= 0) return nullptr;
        try {
            auto key = id;
            if (const auto* get2 = r.TryMethod(owner, "GetData", rowType, {"System.Int32", "System.Boolean"}, true)) {
                bool showError = false;
                auto* row = r.Invoke(get2, nullptr, {&key, &showError});
                if (row && r.PropertyValue<std::int32_t>(row, "id") == id) return row;
                return nullptr;
            }
            if (const auto* get1 = r.TryMethod(owner, "GetData", rowType, {"System.Int32"}, true)) {
                auto* row = r.Invoke(get1, nullptr, {&key});
                if (row && r.PropertyValue<std::int32_t>(row, "id") == id) return row;
            }
        } catch (...) {}
        return nullptr;
    }

    static std::string ReadLangString(rt::Runtime& r, rt::Object* langObj) noexcept {
        if (!langObj) return {};
        try {
            if (r.TypeName(langObj) == "System.String") {
                return r.ReadString(langObj).value_or(std::string{});
            }
            if (const auto* getVal = r.TryMethod(r.ClassOf(langObj), "get_value", "System.String")) {
                auto* strObj = r.Invoke(getVal, langObj);
                return r.ReadString(strObj).value_or(std::string{});
            }
        } catch (...) {}
        return {};
    }

    bool IsRunActive() const noexcept {
        return phase_ == EnginePhase::Syncing || phase_ == EnginePhase::Teleporting ||
               phase_ == EnginePhase::Settling || phase_ == EnginePhase::Collecting ||
               phase_ == EnginePhase::Returning;
    }

    void BindEnums(rt::Runtime& r) {
        if (enumsBound_) return;
        kiboEggType_ = r.TryEnum(kObjectType, "KiboEgg");
        interactNormal_ = r.TryEnum(kWireInteractType, "InteractNormal");
        errBagFull1_ = r.TryEnum(kErrCodeType, "ErrCodePetEggBagFull");
        errBagFull2_ = r.TryEnum(kErrCodeType, "ErrCodeEggBagNumIsMax");
        errTooFar_ = r.TryEnum(kErrCodeType, "ErrCodeInteractDistanceTooFar");
        try {
            if (auto* cls = r.TryClass("Azur.Gameplay.Table.TDPetEggTable")) {
                if (auto* f = r.TryField(cls, "KiboEggRareMin", "System.Int32", true)) {
                    rareMin_ = r.Static<std::int32_t>(f);
                }
            }
        } catch (...) {}
        enumsBound_ = true;
    }

    static bool IsObjectActive(rt::Runtime& r, rt::Object* map, std::int32_t id) noexcept {
        try {
            auto arg = id;
            return r.Value<bool>(
                r.Invoke(r.Method(kMap, "IsObjectActive", "System.Boolean", {"System.Int32"}), map, {&arg}));
        } catch (...) {
            return false;
        }
    }

    static bool IsObjectComplete(rt::Runtime& r, rt::Object* map, std::int32_t id) noexcept {
        try {
            auto arg = id;
            if (r.Value<bool>(r.Invoke(r.Method(kMap, "IsObjectComplete", "System.Boolean", {"System.Int32"}), map,
                                       {&arg}))) {
                return true;
            }
            if (const auto* getSvr = r.TryMethod(kMap, "GetServerData", kObjServerData, {"System.Int32"})) {
                if (auto* svr = r.Invoke(getSvr, map, {&arg})) {
                    if (r.Read<bool>(svr, "complete", "System.Boolean")) return true;
                }
            }
        } catch (...) {}
        return false;
    }

    static bool HasRemoteDynamicData(rt::Runtime& r, rt::Object* map, std::int32_t city) noexcept {
        try {
            if (const auto* hasFn = r.TryMethod(kMap, "HasRemoteDynamicData", "System.Boolean", {"System.Int32"})) {
                auto arg = city;
                return r.Value<bool>(r.Invoke(hasFn, map, {&arg}));
            }
        } catch (...) {}
        return false;
    }

    void RequestRemoteEggSync(rt::Runtime& r, rt::Object* map, std::int32_t city, bool forceRefresh) noexcept {
        if (!kiboEggType_ || city <= 0 || !map) return;
        try {
            const auto* getRemote = r.TryMethod(
                kMap, "GetRemoteDynamicObjectsIdByType", "System.Void",
                {"System.Int32", kObjectType, "System.Action<System.Collections.Generic.List<System.Int32>>"});
            if (!getRemote) return;

            // Skip if an async remote request for this scene is already in flight.
            if (auto* cbField = r.TryField(r.ClassOf(map), "m_RemoteDynamicCallbacks", "@ref")) {
                if (auto* callbacks = r.Read<rt::Object*>(map, cbField)) {
                    auto cityArg = city;
                    if (const auto* contains =
                            r.TryMethod(r.ClassOf(callbacks), "ContainsKey", "System.Boolean", {"System.Int32"});
                        contains && r.Value<bool>(r.Invoke(contains, callbacks, {&cityArg}))) {
                        if (const auto* getItem =
                                r.TryMethod(r.ClassOf(callbacks), "get_Item", "@ref", {"System.Int32"})) {
                            if (auto* list = r.Invoke(getItem, callbacks, {&cityArg})) {
                                if (r.PropertyValue<std::int32_t>(list, "Count") > 0) {
                                    return;
                                }
                            }
                        }
                        if (const auto* removeKey =
                                r.TryMethod(r.ClassOf(callbacks), "Remove", "System.Boolean", {"System.Int32"})) {
                            static_cast<void>(r.Invoke(removeKey, callbacks, {&cityArg}));
                        }
                    }
                }
            }

            if (forceRefresh) {
                for (const char* cacheFieldName : {"m_RemoteDynamicObjCache", "m_RemoteServerDataCache"}) {
                    try {
                        if (auto* f = r.TryField(r.ClassOf(map), cacheFieldName, "@ref")) {
                            if (auto* dict = r.Read<rt::Object*>(map, f)) {
                                if (const auto* removeKey =
                                        r.TryMethod(r.ClassOf(dict), "Remove", "System.Boolean", {"System.Int32"})) {
                                    auto cityArg = city;
                                    static_cast<void>(r.Invoke(removeKey, dict, {&cityArg}));
                                }
                            }
                        }
                    } catch (...) {}
                }
            }

            auto cityArg = city;
            auto typeArg = *kiboEggType_;
            r.Invoke(getRemote, map, {&cityArg, &typeArg, nullptr});
        } catch (...) {}
    }

    static std::int32_t ReadBagEggCount(rt::Runtime& r) noexcept {
        try {
            const auto* getPlayerMgr = r.TryMethod(kWorld, "get_playerMgr", kPlayerMgr, {}, true);
            if (!getPlayerMgr) return -1;
            auto* playerMgr = r.Invoke(getPlayerMgr);
            if (!playerMgr) return -1;
            const auto* getMyPlayer = r.TryMethod(r.ClassOf(playerMgr), "get_myPlayerData", kMyPlayerData);
            if (!getMyPlayer) return -1;
            auto* myPlayer = r.Invoke(getMyPlayer, playerMgr);
            if (!myPlayer) return -1;
            const auto* getPetData = r.TryMethod(r.ClassOf(myPlayer), "get_petData", kPetStore);
            if (!getPetData) return -1;
            auto* petStore = r.Invoke(getPetData, myPlayer);
            if (!petStore) return -1;
            const auto* getAllEgg = r.TryMethod(
                r.ClassOf(petStore), "GetAllEgg",
                "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.PetEggData>");
            if (!getAllEgg) return -1;
            auto* eggDict = r.Invoke(getAllEgg, petStore);
            if (!eggDict) return -1;
            return r.PropertyValue<std::int32_t>(eggDict, "Count");
        } catch (...) {
            return -1;
        }
    }

    EggMeta ResolveEggMeta(rt::Runtime& r, std::int32_t spawnerId) noexcept {
        if (spawnerId <= 0) return {};
        if (const auto it = eggMetaCache_.find(spawnerId); it != eggMetaCache_.end()) {
            return it->second;
        }

        EggMeta meta{};
        try {
            auto* spawner = TableRow(r, "Azur.Gameplay.Table.TDWorldSpawnerTable",
                                     "Azur.Gameplay.Table.TDWorldSpawner", spawnerId);
            if (spawner) {
                meta.name = ReadLangString(r, r.GetProperty(spawner, "name",
                                                            "Lens.Gameplay.Modules.BigWorld.Config.LangString"));
                const auto resourceId = r.PropertyValue<std::int32_t>(spawner, "resourceId");
                if (resourceId > 0) {
                    if (const auto* isRareFn = r.TryMethod("Azur.Gameplay.Table.TDPetEggTable",
                                                           "IsRareKiboEggByWorldItemId", "System.Boolean",
                                                           {"System.Int32"}, true)) {
                        auto resArg = resourceId;
                        meta.rare = r.Value<bool>(r.Invoke(isRareFn, nullptr, {&resArg}));
                    }
                    if (const auto* getByItem = r.TryMethod("Azur.Gameplay.Table.TDPetEggTable",
                                                            "GetDataByWorldItemId",
                                                            "Azur.Gameplay.Table.TDPetEgg",
                                                            {"System.Int32"}, true)) {
                        auto resArg = resourceId;
                        if (auto* eggRow = r.Invoke(getByItem, nullptr, {&resArg})) {
                            const auto eggId = r.PropertyValue<std::int32_t>(eggRow, "id");
                            if (eggId > 0) {
                                const auto eggName = ReadLangString(
                                    r, r.GetProperty(eggRow, "name",
                                                     "Lens.Gameplay.Modules.BigWorld.Config.LangString"));
                                if (!eggName.empty()) meta.name = eggName;
                                if (!meta.rare && rareMin_ > 0) {
                                    const auto rareVal = r.PropertyValue<std::int32_t>(eggRow, "rare");
                                    if (rareVal >= rareMin_) meta.rare = true;
                                }
                            }
                        }
                    }
                }
            }
        } catch (...) {}

        eggMetaCache_[spawnerId] = meta;
        return meta;
    }

    static std::optional<rt::Vec3> ResolveRebornPosCoords(rt::Runtime& r, std::int32_t rebornPosId) noexcept {
        if (rebornPosId <= 0) return std::nullopt;
        try {
            auto* row = TableRow(r, "Azur.Gameplay.Table.TDWorldRebornPosTable",
                                 "Azur.Gameplay.Table.TDWorldRebornPos", rebornPosId);
            if (!row) return std::nullopt;
            auto* posList = r.GetProperty(row, "position", "System.Collections.Generic.List<System.Single>");
            const auto coords = r.Floats(posList, 8u);
            if (coords.size() >= 3u) {
                rt::Vec3 pt{coords[0], coords[1], coords[2]};
                if (ValidPos(pt)) return pt;
            }
        } catch (...) {}
        return std::nullopt;
    }

    static std::optional<rt::Vec3> TryGetWorldMapCreatePos(rt::Runtime& r, rt::Object* worldMapMgr,
                                                           std::int32_t mapId) noexcept {
        if (!worldMapMgr || mapId <= 0) return std::nullopt;
        try {
            const auto* getPos = r.TryMethod(r.ClassOf(worldMapMgr), "GetWorldMapCreatePos", "System.Boolean",
                                             {"System.Int32", "UnityEngine.Vector3&"});
            if (!getPos) return std::nullopt;
            auto wanted = mapId;
            rt::Vec3 pt{};
            if (r.Value<bool>(r.Invoke(getPos, worldMapMgr, {&wanted, &pt})) && ValidPos(pt)) {
                return pt;
            }
        } catch (...) {}
        return std::nullopt;
    }

    void ScanLiveEggEntities(rt::Runtime& r, rt::Object* map, std::int32_t city,
                             std::vector<EggNode>& out) noexcept {
        if (!kiboEggType_ || city <= 0) return;
        try {
            const auto* getAll = r.TryMethod(
                kEntityMgr, "GetAllEntities",
                "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>", {}, true);
            if (!getAll) return;
            auto* list = r.Invoke(getAll);
            if (!list) return;

            auto* baseDataCls = r.Class(kBaseData);
            for (auto* handle : r.Items(list, 8192u)) {
                if (!handle) continue;
                try {
                    if (!r.Value<bool>(r.Invoke(r.Method(kEntityHandle, "IsValid", "System.Boolean"), handle))) {
                        continue;
                    }
                    auto* entity = r.Invoke(r.Method(kEntityHandle, "get_entity", kEntity), handle);
                    if (!entity) continue;
                    auto* data = r.Ref(entity, "data");
                    if (!data || !r.Is(data, baseDataCls)) continue;

                    auto* dataCls = r.ClassOf(data);
                    const auto* getWorldType = r.TryMethod(dataCls, "get_worldType", kObjectType);
                    if (!getWorldType) continue;
                    const auto wType = r.Value<std::int32_t>(r.Invoke(getWorldType, data), kObjectType);
                    if (wType != *kiboEggType_) continue;

                    const auto wId = r.PropertyValue<std::int32_t>(data, "worldId");
                    if (wId != city) continue;

                    const auto mapId = r.PropertyValue<std::int32_t>(data, "worldMapId");
                    if (mapId <= 0 || IsObjectComplete(r, map, mapId)) continue;

                    const auto pos = TryReadVector3(
                        r, r.Invoke(r.Method(kBaseData, "GetPosition", "UnityEngine.Vector3"), data));
                    if (!pos) continue;

                    std::int32_t spawnerId{};
                    if (const auto* getSpawner = r.TryMethod(dataCls, "get_spawnerId", "System.Int32")) {
                        spawnerId = r.Value<std::int32_t>(r.Invoke(getSpawner, data));
                    }
                    const auto meta = ResolveEggMeta(r, spawnerId);
                    EggNode node{};
                    node.id = mapId;
                    node.spawnerId = spawnerId;
                    node.position = *pos;
                    node.name = meta.name;
                    node.rare = meta.rare;
                    node.dynamic = true;
                    node.live = true;
                    out.push_back(std::move(node));
                } catch (...) {
                    continue;
                }
            }
        } catch (...) {}
    }

    void RebuildMapEggs(rt::Runtime& r, rt::Object* map, std::int32_t city, double) {
        if (!kiboEggType_ || city <= 0 || !map) return;

        std::unordered_map<std::int32_t, EggNode> merged;
        auto* worldMapMgr = r.TryMethod(kWorld, "get_WorldMapMgr", kWorldMapMgr, {}, true)
                                ? r.Invoke(r.Method(kWorld, "get_WorldMapMgr", kWorldMapMgr, {}, true))
                                : nullptr;

        // Source 1: Remote dynamic KiboEggs (server-authoritative whole-map egg spawn list).
        try {
            if (const auto* getCachedRemote = r.TryMethod(
                    kMap, "GetCachedRemoteDynamicObjectsIdByType",
                    "System.Collections.Generic.List<System.Int32>", {"System.Int32", kObjectType})) {
                auto cityArg = city;
                auto typeArg = *kiboEggType_;
                auto* ids = r.Invoke(getCachedRemote, map, {&cityArg, &typeArg});
                const auto* getRemoteSvr = r.TryMethod(kMap, "GetRemoteServerData", kObjServerData,
                                                       {"System.Int32", "System.Int32"});
                const auto* getRemoteDyn = r.TryMethod(kMap, "GetRemoteDynamicData", kObjCfgData,
                                                       {"System.Int32", "System.Int32"});
                const auto* getRefreshPosId = r.TryMethod(kMap, "GetDynamicRefreshPosId", "System.Int32",
                                                          {"System.Int32", "System.Int32"});

                for (const auto id : r.Ints(ids, 8192u)) {
                    if (id <= 0) continue;
                    try {
                        if (IsObjectComplete(r, map, id)) continue;

                        std::optional<rt::Vec3> pos;
                        std::int32_t spawnerId{};
                        std::int32_t refreshPosId{};

                        if (getRemoteSvr) {
                            auto cArg = city;
                            auto idArg = id;
                            if (auto* svr = r.Invoke(getRemoteSvr, map, {&cArg, &idArg})) {
                                if (r.Read<bool>(svr, "complete", "System.Boolean")) continue;
                                if (r.Read<bool>(svr, "hasBornPositionSet", "System.Boolean")) {
                                    pos = TryReadVector3(r, r.FieldBox(svr, "bornPosition", "UnityEngine.Vector3"));
                                }
                            }
                        }

                        if (getRemoteDyn) {
                            auto cArg = city;
                            auto idArg = id;
                            if (auto* dyn = r.Invoke(getRemoteDyn, map, {&cArg, &idArg})) {
                                spawnerId = r.Read<std::int32_t>(dyn, "spawnerId", "System.Int32");
                                refreshPosId = r.Read<std::int32_t>(dyn, "dynamicRefreshPosId", "System.Int32");
                                if (!pos) {
                                    pos = TryReadVector3(r, r.FieldBox(dyn, "pos", "UnityEngine.Vector3"));
                                }
                            }
                        }

                        if (!pos) {
                            pos = TryGetWorldMapCreatePos(r, worldMapMgr, id);
                        }
                        if (!pos && refreshPosId <= 0 && getRefreshPosId) {
                            auto cArg = city;
                            auto idArg = id;
                            refreshPosId = r.Value<std::int32_t>(r.Invoke(getRefreshPosId, map, {&cArg, &idArg}));
                        }
                        if (!pos && refreshPosId > 0) {
                            pos = ResolveRebornPosCoords(r, refreshPosId);
                        }
                        if (!pos) continue;

                        const auto meta = ResolveEggMeta(r, spawnerId);
                        EggNode node{};
                        node.id = id;
                        node.spawnerId = spawnerId;
                        node.position = *pos;
                        node.name = meta.name;
                        node.rare = meta.rare;
                        node.dynamic = true;
                        merged[id] = std::move(node);
                    } catch (...) {
                        continue;
                    }
                }
            }
        } catch (...) {}

        // Source 2: Local reborn-position dynamic KiboEggs.
        try {
            if (const auto* getReborn = r.TryMethod(
                    kMap, "GetObjectsIdByTypeFromRebornPos",
                    "System.Collections.Generic.List<System.Int32>", {kObjectType})) {
                auto typeArg = *kiboEggType_;
                const auto* getDyn = r.TryMethod(kMap, "GetDynamicData", kObjCfgData, {"System.Int32"});
                for (const auto id : r.Ints(r.Invoke(getReborn, map, {&typeArg}), 8192u)) {
                    if (id <= 0 || merged.contains(id)) continue;
                    try {
                        if (IsObjectComplete(r, map, id)) continue;

                        std::optional<rt::Vec3> pos = TryGetWorldMapCreatePos(r, worldMapMgr, id);
                        std::int32_t spawnerId{};
                        std::int32_t refreshPosId{};
                        if (getDyn) {
                            auto idArg = id;
                            if (auto* dyn = r.Invoke(getDyn, map, {&idArg})) {
                                if (r.Read<std::int32_t>(dyn, "worldMapId", "System.Int32") == id &&
                                    r.Read<std::int32_t>(dyn, "mapId", "System.Int32") == city) {
                                    spawnerId = r.Read<std::int32_t>(dyn, "spawnerId", "System.Int32");
                                    refreshPosId = r.Read<std::int32_t>(dyn, "dynamicRefreshPosId", "System.Int32");
                                    if (!pos) {
                                        pos = TryReadVector3(r, r.FieldBox(dyn, "pos", "UnityEngine.Vector3"));
                                    }
                                }
                            }
                        }
                        if (!pos && refreshPosId > 0) {
                            pos = ResolveRebornPosCoords(r, refreshPosId);
                        }
                        if (!pos) continue;

                        const auto meta = ResolveEggMeta(r, spawnerId);
                        EggNode node{};
                        node.id = id;
                        node.spawnerId = spawnerId;
                        node.position = *pos;
                        node.name = meta.name;
                        node.rare = meta.rare;
                        node.dynamic = true;
                        merged[id] = std::move(node);
                    } catch (...) {
                        continue;
                    }
                }
            }
        } catch (...) {}

        // Source 3: Static map-table KiboEggs.
        try {
            if (const auto* getStatic = r.TryMethod(
                    kMap, "GetObjectsIdByType",
                    "System.Collections.Generic.List<System.Int32>", {"System.Int32", kObjectType})) {
                auto cityArg = city;
                auto typeArg = *kiboEggType_;
                const auto* getRow = r.TryMethod("Azur.Gameplay.Table.TDWorldmapTable", "GetData",
                                                 "Azur.Gameplay.Table.TDWorldmap", {"System.Int32", "System.Int32"},
                                                 true);
                const auto* getDyn = r.TryMethod(kMap, "GetDynamicData", kObjCfgData, {"System.Int32"});
                for (const auto id : r.Ints(r.Invoke(getStatic, map, {&cityArg, &typeArg}), 8192u)) {
                    if (id <= 0 || merged.contains(id)) continue;
                    try {
                        if (IsObjectComplete(r, map, id)) continue;

                        std::optional<rt::Vec3> pos;
                        std::int32_t spawnerId{};
                        if (getRow) {
                            auto idArg = id;
                            auto cArg = city;
                            if (auto* row = r.Invoke(getRow, nullptr, {&idArg, &cArg});
                                row && r.PropertyValue<std::int32_t>(row, "id") == id &&
                                r.PropertyValue<std::int32_t>(row, "cityId") == city) {
                                pos = TryReadVector3(r, r.GetProperty(row, "Position", "UnityEngine.Vector3"));
                                spawnerId = r.PropertyValue<std::int32_t>(row, "spawnerId");
                            }
                        }
                        if (!pos && getDyn) {
                            auto idArg = id;
                            if (auto* dyn = r.Invoke(getDyn, map, {&idArg});
                                dyn && r.Read<std::int32_t>(dyn, "worldMapId", "System.Int32") == id &&
                                r.Read<std::int32_t>(dyn, "mapId", "System.Int32") == city) {
                                pos = TryReadVector3(r, r.FieldBox(dyn, "pos", "UnityEngine.Vector3"));
                                spawnerId = r.Read<std::int32_t>(dyn, "spawnerId", "System.Int32");
                            }
                        }
                        if (!pos) pos = TryGetWorldMapCreatePos(r, worldMapMgr, id);
                        if (!pos) continue;

                        const auto meta = ResolveEggMeta(r, spawnerId);
                        EggNode node{};
                        node.id = id;
                        node.spawnerId = spawnerId;
                        node.position = *pos;
                        node.name = meta.name;
                        node.rare = meta.rare;
                        node.dynamic = false;
                        merged[id] = std::move(node);
                    } catch (...) {
                        continue;
                    }
                }
            }
        } catch (...) {}

        // Source 4: Live loaded KiboEgg entities in current AOI (also updates positions with live precision).
        std::vector<EggNode> liveEggs;
        ScanLiveEggEntities(r, map, city, liveEggs);
        for (auto& live : liveEggs) {
            auto it = merged.find(live.id);
            if (it != merged.end()) {
                it->second.position = live.position;
                it->second.live = true;
                if (it->second.spawnerId <= 0 && live.spawnerId > 0) {
                    it->second.spawnerId = live.spawnerId;
                    it->second.name = live.name;
                    it->second.rare = live.rare;
                }
            } else {
                merged[live.id] = std::move(live);
            }
        }

        mapEggs_.clear();
        mapEggs_.reserve(merged.size());
        for (auto& [id, node] : merged) {
            mapEggs_.push_back(std::move(node));
        }
    }

    void BeginRun(rt::Runtime& r, rt::Object* map, const CabbirdUnityPlayerSnapshotV1& player,
                  const Settings&, std::int32_t city, double now, std::string& outWarning) {
        if (!teleport_ || !teleport_->teleport || !teleport_->state || !motion_ || !motion_->acquire ||
            !motion_->update || !motion_->release) {
            phase_ = EnginePhase::Error;
            outWarning = "Player teleport or motion service is unavailable";
            return;
        }
        if (!kiboEggType_ || !interactNormal_) {
            phase_ = EnginePhase::Error;
            outWarning = "Kibo egg runtime enum types are unavailable on this build";
            return;
        }

        StopRun(r, EnginePhase::Idle, false);
        startPos_ = PlayerPos(player);
        hasStartPos_ = ValidPos(startPos_);
        collectedCount_ = 0u;
        skippedCount_ = 0u;
        consecutiveTeleportFailures_ = 0;
        visitedIds_.clear();
        confirmedIds_.clear();
        route_.clear();
        currentTarget_.reset();
        bagFullHit_ = false;
        syncStartedAt_ = now;
        phase_ = EnginePhase::Syncing;

        // Force a fresh remote dynamic KiboEgg sync from server so we never miss freshly spawned eggs.
        RequestRemoteEggSync(r, map, city, true);
        hasRemoteSync_ = HasRemoteDynamicData(r, map, city);
    }

    void BuildRouteFromMapEggs(const rt::Vec3& origin, const Settings& settings) {
        std::vector<EggNode> pool;
        pool.reserve(mapEggs_.size());
        for (const auto& egg : mapEggs_) {
            if (egg.id <= 0 || visitedIds_.contains(egg.id) || confirmedIds_.contains(egg.id)) continue;
            if (settings.rareOnly != 0 && !egg.rare) continue;
            pool.push_back(egg);
        }

        route_.clear();
        route_.reserve(pool.size());
        rt::Vec3 cursor = origin;
        while (!pool.empty()) {
            const auto nearest = std::min_element(pool.begin(), pool.end(), [&](const EggNode& a, const EggNode& b) {
                return DistanceSq(a.position, cursor) < DistanceSq(b.position, cursor);
            });
            cursor = nearest->position;
            route_.push_back(std::move(*nearest));
            pool.erase(nearest);
        }
    }

    void StepActiveRun(rt::Runtime& r, rt::Object* map, const CabbirdUnityPlayerSnapshotV1& player,
                       const Settings& settings, std::int32_t city, double now, std::string& outWarning) {
        if (bagFullHit_ && settings.stopOnBagFull != 0) {
            FinishRunOrReturn(r, player, settings, EnginePhase::BagFull, now, outWarning);
            return;
        }

        if (holdHandle_.id != 0u) {
            if (!MaintainHold(player)) {
                StopRun(r, EnginePhase::Error, false);
                outWarning = "Player movement hold was lost during egg collection";
                return;
            }
        }

        // Phase 1: Wait briefly for remote dynamic KiboEgg list to sync from server.
        if (phase_ == EnginePhase::Syncing) {
            hasRemoteSync_ = HasRemoteDynamicData(r, map, city);
            if (!hasRemoteSync_ && (now - syncStartedAt_) < 3.0) {
                return;
            }
            RebuildMapEggs(r, map, city, now);
            passiveScanHadRemote_ = hasRemoteSync_;
            BuildRouteFromMapEggs(PlayerPos(player), settings);
            if (route_.empty()) {
                phase_ = EnginePhase::Completed;
                ReleaseHold();
                return;
            }
            AdvanceToNextTarget(r, map, player, settings, now, outWarning);
            return;
        }

        // Phase 5: Returning to starting position before releasing hold.
        if (phase_ == EnginePhase::Returning) {
            if (teleportPending_) {
                const auto arrived = CheckTeleportArrival(now);
                if (arrived == TeleportState::Pending) return;
                if (arrived == TeleportState::Failed) {
                    ReleaseHold();
                    phase_ = returnFinalPhase_;
                    return;
                }
                UpdateAoi(r, startPos_);
                returnLandAt_ = now + 0.5;
                return;
            }
            if (now >= returnLandAt_) {
                ReleaseHold();
                phase_ = returnFinalPhase_;
                popupGraceUntil_ = now + 2.0;
            }
            return;
        }

        if (!currentTarget_) {
            AdvanceToNextTarget(r, map, player, settings, now, outWarning);
            return;
        }

        // Phase 2: Teleporting to current target egg.
        if (phase_ == EnginePhase::Teleporting) {
            if (!teleportPending_) {
                const rt::Vec3 dest{currentTarget_->position.x + 0.5f,
                                    currentTarget_->position.y + 0.85f,
                                    currentTarget_->position.z + 0.5f};
                if (!RequestTeleport(player, dest, now)) {
                    if (now >= teleportRetryDeadline_) {
                        SkipCurrentTarget(r, map, player, settings, now, outWarning,
                                          "Teleport request refused for target egg");
                    }
                    return;
                }
                return;
            }

            const auto arrived = CheckTeleportArrival(now);
            if (arrived == TeleportState::Pending) return;
            if (arrived == TeleportState::Failed) {
                ++teleportAttempts_;
                if (teleportAttempts_ < 2) {
                    teleportPending_ = false;
                    teleportRetryDeadline_ = now + 4.0;
                    return;
                }
                ++consecutiveTeleportFailures_;
                if (consecutiveTeleportFailures_ >= 5) {
                    StopRun(r, EnginePhase::Error, false);
                    outWarning = "Teleport repeatedly failed; stopped collecting Kibo eggs";
                    return;
                }
                SkipCurrentTarget(r, map, player, settings, now, outWarning, "Teleport verification failed");
                return;
            }

            consecutiveTeleportFailures_ = 0;
            UpdateAoi(r, currentTarget_->position);
            phase_ = EnginePhase::Settling;
            settleUntil_ = now + static_cast<double>(settings.settleDelay);
            stayDeadline_ = settleUntil_ + static_cast<double>(settings.maxStaySeconds);
            nextInteractAt_ = settleUntil_;
            groundSnapped_ = false;
            return;
        }

        // Phase 3: Settling after arrival, updating AOI and snapping softly onto terrain if loaded.
        if (phase_ == EnginePhase::Settling) {
            if (!groundSnapped_ && now >= settleUntil_ - 0.3) {
                if (const auto ground = SampleGround(r, currentTarget_->position)) {
                    groundSnapped_ = true;
                    const float safeY = (ground->y < currentTarget_->position.y - 0.5f)
                                            ? (currentTarget_->position.y + 0.45f)
                                            : (ground->y + 0.35f);
                    const rt::Vec3 snapPos{currentTarget_->position.x + 0.45f, safeY,
                                           currentTarget_->position.z + 0.45f};
                    if (DistanceSq(PlayerPos(player), snapPos) > 0.35 * 0.35) {
                        static_cast<void>(RequestTeleport(player, snapPos, now));
                    }
                }
            }
            if (teleportPending_) {
                const auto arrived = CheckTeleportArrival(now);
                if (arrived == TeleportState::Pending) return;
                teleportPending_ = false;
            }
            if (now < settleUntil_) return;

            UpdateAoi(r, currentTarget_->position);
            phase_ = EnginePhase::Collecting;
            collectGraceUntil_ = 0.0;
            targetInteractAttempts_ = 0;
            repositionedCloser_ = false;
            nextInteractAt_ = now;
            return;
        }

        // Phase 4: Collecting target egg (plus optional nearby egg sweep).
        if (phase_ == EnginePhase::Collecting) {
            if (teleportPending_) {
                const auto arrived = CheckTeleportArrival(now);
                if (arrived == TeleportState::Pending) return;
                teleportPending_ = false;
                UpdateAoi(r, currentTarget_->position);
            }

            const std::int32_t targetId = currentTarget_->id;
            const bool targetConfirmed =
                confirmedIds_.contains(targetId) || IsObjectComplete(r, map, targetId);
            if (targetConfirmed) {
                if (confirmedIds_.insert(targetId).second) {
                    ++collectedCount_;
                }
                if (settings.sweepNearby != 0 && collectGraceUntil_ == 0.0) {
                    SweepNearbyEggs(r, map, PlayerPos(player), settings, city, now);
                    collectGraceUntil_ = now + 0.25;
                }
                if (collectGraceUntil_ == 0.0 || now >= collectGraceUntil_) {
                    AdvanceToNextTarget(r, map, player, settings, now, outWarning);
                }
                return;
            }

            if (now >= stayDeadline_) {
                ++skippedCount_;
                AdvanceToNextTarget(r, map, player, settings, now, outWarning);
                return;
            }

            if (now >= nextInteractAt_) {
                // If an earlier reply reported distance too far, step closer directly onto the egg once.
                if (needRepositionCloser_ && !repositionedCloser_) {
                    needRepositionCloser_ = false;
                    repositionedCloser_ = true;
                    const rt::Vec3 closePos{currentTarget_->position.x,
                                            currentTarget_->position.y + 0.35f,
                                            currentTarget_->position.z};
                    if (RequestTeleport(player, closePos, now)) {
                        nextInteractAt_ = now + 0.5;
                        return;
                    }
                }

                // Also check live entities near the target spot in case this spawn's live mapId differs.
                std::vector<EggNode> liveNearby;
                ScanLiveEggEntities(r, map, city, liveNearby);
                bool dispatchedPrimary = false;
                for (const auto& live : liveNearby) {
                    if (live.id == targetId) {
                        currentTarget_->position = live.position;
                    }
                    if (live.id == targetId ||
                        (settings.sweepNearby != 0 && (settings.rareOnly == 0 || live.rare) &&
                         DistanceSq(live.position, currentTarget_->position) <=
                             static_cast<double>(settings.pickupRange) * settings.pickupRange)) {
                        if (!confirmedIds_.contains(live.id) && !OnCooldown(live.id, now)) {
                            const bool sent = SendInteractEgg(r, map, live.id, now);
                            if (live.id == targetId && sent) dispatchedPrimary = true;
                        }
                    }
                }

                if (!dispatchedPrimary && !OnCooldown(targetId, now)) {
                    const bool sent = SendInteractEgg(r, map, targetId, now);
                    if (!sent) {
                        // World unit may still be streaming in; ping AOI again.
                        UpdateAoi(r, currentTarget_->position);
                    }
                }

                if (settings.sweepNearby != 0) {
                    SweepNearbyEggs(r, map, PlayerPos(player), settings, city, now);
                }

                ++targetInteractAttempts_;
                nextInteractAt_ = now + 0.55;
            }
        }
    }

    void SweepNearbyEggs(rt::Runtime& r, rt::Object* map, const rt::Vec3& playerPos,
                         const Settings& settings, std::int32_t city, double now) {
        const double rangeSq = static_cast<double>(settings.pickupRange) * settings.pickupRange;
        int sent = 0;

        for (const auto& egg : mapEggs_) {
            if (sent >= 4) break;
            if (egg.id <= 0 || confirmedIds_.contains(egg.id) || OnCooldown(egg.id, now)) continue;
            if (settings.rareOnly != 0 && !egg.rare) continue;
            if (DistanceSq(egg.position, playerPos) > rangeSq) continue;
            if (IsObjectComplete(r, map, egg.id)) {
                confirmedIds_.insert(egg.id);
                continue;
            }
            if (!egg.dynamic && !IsObjectActive(r, map, egg.id)) continue;
            if (SendInteractEgg(r, map, egg.id, now)) {
                ++sent;
            }
        }

        if (sent < 4) {
            std::vector<EggNode> liveEggs;
            ScanLiveEggEntities(r, map, city, liveEggs);
            for (const auto& egg : liveEggs) {
                if (sent >= 4) break;
                if (egg.id <= 0 || confirmedIds_.contains(egg.id) || OnCooldown(egg.id, now)) continue;
                if (settings.rareOnly != 0 && !egg.rare) continue;
                if (DistanceSq(egg.position, playerPos) > rangeSq) continue;
                if (SendInteractEgg(r, map, egg.id, now)) {
                    ++sent;
                }
            }
        }
    }

    void AdvanceToNextTarget(rt::Runtime& r, rt::Object* map, const CabbirdUnityPlayerSnapshotV1& player,
                             const Settings& settings, double now, std::string& outWarning) {
        currentTarget_.reset();
        teleportPending_ = false;
        needRepositionCloser_ = false;
        repositionedCloser_ = false;

        // Re-sort remaining route from current player position so we always hop to the nearest uncollected egg.
        const rt::Vec3 origin = PlayerPos(player);
        while (!route_.empty()) {
            const auto nearest = std::min_element(route_.begin(), route_.end(), [&](const EggNode& a, const EggNode& b) {
                return DistanceSq(a.position, origin) < DistanceSq(b.position, origin);
            });
            EggNode next = std::move(*nearest);
            route_.erase(nearest);

            if (confirmedIds_.contains(next.id)) continue;
            if (IsObjectComplete(r, map, next.id)) {
                if (confirmedIds_.insert(next.id).second) {
                    // Already picked up (e.g., by nearby sweep)
                }
                continue;
            }
            // If a static (non-dynamic) egg is already within local AOI and inactive, skip it cleanly.
            if (!next.dynamic && !next.live && DistanceSq(next.position, origin) <= 40.0 * 40.0 &&
                !IsObjectActive(r, map, next.id)) {
                ++skippedCount_;
                continue;
            }

            visitedIds_.insert(next.id);
            currentTarget_ = std::move(next);

            // If we are already close enough to this egg, skip teleporting and collect directly!
            const double alreadyCloseDist = std::min(static_cast<double>(settings.pickupRange) * 0.7, 15.0);
            if (DistanceSq(currentTarget_->position, origin) <= alreadyCloseDist * alreadyCloseDist) {
                phase_ = EnginePhase::Collecting;
                stayDeadline_ = now + static_cast<double>(settings.maxStaySeconds);
                nextInteractAt_ = now;
                collectGraceUntil_ = 0.0;
                targetInteractAttempts_ = 0;
                return;
            }

            phase_ = EnginePhase::Teleporting;
            teleportAttempts_ = 0;
            teleportRetryDeadline_ = now + 5.0;
            return;
        }

        // Route finished!
        FinishRunOrReturn(r, player, settings, EnginePhase::Completed, now, outWarning);
    }

    void FinishRunOrReturn(rt::Runtime&, const CabbirdUnityPlayerSnapshotV1& player, const Settings& settings,
                           EnginePhase finalPhase, double now, std::string&) {
        currentTarget_.reset();
        route_.clear();
        popupGraceUntil_ = now + 2.5;

        if (settings.returnToStart != 0 && hasStartPos_ && ValidPos(startPos_) &&
            DistanceSq(PlayerPos(player), startPos_) > 4.0 * 4.0) {
            returnFinalPhase_ = finalPhase;
            phase_ = EnginePhase::Returning;
            teleportPending_ = false;
            const rt::Vec3 returnPos{startPos_.x, startPos_.y + 0.4f, startPos_.z};
            if (RequestTeleport(player, returnPos, now)) {
                return;
            }
        }

        ReleaseHold();
        phase_ = finalPhase;
    }

    void SkipCurrentTarget(rt::Runtime& r, rt::Object* map, const CabbirdUnityPlayerSnapshotV1& player,
                           const Settings& settings, double now, std::string& outWarning,
                           std::string_view reason) {
        if (!reason.empty()) outWarning = std::string(reason);
        ++skippedCount_;
        AdvanceToNextTarget(r, map, player, settings, now, outWarning);
    }

    void StopRun(rt::Runtime&, EnginePhase targetPhase, bool keepHold) noexcept {
        currentTarget_.reset();
        route_.clear();
        teleportPending_ = false;
        needRepositionCloser_ = false;
        phase_ = targetPhase;
        if (!keepHold) {
            ReleaseHold();
        }
    }

    bool AcquireOrKeepHold(const CabbirdUnityPlayerSnapshotV1& player) noexcept {
        if (!motion_ || !motion_->acquire || !motion_->update || !motion_->release) return false;
        if (holdHandle_.id != 0u && holdEntity_ == player.entity_id && holdGeneration_ == player.generation) {
            return true;
        }
        ReleaseHold();
        CabbirdUnityPlayerMotionRequestV1 req{sizeof(req)};
        req.mode = CABBIRD_UNITY_PLAYER_MOTION_V1_HOLD_POSITION;
        req.entity_id = player.entity_id;
        CabbirdGenerationHandleV1 handle{};
        if (!cabbird::sdk::Succeeded(motion_->acquire(motion_->user, &req, &handle)) || handle.id == 0u) {
            return false;
        }
        holdHandle_ = handle;
        holdEntity_ = player.entity_id;
        holdGeneration_ = player.generation;
        return true;
    }

    bool MaintainHold(const CabbirdUnityPlayerSnapshotV1& player) noexcept {
        if (holdHandle_.id == 0u) return true;
        if (!AcquireOrKeepHold(player)) return false;
        CabbirdUnityPlayerMotionRequestV1 req{sizeof(req)};
        req.mode = CABBIRD_UNITY_PLAYER_MOTION_V1_HOLD_POSITION;
        req.entity_id = holdEntity_;
        const auto st = motion_->update(motion_->user, holdHandle_, &req);
        if (!cabbird::sdk::Succeeded(st)) {
            holdHandle_ = {};
            return AcquireOrKeepHold(player);
        }
        return true;
    }

    void ReleaseHold() noexcept {
        if (holdHandle_.id == 0u) return;
        if (motion_ && motion_->release) {
            static_cast<void>(motion_->release(motion_->user, holdHandle_));
        }
        holdHandle_ = {};
        holdEntity_ = 0u;
        holdGeneration_ = 0u;
    }

    enum class TeleportState : std::uint8_t { Pending = 0, Arrived = 1, Failed = 2 };

    bool RequestTeleport(const CabbirdUnityPlayerSnapshotV1& player, const rt::Vec3& destination,
                         double now) noexcept {
        if (!teleport_ || !teleport_->teleport || !teleport_->state || !ValidPos(destination)) return false;
        if (!AcquireOrKeepHold(player)) return false;

        CabbirdUnityPlayerWriteResultV1 before{sizeof(before)};
        teleportBaselineSeq_ =
            cabbird::sdk::Succeeded(teleport_->state(teleport_->user, &before)) ? before.request_sequence : 0u;

        CabbirdUnityPlayerWriteRequestV1 req{sizeof(req)};
        req.entity_id = player.entity_id;
        req.position[0] = static_cast<double>(destination.x);
        req.position[1] = static_cast<double>(destination.y);
        req.position[2] = static_cast<double>(destination.z);
        if (!cabbird::sdk::Succeeded(teleport_->teleport(teleport_->user, &req))) {
            return false;
        }

        teleportTarget_ = {req.position[0], req.position[1], req.position[2]};
        teleportPending_ = true;
        teleportObserved_ = false;
        teleportSeq_ = 0u;
        teleportDeadline_ = now + 5.0;
        return true;
    }

    TeleportState CheckTeleportArrival(double now) noexcept {
        if (!teleportPending_ || !teleport_ || !teleport_->state) return TeleportState::Failed;
        CabbirdUnityPlayerWriteResultV1 st{sizeof(st)};
        if (cabbird::sdk::Succeeded(teleport_->state(teleport_->user, &st)) &&
            st.request_sequence != teleportBaselineSeq_) {
            const bool ours = st.entity_id == holdEntity_ &&
                              st.applied_position[0] == teleportTarget_[0] &&
                              st.applied_position[1] == teleportTarget_[1] &&
                              st.applied_position[2] == teleportTarget_[2] &&
                              (!teleportObserved_ || st.request_sequence == teleportSeq_);
            if (!ours && !teleportObserved_) {
                teleportBaselineSeq_ = st.request_sequence;
            } else {
                if (!ours || st.result_code > CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) {
                    teleportPending_ = false;
                    return TeleportState::Failed;
                }
                teleportSeq_ = st.request_sequence;
                teleportObserved_ = true;
                if (st.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) {
                    teleportPending_ = false;
                    return TeleportState::Arrived;
                }
            }
        }
        if (now >= teleportDeadline_) {
            teleportPending_ = false;
            return TeleportState::Failed;
        }
        return TeleportState::Pending;
    }

    static void UpdateAoi(rt::Runtime& r, const rt::Vec3& pos) noexcept {
        try {
            const auto* getAoi = r.TryMethod(kWorld, "get_AOI", kWorldAoiMgr, {}, true);
            if (!getAoi) return;
            auto* aoi = r.Invoke(getAoi);
            if (!aoi) return;
            const auto* updateAoi = r.TryMethod(r.ClassOf(aoi), "UpdateAOI", "System.Void", {"UnityEngine.Vector3"});
            if (!updateAoi) return;
            auto pt = pos;
            r.Invoke(updateAoi, aoi, {&pt});
        } catch (...) {}
    }

    static std::optional<rt::Vec3> SampleGround(rt::Runtime& r, const rt::Vec3& target) noexcept {
        try {
            const auto validHit = [&](const rt::Vec3& hit) {
                const float dx = hit.x - target.x;
                const float dz = hit.z - target.z;
                return ValidPos(hit) && (dx * dx + dz * dz < 16.0f) &&
                       hit.y >= target.y - 4.0f && hit.y <= target.y + 3.0f;
            };

            if (const auto* colFirst = r.TryMethod(kNavMeshMgr, "VerticalSamplePositionCollisionFirst",
                                                   "System.Boolean",
                                                   {"UnityEngine.Vector3", "System.Single", "UnityEngine.Vector3&"},
                                                   true)) {
                rt::Vec3 probe{target.x, target.y + 2.0f, target.z};
                float maxHeight = 6.0f;
                rt::Vec3 hit{};
                if (r.Value<bool>(r.Invoke(colFirst, nullptr, {&probe, &maxHeight, &hit})) && validHit(hit)) {
                    return hit;
                }
            }

            if (const auto* vert = r.TryMethod(kNavMeshMgr, "VerticalSamplePosition", "System.Boolean",
                                               {"UnityEngine.Vector3", "UnityEngine.Vector3&", "System.Int32",
                                                "System.Int32", "System.Single"},
                                               true)) {
                rt::Vec3 probe{target.x, target.y + 1.5f, target.z};
                rt::Vec3 hit{};
                std::int32_t areaMask = -1;
                std::int32_t calCount = 3;
                float radius = 0.5f;
                if (r.Value<bool>(r.Invoke(vert, nullptr, {&probe, &hit, &areaMask, &calCount, &radius})) &&
                    validHit(hit)) {
                    return hit;
                }
            }
        } catch (...) {}
        return std::nullopt;
    }

    bool OnCooldown(std::int32_t mapId, double now) const noexcept {
        const auto it = interactCooldown_.find(mapId);
        return it != interactCooldown_.end() && it->second > now;
    }

    bool SendInteractEgg(rt::Runtime& r, rt::Object* map, std::int32_t mapId, double now) {
        if (!interactNormal_ || mapId <= 0) return false;
        const auto* method = r.TryMethod(
            kMap, "TryInteractObject", "System.Void",
            {"System.Int32", "System.Int32", "System.Boolean", kWireInteractType, "System.Boolean",
             "Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Int32", "System.Int32",
             "Protocal.Cs.ExtWorldContext", "System.UInt32", "System.UInt32"});
        if (!method) return false;

        auto task = std::make_unique<ReplyTask>();
        task->mapId = mapId;
        task->sentAt = now;
        task->inbox.Create(r);
        auto* cb = task->inbox.Callback(r);
        activeReplies_.push_back(std::move(task));

        auto p0 = mapId;
        std::int32_t zero = 0;
        bool no = false;
        auto p3 = *interactNormal_;
        std::uint32_t zeroU = 0u;
        interactCooldown_[mapId] = now + 1.2;
        try {
            r.Invoke(method, map, {&p0, &zero, &no, &p3, &no, cb, &zero, &zero, nullptr, &zeroU, &zeroU});
            return true;
        } catch (const std::exception& e) {
            const std::string msg = e.what();
            if (msg.find("NullReferenceException") != std::string::npos) {
                // World unit is still loading into AOI; allow quick retry.
                interactCooldown_[mapId] = now + 0.5;
            } else {
                interactCooldown_[mapId] = now + 4.0;
            }
            return false;
        } catch (...) {
            interactCooldown_[mapId] = now + 3.0;
            return false;
        }
    }

    void PollReplies(rt::Runtime& r, const Settings& settings, double now, std::string& outWarning) {
        for (auto it = activeReplies_.begin(); it != activeReplies_.end();) {
            auto& task = **it;
            const auto reply = task.inbox.Poll(r);
            if (reply) {
                const auto code = reply->code;
                if (code == 0) {
                    if (task.mapId > 0) {
                        interactCooldown_[task.mapId] = now + 30.0;
                        if (confirmedIds_.insert(task.mapId).second) {
                            ++collectedCount_;
                        }
                    }
                    nextBagReadAt_ = 0.0; // Refresh bag egg count promptly
                } else if ((errBagFull1_ && code == *errBagFull1_) ||
                           (errBagFull2_ && code == *errBagFull2_)) {
                    bagFullHit_ = true;
                    if (settings.stopOnBagFull != 0) {
                        outWarning = "Kibo egg bag is full; stopping collection";
                    }
                    if (task.mapId > 0) interactCooldown_[task.mapId] = now + 10.0;
                } else if (errTooFar_ && code == *errTooFar_) {
                    if (currentTarget_ && currentTarget_->id == task.mapId) {
                        needRepositionCloser_ = true;
                    }
                    if (task.mapId > 0) interactCooldown_[task.mapId] = now + 0.5;
                } else {
                    if (task.mapId > 0) interactCooldown_[task.mapId] = now + 2.5;
                }
                task.inbox.Reset(r);
                it = activeReplies_.erase(it);
            } else if (now - task.sentAt > 12.0) {
                task.inbox.Reset(r);
                it = activeReplies_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void CloseRewardPopups(rt::Runtime& r, double now) noexcept {
        if (now < nextPopupCheckAt_) return;
        nextPopupCheckAt_ = now + 0.20;
        static constexpr std::array<const char*, 4> kPages = {
            "pageGetPetEgg", "pageCommonReward", "pageCommonRewardsTip", "pageReward"};

        try {
            const auto* isOpen = r.TryMethod(kUiMgr, "IsPageOpeningOrOpened", "System.Boolean",
                                             {"System.String"}, true);
            const auto* isShowed = r.TryMethod(kUiMgr, "IsPageShowed", "System.Boolean",
                                               {"System.String"}, true);
            const auto* closeFn = r.TryMethod(
                kUiMgr, "Close", "System.Void",
                {"System.String", "Azur.Gameplay.UI.UIOptions", "System.Action", "System.Boolean"}, true);
            const auto* getPage = r.TryMethod(kUiMgr, "GetPage", "Azur.Gameplay.UI.Page",
                                              {"System.String"}, true);
            if ((!isOpen && !isShowed) || !closeFn) return;

            for (const char* name : kPages) {
                try {
                    auto* nameObj = r.String(name);
                    const bool opened = (isOpen && r.Value<bool>(r.Invoke(isOpen, nullptr, {nameObj}))) ||
                                        (isShowed && r.Value<bool>(r.Invoke(isShowed, nullptr, {nameObj})));
                    if (!opened) continue;
                    if (std::string_view(name) == "pageReward" && getPage) {
                        if (auto* page = r.Invoke(getPage, nullptr, {nameObj})) {
                            if (const auto* onClose = r.TryMethod(r.ClassOf(page), "OnClickClose", "System.Void")) {
                                r.Invoke(onClose, page);
                                continue;
                            }
                        }
                    }
                    bool ignoreAnim = true;
                    r.Invoke(closeFn, nullptr, {nameObj, nullptr, nullptr, &ignoreAnim});
                } catch (...) {}
            }
        } catch (...) {}
    }

    EngineStatus BuildStatus(const Settings& settings, bool worldReady) const {
        EngineStatus st{};
        st.phase = phase_;
        st.sceneId = city_;
        st.running = IsRunActive();
        st.worldReady = worldReady;
        st.hasRemoteSync = hasRemoteSync_;
        st.bagEggCount = bagEggCount_;
        st.collectedCount = collectedCount_;
        st.skippedCount = skippedCount_;
        st.remainingCount = static_cast<std::uint32_t>(route_.size() + (currentTarget_ ? 1u : 0u));

        std::uint32_t total{};
        std::uint32_t rare{};
        std::uint32_t matching{};
        for (const auto& egg : mapEggs_) {
            if (confirmedIds_.contains(egg.id)) continue;
            ++total;
            if (egg.rare) ++rare;
            if (settings.rareOnly == 0 || egg.rare) ++matching;
        }
        st.totalEggs = total;
        st.rareEggs = rare;
        st.matchingEggs = matching;

        if (currentTarget_) {
            st.currentEggId = currentTarget_->id;
            st.currentEggName = currentTarget_->name;
            st.currentEggRare = currentTarget_->rare;
        }
        return st;
    }

    void ResetScene(rt::Runtime& r) noexcept {
        ReleaseHold();
        for (auto& req : activeReplies_) {
            if (req) req->inbox.Reset(r);
        }
        activeReplies_.clear();
        interactCooldown_.clear();
        mapEggs_.clear();
        route_.clear();
        visitedIds_.clear();
        confirmedIds_.clear();
        currentTarget_.reset();
        phase_ = EnginePhase::Idle;
        teleportPending_ = false;
        teleportObserved_ = false;
        hasRemoteSync_ = false;
        idleRemoteRequested_ = false;
        passiveScanHadRemote_ = false;
        hasStartPos_ = false;
        bagFullHit_ = false;
        needRepositionCloser_ = false;
        repositionedCloser_ = false;
        nextPassiveScanAt_ = 0.0;
        nextBagReadAt_ = 0.0;
        nextPopupCheckAt_ = 0.0;
        popupGraceUntil_ = 0.0;
        collectedCount_ = 0u;
        skippedCount_ = 0u;
    }

    const CabbirdUnityPlayerTeleportServiceV1* teleport_{};
    const CabbirdUnityPlayerMotionServiceV1* motion_{};

    rt::Cache cache_;
    bool enumsBound_{};
    std::optional<std::int32_t> kiboEggType_;
    std::optional<std::int32_t> interactNormal_;
    std::optional<std::int32_t> errBagFull1_;
    std::optional<std::int32_t> errBagFull2_;
    std::optional<std::int32_t> errTooFar_;
    std::int32_t rareMin_{3};

    std::int32_t city_{};
    double lastTime_{};
    double nextPassiveScanAt_{};
    double nextBagReadAt_{};
    double nextPopupCheckAt_{};
    double popupGraceUntil_{};
    bool idleRemoteRequested_{};
    bool passiveScanHadRemote_{};
    bool hasRemoteSync_{};
    std::int32_t bagEggCount_{-1};

    EnginePhase phase_{EnginePhase::Idle};
    EnginePhase returnFinalPhase_{EnginePhase::Completed};
    double syncStartedAt_{};
    double settleUntil_{};
    double stayDeadline_{};
    double nextInteractAt_{};
    double collectGraceUntil_{};
    double returnLandAt_{};
    bool groundSnapped_{};
    bool bagFullHit_{};
    bool needRepositionCloser_{};
    bool repositionedCloser_{};
    int targetInteractAttempts_{};
    int teleportAttempts_{};
    int consecutiveTeleportFailures_{};

    rt::Vec3 startPos_{};
    bool hasStartPos_{};

    CabbirdGenerationHandleV1 holdHandle_{};
    std::uint64_t holdEntity_{};
    std::uint64_t holdGeneration_{};

    bool teleportPending_{};
    bool teleportObserved_{};
    std::uint32_t teleportBaselineSeq_{};
    std::uint32_t teleportSeq_{};
    std::array<double, 3> teleportTarget_{};
    double teleportDeadline_{};
    double teleportRetryDeadline_{};

    std::unordered_map<std::int32_t, EggMeta> eggMetaCache_;
    std::vector<EggNode> mapEggs_;
    std::vector<EggNode> route_;
    std::optional<EggNode> currentTarget_;
    std::unordered_set<std::int32_t> visitedIds_;
    std::unordered_set<std::int32_t> confirmedIds_;
    std::unordered_map<std::int32_t, double> interactCooldown_;
    std::vector<std::unique_ptr<ReplyTask>> activeReplies_;
    std::uint32_t collectedCount_{};
    std::uint32_t skippedCount_{};
};

} // namespace gather_egg
