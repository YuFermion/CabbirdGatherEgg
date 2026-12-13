#pragma once

#include <cabbird/sdk/config_save_queue.hpp>
#include <cabbird/sdk/cpp.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace gather_egg {

inline constexpr std::uint32_t kDefaultToggleKey = 0u; // Unbound by default to avoid hotkey conflicts
inline constexpr float kMinPickupRange = 5.0f;
inline constexpr float kMaxPickupRange = 50.0f;
inline constexpr float kMinSettleDelay = 0.2f;
inline constexpr float kMaxSettleDelay = 5.0f;
inline constexpr float kMinMaxStaySeconds = 2.0f;
inline constexpr float kMaxMaxStaySeconds = 20.0f;
inline constexpr char kConfigSchemaId[] = "gather-egg-settings";
inline constexpr std::uint32_t kConfigSchemaVersion = 1u;

struct Settings {
    std::uint32_t toggleKey{kDefaultToggleKey};
    int rareOnly{0};
    int sweepNearby{1};
    float pickupRange{25.0f};
    float settleDelay{0.8f};
    float maxStaySeconds{6.0f};
    int autoClosePopups{1};
    int returnToStart{1};
    int stopOnBagFull{1};

    bool operator==(const Settings&) const = default;
};

inline bool IsValidBindKey(std::uint32_t vk) noexcept {
    if (vk == 0u) return true; // unbound allowed
    if (vk > 254u) return false;
    if (vk == 0x01u || vk == 0x02u || vk == 0x03u || vk == 0x07u || vk == 0x08u || vk == 0x1Bu || vk == 0x2Eu) {
        return false;
    }
    if (vk == 0x10u || vk == 0x11u || vk == 0x12u || vk == 0x5Bu || vk == 0x5Cu ||
        (vk >= 0xA0u && vk <= 0xA5u) || vk == 0x14u || vk == 0x90u || vk == 0x91u) {
        return false;
    }
    return true;
}

inline void Sanitize(Settings& s) noexcept {
    if (!IsValidBindKey(s.toggleKey)) s.toggleKey = kDefaultToggleKey;
    s.rareOnly = s.rareOnly ? 1 : 0;
    s.sweepNearby = s.sweepNearby ? 1 : 0;
    if (!std::isfinite(s.pickupRange)) s.pickupRange = 25.0f;
    s.pickupRange = std::clamp(s.pickupRange, kMinPickupRange, kMaxPickupRange);
    if (!std::isfinite(s.settleDelay)) s.settleDelay = 0.8f;
    s.settleDelay = std::clamp(s.settleDelay, kMinSettleDelay, kMaxSettleDelay);
    if (!std::isfinite(s.maxStaySeconds)) s.maxStaySeconds = 6.0f;
    s.maxStaySeconds = std::clamp(s.maxStaySeconds, kMinMaxStaySeconds, kMaxMaxStaySeconds);
    s.autoClosePopups = s.autoClosePopups ? 1 : 0;
    s.returnToStart = s.returnToStart ? 1 : 0;
    s.stopOnBagFull = s.stopOnBagFull ? 1 : 0;
}

inline std::string_view ConfigSchemaJson() noexcept {
    return R"({
  "type": "object",
  "additionalProperties": false,
  "properties": {
    "toggleKey": { "type": "integer", "minimum": 0, "maximum": 254 },
    "rareOnly": { "type": "integer", "minimum": 0, "maximum": 1 },
    "sweepNearby": { "type": "integer", "minimum": 0, "maximum": 1 },
    "pickupRange": { "type": "number", "minimum": 5, "maximum": 50 },
    "settleDelay": { "type": "number", "minimum": 0.2, "maximum": 5 },
    "maxStaySeconds": { "type": "number", "minimum": 2, "maximum": 20 },
    "autoClosePopups": { "type": "integer", "minimum": 0, "maximum": 1 },
    "returnToStart": { "type": "integer", "minimum": 0, "maximum": 1 },
    "stopOnBagFull": { "type": "integer", "minimum": 0, "maximum": 1 }
  },
  "required": [
    "toggleKey",
    "rareOnly",
    "sweepNearby",
    "pickupRange",
    "settleDelay",
    "maxStaySeconds",
    "autoClosePopups",
    "returnToStart",
    "stopOnBagFull"
  ]
})";
}

