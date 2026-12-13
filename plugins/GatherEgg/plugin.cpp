#include "egg_engine.hpp"
#include "plugin_metadata.hpp"
#include "settings.hpp"

#include <cabbird/sdk/cpp.hpp>
#include <cabbird/sdk/localization.hpp>
#include <cabbird/sdk/services/game_lifecycle.h>
#include <cabbird/sdk/services/player_motion.h>
#include <cabbird/sdk/services/unity.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace {

using cabbird::sdk::Ok;
using cabbird::sdk::StringView;
using cabbird::sdk::Succeeded;
using namespace gather_egg;

CabbirdStatusV1 MakeStatus(std::uint32_t code) noexcept {
    return {code, 0u, {nullptr, 0u}};
}

#define HAS_UI_FIELD(table, field) \
    ((table) != nullptr && \
     (table)->struct_size >= offsetof(CabbirdUiServiceV1, field) + sizeof((table)->field) && \
     (table)->field != nullptr)

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}

    cabbird::sdk::Localizer text;
    SettingsStore store;
    Settings settings{};
    std::mutex settingsMutex;

    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdInputServiceV1* input{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport{};
    const CabbirdUnityPlayerMotionServiceV1* motion{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};

    CabbirdGenerationHandleV1 window{};
    CabbirdGenerationHandleV1 stopCleanup{};
    CabbirdGenerationHandleV1 hotkeyPrimary{};

    EggEngine engine;

    std::atomic<bool> running{};
    std::atomic<bool> capturingKey{};
    std::atomic<EngineCommand> pendingCommand{EngineCommand::None};

    std::atomic<std::uint32_t> pendingHotkeyPresses{};
    std::atomic<std::uint64_t> lastHotkeySequence{};
    std::atomic<std::uint64_t> suppressKeySequence{};
    std::atomic<bool> hotkeyConflict{};
    std::atomic<bool> hotkeyUnavailable{};
    std::atomic<bool> hotkeysDirty{true};
    std::uint32_t registeredHotkeyKey{};
    bool hotkeysSynced{};

    bool prevKeyDown{};
    std::uint64_t lastInputSequence{};
    std::uint64_t captureStartSequence{};

    std::mutex statusMutex;
    EngineStatus status{};

    std::mutex logMutex;
    std::string lastWarning;
};

void LogWarningOnce(Context& c, std::string_view message) noexcept {
    if (message.empty() || !c.core || !c.core->log) return;
    try {
        std::scoped_lock lock(c.logMutex);
        if (c.lastWarning == message) return;
        c.lastWarning = std::string(message);
        const std::string line = "Gather Egg: " + c.lastWarning;
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(line));
    } catch (...) {}
}

bool KeyDownInSnapshot(const CabbirdInputSnapshotV1& sample, std::uint32_t vk) noexcept {
    if (vk == 0u || vk > 254u) return false;
    if (vk == 0x04u) return (sample.mouse_buttons & (1u << 2u)) != 0u;
    if (vk == 0x05u || vk == 0x06u) return (sample.mouse_buttons & (1u << (vk - 2u))) != 0u;
    return (sample.keys[vk / 8u] & (1u << (vk % 8u))) != 0u;
}

std::string FormatKeyName(const cabbird::sdk::Localizer& text, std::uint32_t vk) {
    if (vk == 0u) return text.Text("settings.key_unbound", "Unbound");
    if (vk == 0x04u || vk == 0x05u || vk == 0x06u) {
        const auto num = std::to_string(vk - 1u);
        const std::string_view args[]{num};
        return text.Format("key.mouse", "Mouse {0}", args);
    }
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
        return std::string(1u, static_cast<char>(vk));
    }
    if (vk >= 0x70u && vk <= 0x87u) {
        return "F" + std::to_string(vk - 0x70u + 1u);
    }
    const auto num = std::to_string(vk);
    const std::string_view args[]{num};
    return text.Format("key.code", "Key {0}", args);
}