inline std::string SerializeSettings(const Settings& raw) {
    Settings s = raw;
    Sanitize(s);
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(2);
    out << "{"
        << "\"toggleKey\":" << s.toggleKey << ","
        << "\"rareOnly\":" << s.rareOnly << ","
        << "\"sweepNearby\":" << s.sweepNearby << ","
        << "\"pickupRange\":" << s.pickupRange << ","
        << "\"settleDelay\":" << s.settleDelay << ","
        << "\"maxStaySeconds\":" << s.maxStaySeconds << ","
        << "\"autoClosePopups\":" << s.autoClosePopups << ","
        << "\"returnToStart\":" << s.returnToStart << ","
        << "\"stopOnBagFull\":" << s.stopOnBagFull
        << "}";
    return out.str();
}

class JsonHandle final {
public:
    JsonHandle(const CabbirdJsonServiceV1* json, CabbirdGenerationHandleV1 handle = {}) noexcept
        : json_(json), handle_(handle) {}
    JsonHandle(const JsonHandle&) = delete;
    JsonHandle& operator=(const JsonHandle&) = delete;
    ~JsonHandle() {
        if (json_ && json_->release && handle_.id != 0u) {
            static_cast<void>(json_->release(json_->user, handle_));
        }
    }
    [[nodiscard]] CabbirdGenerationHandleV1 Get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_.id != 0u; }

private:
    const CabbirdJsonServiceV1* json_{};
    CabbirdGenerationHandleV1 handle_{};
};

inline bool ParseSettings(const CabbirdJsonServiceV1* json, std::string_view document, Settings& out) noexcept {
    if (!json || json->struct_size < sizeof(CabbirdJsonServiceV1) || !json->parse || !json->release ||
        !json->kind || !json->object_find || !json->number_value) {
        return false;
    }
    CabbirdGenerationHandleV1 root_raw{};
    if (!cabbird::sdk::Succeeded(json->parse(json->user, cabbird::sdk::StringView(document), &root_raw))) {
        return false;
    }
    JsonHandle root(json, root_raw);
    std::uint32_t root_kind{};
    if (!cabbird::sdk::Succeeded(json->kind(json->user, root.Get(), &root_kind)) ||
        root_kind != CABBIRD_JSON_V1_OBJECT) {
        return false;
    }

    Settings loaded = out;
    const auto read_number = [&](std::string_view key, double& dest) -> bool {
        CabbirdGenerationHandleV1 child_raw{};
        if (!cabbird::sdk::Succeeded(
                json->object_find(json->user, root.Get(), cabbird::sdk::StringView(key), &child_raw))) {
            return false;
        }
        JsonHandle child(json, child_raw);
        std::uint32_t child_kind{};
        if (!cabbird::sdk::Succeeded(json->kind(json->user, child.Get(), &child_kind)) ||
            child_kind != CABBIRD_JSON_V1_NUMBER) {
            return false;
        }
        double value{};
        if (!cabbird::sdk::Succeeded(json->number_value(json->user, child.Get(), &value)) ||
            !std::isfinite(value)) {
            return false;
        }
        dest = value;
        return true;
    };

    const auto read_toggle = [&](std::string_view key, int& dest) {
        double v{};
        if (read_number(key, v)) dest = (v >= 0.5) ? 1 : 0;
    };

    double num{};
    if (read_number("toggleKey", num) && num >= 0.0 && num <= 254.0) {
        loaded.toggleKey = static_cast<std::uint32_t>(std::llround(num));
    }
    read_toggle("rareOnly", loaded.rareOnly);
    read_toggle("sweepNearby", loaded.sweepNearby);
    if (read_number("pickupRange", num)) {
        loaded.pickupRange = static_cast<float>(num);
    }
    if (read_number("settleDelay", num)) {
        loaded.settleDelay = static_cast<float>(num);
    }
    if (read_number("maxStaySeconds", num)) {
        loaded.maxStaySeconds = static_cast<float>(num);
    }
    read_toggle("autoClosePopups", loaded.autoClosePopups);
    read_toggle("returnToStart", loaded.returnToStart);
    read_toggle("stopOnBagFull", loaded.stopOnBagFull);

    Sanitize(loaded);
    out = loaded;
    return true;
}