void CABBIRD_CALL OnToggleHotkeyPressed(void* raw, CabbirdGenerationHandleV1,
                                        const CabbirdInputSnapshotV1* sample) noexcept {
    auto* c = static_cast<Context*>(raw);
    if (!c || !sample) return;
    if (!c->running.load(std::memory_order_acquire) || c->capturingKey.load(std::memory_order_acquire)) {
        return;
    }
    const auto seq = sample->sequence;
    if (seq != 0u && seq == c->suppressKeySequence.load(std::memory_order_acquire)) {
        return;
    }
    auto prev = c->lastHotkeySequence.load(std::memory_order_acquire);
    while (seq == 0u || seq > prev) {
        if (seq == 0u || c->lastHotkeySequence.compare_exchange_weak(prev, seq, std::memory_order_acq_rel)) {
            c->pendingHotkeyPresses.fetch_add(1u, std::memory_order_acq_rel);
            return;
        }
    }
}

bool ReleaseHotkeyHandle(const CabbirdInputServiceV1* input, CabbirdGenerationHandleV1& handle,
                         CabbirdStatusV1* outError = nullptr) noexcept {
    if (handle.id == 0u) return true;
    if (!input || !input->release_hotkey) {
        handle = {};
        return true;
    }
    const auto status = input->release_hotkey(input->user, handle);
    if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) {
        handle = {};
        return true;
    }
    if (outError) *outError = status;
    return false;
}

void SyncHotkeys(Context& c, const Settings& settings) noexcept {
    const std::uint32_t desiredKey = settings.toggleKey;
    const bool dirty = c.hotkeysDirty.exchange(false, std::memory_order_acq_rel);
    if (!dirty && c.hotkeysSynced && c.registeredHotkeyKey == desiredKey) {
        return;
    }

    if (!ReleaseHotkeyHandle(c.input, c.hotkeyPrimary)) {
        c.hotkeysDirty.store(true, std::memory_order_release);
        return;
    }

    c.registeredHotkeyKey = desiredKey;
    c.hotkeysSynced = true;
    c.hotkeyConflict.store(false, std::memory_order_release);
    c.hotkeyUnavailable.store(false, std::memory_order_release);
    c.pendingHotkeyPresses.store(0u, std::memory_order_release);

    if (desiredKey == 0u) return;

    if (!c.input || c.input->struct_size < sizeof(CabbirdInputServiceV1) || !c.input->register_hotkey ||
        !c.input->release_hotkey) {
        c.hotkeyUnavailable.store(true, std::memory_order_release);
        return;
    }

    CabbirdHotkeySpecV1 spec{
        sizeof(spec), CABBIRD_INPUT_MODIFIER_V1_NONE, desiredKey, CABBIRD_HOTKEY_V1_NONE,
        StringView("gather-egg.toggle")};
    CabbirdGenerationHandleV1 handle{};
    const auto status = c.input->register_hotkey(c.input->user, &spec, OnToggleHotkeyPressed, &c, &handle);
    if (Succeeded(status) && handle.id != 0u) {
        c.hotkeyPrimary = handle;
        return;
    }

    if (status.code == CABBIRD_STATUS_V1_UNAVAILABLE) {
        c.hotkeyUnavailable.store(true, std::memory_order_release);
        return;
    }

    // Per cabbird.input contract, do not bypass a registration conflict with polling.
    c.hotkeyConflict.store(true, std::memory_order_release);
    LogWarningOnce(c, "Toggle hotkey conflicts with another binding; rebind the key in settings");
}

// Fallback only when cabbird.input register_hotkey is unavailable on the host.
bool PollToggleKeyRisingEdge(Context& c, std::uint32_t key) noexcept {
    if (key == 0u || !c.input || !c.input->snapshot || c.capturingKey.load(std::memory_order_acquire)) {
        c.prevKeyDown = false;
        return false;
    }
    CabbirdInputSnapshotV1 sample{sizeof(sample)};
    if (!Succeeded(c.input->snapshot(c.input->user, &sample))) {
        c.prevKeyDown = false;
        return false;
    }
    if (sample.sequence == c.lastInputSequence) return false;
    c.lastInputSequence = sample.sequence;

    if (sample.sequence != 0u && sample.sequence == c.suppressKeySequence.load(std::memory_order_acquire)) {
        c.prevKeyDown = KeyDownInSnapshot(sample, key);
        return false;
    }

    const std::uint32_t captureMask =
        (key >= 4u && key <= 6u)
            ? CABBIRD_INPUT_CAPTURE_V1_MOUSE
            : (CABBIRD_INPUT_CAPTURE_V1_KEYBOARD | CABBIRD_INPUT_CAPTURE_V1_TEXT);
    if ((sample.capture_flags & captureMask) != 0u) {
        c.prevKeyDown = false;
        return false;
    }

    const bool allowedMods = (sample.modifiers == CABBIRD_INPUT_MODIFIER_V1_NONE);
    bool wasPressed = false;
    if (allowedMods && c.input->was_pressed) {
        std::int32_t edge{};
        if (Succeeded(c.input->was_pressed(c.input->user, key, &edge)) && edge != 0) {
            wasPressed = true;
        }
    }
    const bool down = allowedMods && KeyDownInSnapshot(sample, key);
    const bool pressed = wasPressed || (down && !c.prevKeyDown);
    c.prevKeyDown = down;
    return pressed;
}

void HandleKeyCapture(Context& c, Settings& settings) noexcept {
    if (!c.capturingKey.load(std::memory_order_acquire) || !c.input || !c.input->snapshot ||
        !c.input->was_pressed) {
        return;
    }
    CabbirdInputSnapshotV1 sample{sizeof(sample)};
    if (!Succeeded(c.input->snapshot(c.input->user, &sample)) || sample.sequence == c.captureStartSequence) {
        return;
    }
    for (std::uint32_t vk = 4u; vk <= 254u; ++vk) {
        if (vk == 7u) continue;
        std::int32_t pressed{};
        if (!Succeeded(c.input->was_pressed(c.input->user, vk, &pressed)) || pressed == 0) continue;
        c.suppressKeySequence.store(sample.sequence, std::memory_order_release);
        if (vk == 0x1Bu) {
            c.capturingKey.store(false, std::memory_order_release);
            return;
        }
        if (vk == 0x08u || vk == 0x2Eu) {
            settings.toggleKey = 0u;
            c.hotkeysDirty.store(true, std::memory_order_release);
            c.capturingKey.store(false, std::memory_order_release);
            return;
        }
        if (IsValidBindKey(vk)) {
            settings.toggleKey = vk;
            c.hotkeysDirty.store(true, std::memory_order_release);
            c.capturingKey.store(false, std::memory_order_release);
            return;
        }
    }
    c.captureStartSequence = sample.sequence;
}

struct TickPayload {
    Context* context{};
    Settings settings{};
    CabbirdUnityPlayerSnapshotV1 player{sizeof(player)};
    EngineCommand command{EngineCommand::None};
    EngineStatus status{};
};

CabbirdStatusV1 CABBIRD_CALL RunGameTick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& payload = *static_cast<TickPayload*>(raw);
    auto& c = *payload.context;
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2u) {
            return MakeStatus(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        std::string warning;
        c.engine.Tick(*api, payload.player, payload.settings, payload.command, payload.status, warning);
        if (!warning.empty()) LogWarningOnce(c, warning);
        return Ok();
    } catch (const std::exception& e) {
        LogWarningOnce(c, e.what());
        return MakeStatus(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        LogWarningOnce(c, "Unexpected game runtime failure");
        return MakeStatus(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
}

CabbirdStatusV1 CABBIRD_CALL RunCleanupGame(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (api && api->struct_size >= sizeof(*api) && api->api_version == 2u) {
        c.engine.CleanupGame(*api);
    }
    return Ok();
}

CabbirdStatusV1 CABBIRD_CALL OnGameStopCleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    c.running.store(false, std::memory_order_release);
    if (c.il2cpp && c.il2cpp->with_runtime_v2) {
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, RunCleanupGame, &c));
    }
    return Ok();
}