class SettingsStore final {
public:
    void Bind(const CabbirdHostApiV1* host, Settings& settings) noexcept {
        Reset();
        const cabbird::sdk::Host services(host);
        const auto cfg = services.Query<CabbirdConfigServiceV1>(
            CABBIRD_CONFIG_SERVICE_V1_ID, CABBIRD_CONFIG_SERVICE_V1_VERSION);
        const auto json = services.Query<CabbirdJsonServiceV1>(
            CABBIRD_JSON_SERVICE_V1_ID, CABBIRD_JSON_SERVICE_V1_VERSION);
        if (!cfg || cfg->struct_size < sizeof(CabbirdConfigServiceV1) || !cfg->register_schema ||
            !cfg->unregister_schema || !cfg->read || !cfg->write_atomic) {
            return;
        }
        config_ = cfg.get();
        json_ = json.get();

        const auto schema = ConfigSchemaJson();
        const CabbirdByteSpanV1 schema_bytes{
            reinterpret_cast<const std::uint8_t*>(schema.data()), schema.size()};
        if (!cabbird::sdk::Succeeded(config_->register_schema(
                config_->user, cabbird::sdk::StringView(kConfigSchemaId), kConfigSchemaVersion,
                schema_bytes, &schema_handle_))) {
            config_ = nullptr;
            json_ = nullptr;
            schema_handle_ = {};
            return;
        }
        queue_.Bind(host, config_, kConfigSchemaId, kConfigSchemaVersion);

        // Two-call read protocol for persisted JSON settings.
        std::vector<std::uint8_t> buffer(1024u);
        std::uint32_t stored_version{};
        std::size_t size = buffer.size();
        auto status = config_->read(config_->user, cabbird::sdk::StringView(kConfigSchemaId),
                                    &stored_version, {buffer.data(), buffer.size()}, &size);
        if (status.code == CABBIRD_STATUS_V1_BUFFER_TOO_SMALL && size > 0u && size <= 65536u) {
            buffer.resize(size);
            status = config_->read(config_->user, cabbird::sdk::StringView(kConfigSchemaId),
                                   &stored_version, {buffer.data(), buffer.size()}, &size);
        }
        if (cabbird::sdk::Succeeded(status) && size > 0u && size <= buffer.size()) {
            const std::string_view text(reinterpret_cast<const char*>(buffer.data()), size);
            static_cast<void>(ParseSettings(json_, text, settings));
        }
    }

    bool QueueSave(const Settings& settings) noexcept {
        if (!config_) return true;
        try {
            return queue_.Queue(SerializeSettings(settings));
        } catch (...) {
            return false;
        }
    }

    bool Stop() noexcept {
        bool ok = true;
        if (config_) {
            ok = queue_.Flush();
            if (schema_handle_.id != 0u && config_->unregister_schema) {
                const auto released = config_->unregister_schema(config_->user, schema_handle_);
                if (!cabbird::sdk::Succeeded(released) && released.code != CABBIRD_STATUS_V1_NOT_FOUND) {
                    ok = false;
                }
            }
        }
        Reset();
        return ok;
    }

private:
    void Reset() noexcept {
        queue_.Reset();
        config_ = nullptr;
        json_ = nullptr;
        schema_handle_ = {};
    }

    const CabbirdConfigServiceV1* config_{};
    const CabbirdJsonServiceV1* json_{};
    CabbirdGenerationHandleV1 schema_handle_{};
    cabbird::sdk::ConfigSaveQueue queue_;
};

} // namespace gather_egg