std::string FormatPhaseText(const cabbird::sdk::Localizer& text, EnginePhase phase) {
    switch (phase) {
        case EnginePhase::Idle:
            return text.Text("status.phase_idle", "Status: Idle");
        case EnginePhase::Syncing:
            return text.Text("status.phase_syncing", "Status: Syncing map Kibo egg list...");
        case EnginePhase::Teleporting:
            return text.Text("status.phase_teleporting", "Status: Teleporting to next Kibo egg...");
        case EnginePhase::Settling:
            return text.Text("status.phase_settling", "Status: Loading area and terrain...");
        case EnginePhase::Collecting:
            return text.Text("status.phase_collecting", "Status: Collecting Kibo egg...");
        case EnginePhase::Returning:
            return text.Text("status.phase_returning", "Status: Returning to starting position...");
        case EnginePhase::Completed:
            return text.Text("status.phase_completed", "Status: Finished collecting map Kibo eggs");
        case EnginePhase::BagFull:
            return text.Text("status.phase_bag_full", "Status: Stopped automatically (egg bag is full)");
        case EnginePhase::Stopped:
            return text.Text("status.phase_stopped", "Status: Stopped");
        case EnginePhase::Error:
            return text.Text("status.phase_error", "Status: Stopped due to runtime or scene change");
    }
    return text.Text("status.phase_idle", "Status: Idle");
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return MakeStatus(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        const cabbird::sdk::Host services(host);
        c->core = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        c->ui = services.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        c->windows = services.Query<CabbirdWindowServiceV1>(CABBIRD_WINDOW_SERVICE_V1_ID).get();
        c->input = services.Query<CabbirdInputServiceV1>(CABBIRD_INPUT_SERVICE_V1_ID).get();
        c->il2cpp = services.Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2u).get();
        c->player = services.Query<CabbirdUnityPlayerServiceV1>(CABBIRD_UNITY_PLAYER_SERVICE_V1_ID).get();
        c->teleport =
            services.Query<CabbirdUnityPlayerTeleportServiceV1>(CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID).get();
        c->motion =
            services.Query<CabbirdUnityPlayerMotionServiceV1>(CABBIRD_UNITY_PLAYER_MOTION_SERVICE_V1_ID).get();
        c->lifecycle = services.Query<CabbirdGameLifecycleServiceV1>(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID).get();

        if (!c->core || !c->ui || !c->windows || !c->windows->register_window || !c->windows->release_window ||
            !c->windows->state || !c->windows->begin || !c->windows->end || !c->input || !c->input->snapshot ||
            !c->il2cpp || c->il2cpp->struct_size < sizeof(CabbirdIl2CppServiceV2) || !c->il2cpp->with_runtime_v2 ||
            !c->player || !c->player->snapshot || !c->teleport || !c->teleport->teleport || !c->teleport->state ||
            !c->motion || !c->motion->acquire || !c->motion->update || !c->motion->release || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup) {
            return MakeStatus(CABBIRD_STATUS_V1_UNAVAILABLE);
        }

        c->engine.BindServices(c->teleport, c->motion);
        c->store.Bind(host, c->settings);
        const auto reg = c->lifecycle->register_stop_cleanup(c->lifecycle->user, OnGameStopCleanup, c.get(),
                                                             &c->stopCleanup);
        if (!Succeeded(reg)) return reg;

        *output = c.release();
        return Ok();
    } catch (...) {
        return MakeStatus(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Gather Egg");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView(plugin_metadata::id);
        spec.title = StringView(title);
        spec.initial_width = 430.0f;
        spec.initial_height = 420.0f;
        spec.minimum_width = 360.0f;
        spec.minimum_height = 300.0f;
        spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(status)) return status;

        c.hotkeysDirty.store(true, std::memory_order_release);
        c.running.store(true, std::memory_order_release);
        return Ok();
    } catch (...) {
        return MakeStatus(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false, std::memory_order_release);
        c.capturingKey.store(false, std::memory_order_release);
        c.pendingCommand.store(EngineCommand::None, std::memory_order_release);

        CabbirdStatusV1 result = Ok();
        if (!ReleaseHotkeyHandle(c.input, c.hotkeyPrimary, &result)) {
            LogWarningOnce(c, "Failed to release toggle hotkey on stop");
        }
        c.hotkeysSynced = false;
        c.registeredHotkeyKey = 0u;

        if (c.stopCleanup.id != 0u) {
            const auto released = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.stopCleanup);
            if (Succeeded(released) || released.code == CABBIRD_STATUS_V1_NOT_FOUND) c.stopCleanup = {};
            else result = released;
        }

        if (!c.engine.ReleaseHandlesLifecycle(c.il2cpp)) {
            result = MakeStatus(CABBIRD_STATUS_V1_FAILED);
        }
        if (!c.store.Stop()) {
            LogWarningOnce(c, "Failed to flush settings on stop");
        }
        if (c.window.id != 0u) {
            const auto released = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(released) || released.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
            else result = released;
        }
        return result;
    } catch (...) {
        return MakeStatus(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try {
        delete static_cast<Context*>(raw);
    } catch (...) {}
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.running.load(std::memory_order_acquire)) return;

        Settings settings{};
        {
            std::scoped_lock lock(c.settingsMutex);
            settings = c.settings;
        }

        SyncHotkeys(c, settings);

        bool hotkeyPressed = false;
        if (c.hotkeyUnavailable.load(std::memory_order_acquire)) {
            hotkeyPressed = PollToggleKeyRisingEdge(c, settings.toggleKey);
        } else {
            hotkeyPressed = c.pendingHotkeyPresses.exchange(0u, std::memory_order_acq_rel) > 0u;
        }

        EngineCommand cmd = c.pendingCommand.exchange(EngineCommand::None, std::memory_order_acq_rel);
        if (cmd == EngineCommand::None && hotkeyPressed) {
            cmd = EngineCommand::ToggleRun;
        }

        CabbirdUnityPlayerSnapshotV1 playerSnap{sizeof(playerSnap)};
        if (!Succeeded(c.player->snapshot(c.player->user, &playerSnap))) {
            playerSnap = {sizeof(playerSnap)};
        }

        TickPayload payload{};
        payload.context = &c;
        payload.settings = settings;
        payload.player = playerSnap;
        payload.command = cmd;

        if (Succeeded(c.il2cpp->with_runtime_v2(c.il2cpp->user, RunGameTick, &payload))) {
            std::scoped_lock lock(c.statusMutex);
            c.status = std::move(payload.status);
        }
    } catch (...) {}
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!ui || !HAS_UI_FIELD(ui, text) || !HAS_UI_FIELD(ui, checkbox) || !HAS_UI_FIELD(ui, slider_float) ||
            !HAS_UI_FIELD(ui, button) || !HAS_UI_FIELD(ui, separator) || c.window.id == 0u) {
            return;
        }

        CabbirdWindowStateV1 state{sizeof(state)};
        if (!Succeeded(c.windows->state(c.windows->user, c.window, &state)) || state.open == 0) {
            c.capturingKey.store(false, std::memory_order_release);
            return;
        }
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0u, &visible))) {
            return;
        }
        struct EndWin {
            const CabbirdWindowServiceV1* windows;
            CabbirdGenerationHandleV1 handle;
            ~EndWin() { static_cast<void>(windows->end(windows->user, handle)); }
        } endWin{c.windows, c.window};

        if (visible == 0) {
            c.capturingKey.store(false, std::memory_order_release);
            return;
        }

        EngineStatus st{};
        {
            std::scoped_lock lock(c.statusMutex);
            st = c.status;
        }

        // Map & live collection status header
        if (!st.worldReady || st.sceneId <= 0) {
            ui->text(ui->user, StringView(c.text.Text("status.not_ready", "Waiting for world scene to be ready")));
        } else {
            const auto sceneStr = std::to_string(st.sceneId);
            const auto totalStr = std::to_string(st.totalEggs);
            const auto rareStr = std::to_string(st.rareEggs);
            if (st.bagEggCount >= 0) {
                const auto bagStr = std::to_string(st.bagEggCount);
                const std::string_view args[]{sceneStr, totalStr, rareStr, bagStr};
                ui->text(ui->user, StringView(c.text.Format(
                                       "status.map_summary_bag",
                                       "Map #{0} | Eggs: {1} (Rare: {2}) | Bag: {3}", args)));
            } else {
                const std::string_view args[]{sceneStr, totalStr, rareStr};
                ui->text(ui->user, StringView(c.text.Format(
                                       "status.map_summary",
                                       "Map #{0} | Eggs: {1} (Rare: {2})", args)));
            }
            if (!st.hasRemoteSync && !st.running) {
                ui->text(ui->user, StringView(c.text.Text(
                                       "status.sync_pending",
                                       "Remote egg list not synced yet; click Rescan or Start")));
            }
        }

        ui->text(ui->user, StringView(FormatPhaseText(c.text, st.phase)));

        if (st.running || st.collectedCount > 0u || st.skippedCount > 0u) {
            const auto collectedStr = std::to_string(st.collectedCount);
            const auto skippedStr = std::to_string(st.skippedCount);
            const auto remainingStr = std::to_string(st.remainingCount);
            const std::string_view args[]{collectedStr, skippedStr, remainingStr};
            ui->text(ui->user, StringView(c.text.Format(
                                   "status.progress",
                                   "Collected: {0} | Skipped: {1} | Remaining: {2}", args)));
        }

        if (st.running && st.currentEggId > 0) {
            const auto idStr = std::to_string(st.currentEggId);
            if (!st.currentEggName.empty()) {
                const std::string_view args[]{st.currentEggName, idStr};
                ui->text(ui->user, StringView(c.text.Format(
                                       "status.current_target",
                                       "Current target: {0} (#{1})", args)));
            } else {
                const std::string_view args[]{idStr};
                ui->text(ui->user, StringView(c.text.Format(
                                       "status.current_target_id",
                                       "Current target: Kibo Egg #{0}", args)));
            }
        }

        // Primary one-click action buttons
        if (st.running) {
            if (ui->button(ui->user, StringView(c.text.Label("action.stop", "Stop Collecting", "ge.stop")), 0.0f,
                           0.0f) != 0) {
                c.pendingCommand.store(EngineCommand::Stop, std::memory_order_release);
            }
        } else {
            const std::string startLabel = [&] {
                if (st.hasRemoteSync) {
                    const auto matchStr = std::to_string(st.matchingEggs);
                    const std::string_view args[]{matchStr};
                    return c.text.Format("action.start", "Collect All Eggs ({0})", args) + "###ge.start";
                }
                return c.text.Label("action.start_sync", "One-Click Collect Map Eggs", "ge.start");
            }();
            const int canStart = (st.worldReady && st.sceneId > 0) ? 1 : 0;
            const bool clicked = HAS_UI_FIELD(ui, button_enabled)
                                     ? (ui->button_enabled(ui->user, StringView(startLabel), 0.0f, 0.0f, canStart) != 0)
                                     : (canStart != 0 && ui->button(ui->user, StringView(startLabel), 0.0f, 0.0f) != 0);
            if (clicked) {
                c.pendingCommand.store(EngineCommand::Start, std::memory_order_release);
            }
            if (HAS_UI_FIELD(ui, same_line)) {
                ui->same_line(ui->user, 0.0f, -1.0f);
            }
            const std::string rescanLabel = c.text.Label("action.rescan", "Rescan Map", "ge.rescan");
            const bool rescanClicked =
                HAS_UI_FIELD(ui, button_enabled)
                    ? (ui->button_enabled(ui->user, StringView(rescanLabel), 0.0f, 0.0f, canStart) != 0)
                    : (canStart != 0 && ui->button(ui->user, StringView(rescanLabel), 0.0f, 0.0f) != 0);
            if (rescanClicked) {
                c.pendingCommand.store(EngineCommand::Rescan, std::memory_order_release);
            }
        }

        ui->separator(ui->user);

        std::scoped_lock lock(c.settingsMutex);
        const Settings before = c.settings;

        ui->text(ui->user, StringView(c.text.Text("settings.section_controls", "Hotkey & filter")));

        // Hotkey bind row
        ui->text(ui->user, StringView(c.text.Text("settings.toggle_key", "Start / stop hotkey")));
        if (HAS_UI_FIELD(ui, same_line)) {
            ui->same_line(ui->user, 0.0f, -1.0f);
        }
        const bool listening = c.capturingKey.load(std::memory_order_acquire);
        const std::string keyBtn =
            (listening ? c.text.Text("settings.key_listening", "Press a key (Esc cancels)")
                       : FormatKeyName(c.text, c.settings.toggleKey)) +
            "###ge.bind";
        if (ui->button(ui->user, StringView(keyBtn), 0.0f, 0.0f) != 0) {
            if (listening) {
                c.capturingKey.store(false, std::memory_order_release);
            } else {
                CabbirdInputSnapshotV1 sample{sizeof(sample)};
                if (Succeeded(c.input->snapshot(c.input->user, &sample))) {
                    c.captureStartSequence = sample.sequence;
                    c.capturingKey.store(true, std::memory_order_release);
                }
            }
        }
        if (HAS_UI_FIELD(ui, same_line)) {
            ui->same_line(ui->user, 0.0f, -1.0f);
        }
        if (ui->button(ui->user, StringView(c.text.Label("settings.key_clear", "Clear", "ge.clear")), 0.0f, 0.0f) !=
            0) {
            c.capturingKey.store(false, std::memory_order_release);
            c.settings.toggleKey = 0u;
            c.hotkeysDirty.store(true, std::memory_order_release);
        }
        HandleKeyCapture(c, c.settings);

        if (c.settings.toggleKey != 0u && c.hotkeyConflict.load(std::memory_order_acquire)) {
            ui->text(ui->user, StringView(c.text.Text(
                                   "settings.key_conflict",
                                   "Hotkey conflicts with another binding; rebind the key")));
        }

        ui->checkbox(ui->user,
                     StringView(c.text.Label("settings.rare_only",
                                             "Only collect rare / shiny / special Kibo eggs", "ge.rare")),
                     &c.settings.rareOnly);

        ui->separator(ui->user);
        ui->text(ui->user, StringView(c.text.Text("settings.section_behavior", "Collection behavior & safety")));

        ui->checkbox(ui->user,
                     StringView(c.text.Label("settings.sweep_nearby", "Sweep nearby eggs at each stop", "ge.sweep")),
                     &c.settings.sweepNearby);
        if (c.settings.sweepNearby != 0) {
            ui->slider_float(ui->user,
                             StringView(c.text.Label("settings.pickup_range", "Nearby sweep range (m)", "ge.range")),
                             &c.settings.pickupRange, kMinPickupRange, kMaxPickupRange);
        }
        ui->slider_float(ui->user,
                         StringView(c.text.Label("settings.settle_delay", "Arrival load wait (s)", "ge.settle")),
                         &c.settings.settleDelay, kMinSettleDelay, kMaxSettleDelay);
        ui->slider_float(ui->user,
                         StringView(c.text.Label("settings.max_stay", "Max wait per egg (s)", "ge.stay")),
                         &c.settings.maxStaySeconds, kMinMaxStaySeconds, kMaxMaxStaySeconds);
        ui->checkbox(ui->user,
                     StringView(c.text.Label("settings.auto_close_popups",
                                             "Auto-close egg obtained popups", "ge.popups")),
                     &c.settings.autoClosePopups);
        ui->checkbox(ui->user,
                     StringView(c.text.Label("settings.return_to_start",
                                             "Return to starting position when finished", "ge.return")),
                     &c.settings.returnToStart);
        ui->checkbox(ui->user,
                     StringView(c.text.Label("settings.stop_on_bag_full",
                                             "Auto-stop when egg bag is full", "ge.bagfull")),
                     &c.settings.stopOnBagFull);

        Sanitize(c.settings);
        if (c.settings != before) {
            if (c.settings.toggleKey != before.toggleKey) {
                c.hotkeysDirty.store(true, std::memory_order_release);
            }
            static_cast<void>(c.store.QueueSave(c.settings));
        }
    } catch (...) {}
}

} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(
    CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor)) {
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0u, {nullptr, 0u}};
    }
    *descriptor = {sizeof(*descriptor),
                   CABBIRD_PLUGIN_API_V1_MAJOR,
                   CABBIRD_PLUGIN_API_V1_MINOR,
                   StringView(plugin_metadata::id),
                   StringView(plugin_metadata::name),
                   StringView(plugin_metadata::author),
                   StringView(plugin_metadata::version),
                   Load,
                   Start,
                   Stop,
                   Unload,
                   Update,
                   Draw};
    return Ok();
}
