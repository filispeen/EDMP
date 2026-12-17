#include "hijack_manager.h"

#include <algorithm>
#include <charconv>
#include <locale>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace edmp {
namespace {

constexpr float kMinMaxDistanceM = 1.0f;
constexpr float kMaxMaxDistanceM = 500.0f;
constexpr float kDefaultMaxDistanceM = 32.0f;

void SkipWs(std::string_view s, std::size_t& pos) noexcept {
    while (pos < s.size() &&
           (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
        ++pos;
    }
}

bool ParseJsonString(std::string_view s, std::size_t& pos, std::string& out) {
    SkipWs(s, pos);
    if (pos >= s.size() || s[pos] != '"') {
        return false;
    }
    ++pos;
    std::string val;
    while (pos < s.size()) {
        const char ch = s[pos++];
        if (ch == '"') {
            out = std::move(val);
            return true;
        }
        if (ch == '\\') {
            if (pos >= s.size()) {
                return false;
            }
            const char esc = s[pos++];
            switch (esc) {
                case '"':
                case '\\':
                case '/':
                    val.push_back(esc);
                    break;
                case 'n':
                    val.push_back('\n');
                    break;
                case 'r':
                    val.push_back('\r');
                    break;
                case 't':
                    val.push_back('\t');
                    break;
                default:
                    val.push_back(esc);
                    break;
            }
        } else {
            val.push_back(ch);
        }
    }
    return false;
}

bool ParseJsonBool(std::string_view s, std::size_t& pos, bool& out) noexcept {
    SkipWs(s, pos);
    if (s.substr(pos, 4u) == "true") {
        pos += 4u;
        out = true;
        return true;
    }
    if (s.substr(pos, 5u) == "false") {
        pos += 5u;
        out = false;
        return true;
    }
    return false;
}

bool ParseJsonNumberToken(std::string_view s, std::size_t& pos, std::string_view& out_tok) noexcept {
    SkipWs(s, pos);
    const std::size_t start = pos;
    while (pos < s.size()) {
        const char ch = s[pos];
        if ((ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.' || ch == 'e' ||
            ch == 'E' || ch == 'x' || ch == 'X' || (ch >= 'a' && ch <= 'f') ||
            (ch >= 'A' && ch <= 'F')) {
            ++pos;
        } else {
            break;
        }
    }
    if (pos == start) {
        return false;
    }
    out_tok = s.substr(start, pos - start);
    return true;
}

bool ParseEventIdStringOrNumber(std::string_view tok, wwise::AkUniqueID& out_id) noexcept {
    while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.front()))) {
        tok.remove_prefix(1u);
    }
    while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.back()))) {
        tok.remove_suffix(1u);
    }
    if (tok.empty()) {
        return false;
    }
    int base = 10;
    if (tok.size() > 2u && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
        base = 16;
        tok.remove_prefix(2u);
    }
    std::uint32_t v = 0u;
    const auto [ptr, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), v, base);
    if (ec == std::errc{} && ptr == tok.data() + tok.size() && v != 0u) {
        out_id = v;
        return true;
    }
    return false;
}

bool SkipJsonValue(std::string_view s, std::size_t& pos, int depth = 0) {
    if (depth > 16) {
        return false;
    }
    SkipWs(s, pos);
    if (pos >= s.size()) {
        return false;
    }
    const char ch = s[pos];
    if (ch == '"') {
        std::string ignored;
        return ParseJsonString(s, pos, ignored);
    }
    if (ch == '{') {
        ++pos;
        SkipWs(s, pos);
        if (pos < s.size() && s[pos] == '}') {
            ++pos;
            return true;
        }
        while (pos < s.size()) {
            std::string key;
            if (!ParseJsonString(s, pos, key)) {
                return false;
            }
            SkipWs(s, pos);
            if (pos >= s.size() || s[pos] != ':') {
                return false;
            }
            ++pos;
            if (!SkipJsonValue(s, pos, depth + 1)) {
                return false;
            }
            SkipWs(s, pos);
            if (pos < s.size() && s[pos] == ',') {
                ++pos;
                continue;
            }
            if (pos < s.size() && s[pos] == '}') {
                ++pos;
                return true;
            }
            return false;
        }
        return false;
    }
    if (ch == '[') {
        ++pos;
        SkipWs(s, pos);
        if (pos < s.size() && s[pos] == ']') {
            ++pos;
            return true;
        }
        while (pos < s.size()) {
            if (!SkipJsonValue(s, pos, depth + 1)) {
                return false;
            }
            SkipWs(s, pos);
            if (pos < s.size() && s[pos] == ',') {
                ++pos;
                continue;
            }
            if (pos < s.size() && s[pos] == ']') {
                ++pos;
                return true;
            }
            return false;
        }
        return false;
    }
    if (s.substr(pos, 4u) == "true") {
        pos += 4u;
        return true;
    }
    if (s.substr(pos, 5u) == "false") {
        pos += 5u;
        return true;
    }
    if (s.substr(pos, 4u) == "null") {
        pos += 4u;
        return true;
    }
    std::string_view num;
    return ParseJsonNumberToken(s, pos, num);
}

bool ParseRuleObject(std::string_view s, std::size_t& pos, HijackRule& out_rule) {
    SkipWs(s, pos);
    if (pos >= s.size() || s[pos] != '{') {
        return false;
    }
    ++pos;
    HijackRule r{};
    bool has_event_id = false;

    SkipWs(s, pos);
    if (pos < s.size() && s[pos] == '}') {
        ++pos;
        return false;
    }
    while (pos < s.size()) {
        std::string key;
        if (!ParseJsonString(s, pos, key)) {
            return false;
        }
        SkipWs(s, pos);
        if (pos >= s.size() || s[pos] != ':') {
            return false;
        }
        ++pos;
        SkipWs(s, pos);

        if (key == "event_id") {
            if (pos < s.size() && s[pos] == '"') {
                std::string str_val;
                if (!ParseJsonString(s, pos, str_val)) {
                    return false;
                }
                if (ParseEventIdStringOrNumber(str_val, r.event_id)) {
                    has_event_id = true;
                }
            } else {
                std::string_view tok;
                if (!ParseJsonNumberToken(s, pos, tok)) {
                    return false;
                }
                if (ParseEventIdStringOrNumber(tok, r.event_id)) {
                    has_event_id = true;
                }
            }
        } else if (key == "label") {
            if (!ParseJsonString(s, pos, r.label)) {
                return false;
            }
        } else if (key == "enabled") {
            if (!ParseJsonBool(s, pos, r.enabled)) {
                return false;
            }
        } else if (key == "duck_suit_helmet") {
            if (!ParseJsonBool(s, pos, r.duck_suit_helmet)) {
                return false;
            }
        } else if (key == "max_distance_m") {
            std::string_view tok;
            if (!ParseJsonNumberToken(s, pos, tok)) {
                return false;
            }
            float v = 0.0f;
            const char* first = tok.data();
            const char* last = tok.data() + tok.size();
            const auto res = std::from_chars(first, last, v);
            if (res.ec != std::errc{} || res.ptr != last || !std::isfinite(v)) {
                return false;
            }
            r.max_distance_m = std::clamp(v, kMinMaxDistanceM, kMaxMaxDistanceM);
        } else {
            if (!SkipJsonValue(s, pos)) {
                return false;
            }
        }

        SkipWs(s, pos);
        if (pos < s.size() && s[pos] == ',') {
            ++pos;
            continue;
        }
        if (pos < s.size() && s[pos] == '}') {
            ++pos;
            if (!has_event_id) {
                return false;
            }
            out_rule = std::move(r);
            return true;
        }
        return false;
    }
    return false;
}

bool ParseRulesArray(std::string_view s, std::size_t& pos, std::vector<HijackRule>& out_rules) {
    SkipWs(s, pos);
    if (pos >= s.size() || s[pos] != '[') {
        return false;
    }
    ++pos;
    SkipWs(s, pos);
    if (pos < s.size() && s[pos] == ']') {
        ++pos;
        return true;
    }
    while (pos < s.size()) {
        HijackRule r{};
        if (!ParseRuleObject(s, pos, r)) {
            return false;
        }
        out_rules.push_back(std::move(r));
        SkipWs(s, pos);
        if (pos < s.size() && s[pos] == ',') {
            ++pos;
            continue;
        }
        if (pos < s.size() && s[pos] == ']') {
            ++pos;
            return true;
        }
        return false;
    }
    return false;
}

std::string EscapeJsonString(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4u);
    for (char ch : s) {
        switch (ch) {
            case '"':
                out.append("\\\"");
                break;
            case '\\':
                out.append("\\\\");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
    return out;
}

}  // namespace

HijackRulesConfig HijackRulesConfig::Default() {
    HijackRulesConfig cfg{};
    HijackRule bar{};
    bar.event_id = kDefaultBarJukeboxEventId;
    bar.label = "Concourse Bar Jukebox";
    bar.enabled = true;
    bar.max_distance_m = kDefaultMaxDistanceM;
    bar.duck_suit_helmet = true;
    cfg.rules.push_back(std::move(bar));
    return cfg;
}

HijackRulesConfig HijackRulesConfig::ParseJson(std::string_view json_text) {
    if (json_text.size() >= 3u && static_cast<unsigned char>(json_text[0]) == 0xEFu &&
        static_cast<unsigned char>(json_text[1]) == 0xBBu &&
        static_cast<unsigned char>(json_text[2]) == 0xBFu) {
        json_text.remove_prefix(3u);
    }

    std::size_t pos = 0u;
    SkipWs(json_text, pos);
    if (pos >= json_text.size()) {
        return Default();
    }

    std::vector<HijackRule> parsed;
    bool ok = false;
    if (json_text[pos] == '[') {
        ok = ParseRulesArray(json_text, pos, parsed);
    } else if (json_text[pos] == '{') {
        ++pos;
        SkipWs(json_text, pos);
        if (pos < json_text.size() && json_text[pos] == '}') {
            return Default();
        }
        bool found_rules = false;
        while (pos < json_text.size()) {
            std::string key;
            if (!ParseJsonString(json_text, pos, key)) {
                return Default();
            }
            SkipWs(json_text, pos);
            if (pos >= json_text.size() || json_text[pos] != ':') {
                return Default();
            }
            ++pos;
            if (key == "rules") {
                if (!ParseRulesArray(json_text, pos, parsed)) {
                    return Default();
                }
                found_rules = true;
            } else {
                if (!SkipJsonValue(json_text, pos)) {
                    return Default();
                }
            }
            SkipWs(json_text, pos);
            if (pos < json_text.size() && json_text[pos] == ',') {
                ++pos;
                continue;
            }
            if (pos < json_text.size() && json_text[pos] == '}') {
                ++pos;
                ok = found_rules;
                break;
            }
            return Default();
        }
    }

    if (ok) {
        SkipWs(json_text, pos);
        if (pos != json_text.size()) {
            ok = false;
        }
    }

    if (!ok || parsed.empty()) {
        return Default();
    }

    HijackRulesConfig cfg{};
    cfg.rules = std::move(parsed);
    return cfg;
}

HijackRulesConfig HijackRulesConfig::LoadFromFile(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return Default();
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return ParseJson(oss.str());
}

std::string HijackRulesConfig::SerializeJson() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "{\n  \"rules\": [\n";
    for (std::size_t i = 0u; i < rules.size(); ++i) {
        const auto& r = rules[i];
        char hex_buf[16]{};
        std::snprintf(hex_buf, sizeof(hex_buf), "0x%08x", r.event_id);
        oss << "    {\n"
            << "      \"event_id\": \"" << hex_buf << "\",\n"
            << "      \"label\": \"" << EscapeJsonString(r.label) << "\",\n"
            << "      \"enabled\": " << (r.enabled ? "true" : "false") << ",\n"
            << "      \"max_distance_m\": " << std::fixed << std::setprecision(1)
            << std::clamp(r.max_distance_m, kMinMaxDistanceM, kMaxMaxDistanceM) << ",\n"
            << "      \"duck_suit_helmet\": " << (r.duck_suit_helmet ? "true" : "false") << "\n"
            << "    }" << ((i + 1u < rules.size()) ? "," : "") << "\n";
    }
    oss << "  ]\n}\n";
    return oss.str();
}

bool HijackRulesConfig::SaveToFile(const std::filesystem::path& path) const {
    const std::string content = SerializeJson();
    std::filesystem::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.flush();
        if (!ofs.good()) {
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    return true;
}

HijackManager::HijackManager() : rules_(HijackRulesConfig::Default()) {
    for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
        pool_[i].shadow_go = HijackShadowGoForSlot(i);
    }
}

HijackManager::HijackManager(HijackOrigDispatch dispatch) : HijackManager() {
    dispatch_ = std::move(dispatch);
}

void HijackManager::SetDispatch(HijackOrigDispatch dispatch) {
    std::unique_lock<std::shared_mutex> lk(mutex_);
    dispatch_ = std::move(dispatch);
}

void HijackManager::SetRules(HijackRulesConfig rules) {
    std::unique_lock<std::shared_mutex> lk(mutex_);
    rules_ = std::move(rules);
}

HijackRulesConfig HijackManager::GetRules() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    return rules_;
}

void HijackManager::SetEnabled(bool enabled, std::uint64_t now_ms) {
    const bool prev = enabled_.exchange(enabled, std::memory_order_acq_rel);
    if (prev && !enabled) {
        DisableAll(/*immediate=*/false, now_ms);
    }
}

void HijackManager::EnsureOrigCacheCapacityLocked() {
    if (orig_cache_.size() >= kMaxOrigCacheEntries) {
        for (auto it = orig_cache_.begin(); it != orig_cache_.end();) {
            if (active_by_orig_.find(it->first) == active_by_orig_.end()) {
                it = orig_cache_.erase(it);
                if (orig_cache_.size() < kMaxOrigCacheEntries) {
                    break;
                }
            } else {
                ++it;
            }
        }
    }
}

void HijackManager::OnSetDefaultListeners(const wwise::AkGameObjectID* listener_ids,
                                          wwise::AkUInt32 count) {
    std::unique_lock<std::shared_mutex> lk(mutex_);
    default_listeners_.clear();
    if (!listener_ids || count == 0u) {
        return;
    }
    const std::size_t n = std::min<std::size_t>(count, kMaxCachedListeners);
    for (std::size_t i = 0u; i < n; ++i) {
        const auto lid = listener_ids[i];
        if (lid != wwise::AK_INVALID_GAME_OBJECT &&
            std::find(default_listeners_.begin(), default_listeners_.end(), lid) ==
                default_listeners_.end()) {
            default_listeners_.push_back(lid);
        }
    }
}

void HijackManager::OnAddDefaultListener(wwise::AkGameObjectID listener_id) {
    if (listener_id == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    if (default_listeners_.size() < kMaxCachedListeners &&
        std::find(default_listeners_.begin(), default_listeners_.end(), listener_id) ==
            default_listeners_.end()) {
        default_listeners_.push_back(listener_id);
    }
}

void HijackManager::OnSetListeners(wwise::AkGameObjectID orig_go,
                                   const wwise::AkGameObjectID* listener_ids,
                                   wwise::AkUInt32 count) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go)) {
        return;
    }
    wwise::AkGameObjectID shadow_go = wwise::AK_INVALID_GAME_OBJECT;
    WwiseApi::FnSetListeners fn_set_listeners = nullptr;
    WwiseApi::FnSetGameObjectOutputBusVolume fn_set_vol = nullptr;
    std::vector<wwise::AkGameObjectID> mirrored_listeners;
    std::vector<VolumeOp> mute_ops;
    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        EnsureOrigCacheCapacityLocked();
        auto& cache = orig_cache_[orig_go];
        cache.explicit_listeners.clear();
        if (listener_ids && count > 0u) {
            const std::size_t n = std::min<std::size_t>(count, kMaxCachedListeners);
            for (std::size_t i = 0u; i < n; ++i) {
                const auto lid = listener_ids[i];
                if (lid != wwise::AK_INVALID_GAME_OBJECT &&
                    std::find(cache.explicit_listeners.begin(), cache.explicit_listeners.end(),
                              lid) == cache.explicit_listeners.end()) {
                    cache.explicit_listeners.push_back(lid);
                }
            }
        }
        const auto it = active_by_orig_.find(orig_go);
        if (it != active_by_orig_.end()) {
            auto& slot = pool_[it->second];
            if (slot.state == SlotState::Active) {
                shadow_go = slot.shadow_go;
                mirrored_listeners = cache.explicit_listeners;
                fn_set_listeners = dispatch_.set_listeners;
                fn_set_vol = dispatch_.set_output_bus_volume;
                for (const auto lid : mirrored_listeners) {
                    if (slot.cached_listener_vols.find(lid) == slot.cached_listener_vols.end()) {
                        float prev_vol = 1.0f;
                        const auto vit = cache.listener_vols.find(lid);
                        if (vit != cache.listener_vols.end()) {
                            prev_vol = vit->second;
                        }
                        slot.cached_listener_vols[lid] = prev_vol;
                    }
                    mute_ops.push_back({orig_go, lid, 0.0f});
                }
            }
        }
    }

    if (shadow_go != wwise::AK_INVALID_GAME_OBJECT) {
        if (fn_set_listeners) {
            if (!mirrored_listeners.empty()) {
                (void)fn_set_listeners(shadow_go, mirrored_listeners.data(),
                                       static_cast<wwise::AkUInt32>(mirrored_listeners.size()));
            } else {
                (void)fn_set_listeners(shadow_go, nullptr, 0u);
            }
        }
        if (fn_set_vol) {
            for (const auto& op : mute_ops) {
                (void)fn_set_vol(op.emitter, op.listener, op.volume);
            }
        }
    }
}

void HijackManager::OnAddListener(wwise::AkGameObjectID orig_go,
                                  wwise::AkGameObjectID listener_id) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go) ||
        listener_id == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    wwise::AkGameObjectID shadow_go = wwise::AK_INVALID_GAME_OBJECT;
    WwiseApi::FnSetListeners fn_set_listeners = nullptr;
    WwiseApi::FnSetGameObjectOutputBusVolume fn_set_vol = nullptr;
    std::vector<wwise::AkGameObjectID> mirrored_listeners;
    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        EnsureOrigCacheCapacityLocked();
        auto& cache = orig_cache_[orig_go];
        if (cache.explicit_listeners.size() < kMaxCachedListeners &&
            std::find(cache.explicit_listeners.begin(), cache.explicit_listeners.end(),
                      listener_id) == cache.explicit_listeners.end()) {
            cache.explicit_listeners.push_back(listener_id);
        }
        const auto it = active_by_orig_.find(orig_go);
        if (it != active_by_orig_.end()) {
            auto& slot = pool_[it->second];
            if (slot.state == SlotState::Active) {
                shadow_go = slot.shadow_go;
                mirrored_listeners = cache.explicit_listeners;
                fn_set_listeners = dispatch_.set_listeners;
                fn_set_vol = dispatch_.set_output_bus_volume;
                if (slot.cached_listener_vols.find(listener_id) ==
                    slot.cached_listener_vols.end()) {
                    float prev_vol = 1.0f;
                    const auto vit = cache.listener_vols.find(listener_id);
                    if (vit != cache.listener_vols.end()) {
                        prev_vol = vit->second;
                    }
                    slot.cached_listener_vols[listener_id] = prev_vol;
                }
            }
        }
    }

    if (shadow_go != wwise::AK_INVALID_GAME_OBJECT) {
        if (fn_set_listeners && !mirrored_listeners.empty()) {
            (void)fn_set_listeners(shadow_go, mirrored_listeners.data(),
                                   static_cast<wwise::AkUInt32>(mirrored_listeners.size()));
        }
        if (fn_set_vol) {
            (void)fn_set_vol(orig_go, listener_id, 0.0f);
        }
    }
}

std::vector<wwise::AkGameObjectID> HijackManager::CollectEffectiveListenersLocked(
    wwise::AkGameObjectID orig_go) const {
    std::vector<wwise::AkGameObjectID> out;
    auto add_unique = [&](wwise::AkGameObjectID lid) {
        if (lid == wwise::AK_INVALID_GAME_OBJECT) {
            return;
        }
        if (std::find(out.begin(), out.end(), lid) == out.end()) {
            out.push_back(lid);
        }
    };
    const auto it = orig_cache_.find(orig_go);
    if (it != orig_cache_.end()) {
        for (const auto lid : it->second.explicit_listeners) {
            add_unique(lid);
        }
        for (const auto& [lid, cached_vol] : it->second.listener_vols) {
            (void)cached_vol;
            add_unique(lid);
        }
    }
    for (const auto lid : default_listeners_) {
        add_unique(lid);
    }
    return out;
}

const HijackRule* HijackManager::FindMatchingRuleLocked(wwise::AkUniqueID event_id) const noexcept {
    if (event_id == wwise::AK_INVALID_UNIQUE_ID) {
        return nullptr;
    }
    for (const auto& r : rules_.rules) {
        if (r.enabled && r.event_id == event_id) {
            return &r;
        }
    }
    return nullptr;
}

bool HijackManager::BeginHijackInternal(wwise::AkGameObjectID orig_go, wwise::AkUniqueID event_id,
                                        wwise::AkPlayingID orig_playing_id, const HijackRule& rule,
                                        std::uint64_t now_ms) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go)) {
        return false;
    }

    std::size_t slot_idx = kEdmpHijackShadowPoolSize;
    wwise::AkGameObjectID shadow_go = wwise::AK_INVALID_GAME_OBJECT;
    std::uint64_t alloc_gen = 0u;
    bool already_hijacked = false;
    bool pool_exhausted = false;
    std::vector<wwise::AkGameObjectID> listeners;
    std::vector<VolumeOp> mute_ops;
    OrigEmitterCache snapshot_cache{};
    bool has_cache = false;
    HijackOrigDispatch dispatch_copy{};

    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        dispatch_copy = dispatch_;

        const auto existing_it = active_by_orig_.find(orig_go);
        if (existing_it != active_by_orig_.end()) {
            auto& slot = pool_[existing_it->second];
            if (slot.state == SlotState::Active) {
                already_hijacked = true;
                slot.orig_playing_id = orig_playing_id;
                listeners = CollectEffectiveListenersLocked(orig_go);
                const auto cit = orig_cache_.find(orig_go);
                for (const auto lid : listeners) {
                    if (slot.cached_listener_vols.find(lid) == slot.cached_listener_vols.end()) {
                        float prev_vol = 1.0f;
                        if (cit != orig_cache_.end()) {
                            const auto vit = cit->second.listener_vols.find(lid);
                            if (vit != cit->second.listener_vols.end()) {
                                prev_vol = vit->second;
                            }
                        }
                        slot.cached_listener_vols[lid] = prev_vol;
                    }
                    mute_ops.push_back({orig_go, lid, 0.0f});
                }
            }
        }

        if (!already_hijacked) {
            for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
                if (pool_[i].state == SlotState::Free) {
                    slot_idx = i;
                    break;
                }
            }
            if (slot_idx >= kEdmpHijackShadowPoolSize) {
                pool_exhausted = true;
            }

            if (!pool_exhausted) {
                listeners = CollectEffectiveListenersLocked(orig_go);
                const auto cit = orig_cache_.find(orig_go);
                if (cit != orig_cache_.end()) {
                    snapshot_cache = cit->second;
                    has_cache = true;
                }

                auto& slot = pool_[slot_idx];
                slot.state = SlotState::Active;
                slot.orig_go = orig_go;
                slot.event_id = event_id;
                slot.orig_playing_id = orig_playing_id;
                slot.shadow_playing_id = wwise::AK_INVALID_PLAYING_ID;
                slot.rule = rule;
                slot.fade_start_ms = now_ms;
                alloc_gen = ++slot.generation;
                slot.cached_listener_vols.clear();

                for (const auto lid : listeners) {
                    float prev_vol = 1.0f;
                    if (has_cache) {
                        const auto vit = snapshot_cache.listener_vols.find(lid);
                        if (vit != snapshot_cache.listener_vols.end()) {
                            prev_vol = vit->second;
                        }
                    }
                    slot.cached_listener_vols[lid] = prev_vol;
                    mute_ops.push_back({orig_go, lid, 0.0f});
                }

                shadow_go = slot.shadow_go;
                active_by_orig_[orig_go] = slot_idx;
            }
        }
    }

    if (pool_exhausted) {
        if (dispatch_copy.log_line) {
            std::ostringstream oss;
            oss << "HijackManager: shadowGo pool exhausted (32/32) -> fail-open for origGo=0x"
                << std::hex << orig_go << " event=0x" << event_id;
            dispatch_copy.log_line(oss.str());
        }
        return false;
    }

    if (already_hijacked) {
        if (dispatch_copy.set_output_bus_volume) {
            for (const auto& op : mute_ops) {
                (void)dispatch_copy.set_output_bus_volume(op.emitter, op.listener, op.volume);
            }
        }
        return true;
    }

    // 1. Mirror current listeners, position(s), obstruction/occlusion, and AuxBus sends to shadowGo.
    if (dispatch_copy.set_listeners && !listeners.empty()) {
        (void)dispatch_copy.set_listeners(shadow_go, listeners.data(),
                                          static_cast<wwise::AkUInt32>(listeners.size()));
    }
    if (has_cache) {
        if (snapshot_cache.has_multi_pos && dispatch_copy.set_multiple_positions &&
            snapshot_cache.multi_pos_count > 0u) {
            (void)dispatch_copy.set_multiple_positions(shadow_go, snapshot_cache.multi_pos,
                                                       snapshot_cache.multi_pos_count,
                                                       snapshot_cache.multi_pos_type);
        } else if (snapshot_cache.has_single_pos && dispatch_copy.set_position) {
            (void)dispatch_copy.set_position(shadow_go, snapshot_cache.single_pos);
        }
        if (dispatch_copy.set_obstruction_occlusion) {
            for (const auto& [lid, oo] : snapshot_cache.listener_obs_occ) {
                (void)dispatch_copy.set_obstruction_occlusion(shadow_go, lid, oo.obs, oo.occ);
            }
        }
        if (dispatch_copy.set_aux_send_values && snapshot_cache.aux_send_count > 0u) {
            wwise::AkAuxSendValue aux_copy[kMaxCachedAuxSends]{};
            const wwise::AkUInt32 cnt =
                std::min<wwise::AkUInt32>(snapshot_cache.aux_send_count,
                                          static_cast<wwise::AkUInt32>(kMaxCachedAuxSends));
            for (wwise::AkUInt32 i = 0u; i < cnt; ++i) {
                aux_copy[i] = snapshot_cache.aux_sends[i];
            }
            (void)dispatch_copy.set_aux_send_values(shadow_go, aux_copy, cnt);
        }
    }

    // 2. Mute origGo across all effective listeners via g_orig_set_output_bus_volume.
    if (dispatch_copy.set_output_bus_volume) {
        for (const auto& op : mute_ops) {
            (void)dispatch_copy.set_output_bus_volume(op.emitter, op.listener, op.volume);
        }
    }

    // 3. Start 3D CAkSound on shadowGo (if engine callback is bound). Fail-open on error!
    if (dispatch_copy.start_shadow_voice) {
        const wwise::AkPlayingID shadow_pid =
            dispatch_copy.start_shadow_voice(shadow_go, slot_idx, rule);
        if (shadow_pid == wwise::AK_INVALID_PLAYING_ID) {
            // Fail-open rollback: unmute origGo and return shadowGo slot to Free immediately.
            std::vector<VolumeOp> restore_ops;
            {
                std::unique_lock<std::shared_mutex> lk(mutex_);
                auto& slot = pool_[slot_idx];
                if (slot.state == SlotState::Active && slot.orig_go == orig_go && slot.generation == alloc_gen) {
                    for (const auto& [lid, vol] : slot.cached_listener_vols) {
                        restore_ops.push_back({orig_go, lid, vol});
                    }
                    active_by_orig_.erase(orig_go);
                    slot.state = SlotState::Free;
                    slot.orig_go = wwise::AK_INVALID_GAME_OBJECT;
                    slot.event_id = 0u;
                    slot.orig_playing_id = wwise::AK_INVALID_PLAYING_ID;
                    slot.shadow_playing_id = wwise::AK_INVALID_PLAYING_ID;
                    slot.cached_listener_vols.clear();
                }
            }
            if (dispatch_copy.set_output_bus_volume) {
                for (const auto& op : restore_ops) {
                    (void)dispatch_copy.set_output_bus_volume(op.emitter, op.listener, op.volume);
                }
            }
            if (dispatch_copy.log_line) {
                std::ostringstream oss;
                oss << "HijackManager: start_shadow_voice failed for origGo=0x" << std::hex
                    << orig_go << " shadowGo=0x" << shadow_go << " -> fail-open unmuted origGo";
                dispatch_copy.log_line(oss.str());
            }
            return false;
        }

        bool stop_orphan = false;
        {
            std::unique_lock<std::shared_mutex> lk(mutex_);
            auto& slot = pool_[slot_idx];
            if (slot.state == SlotState::Active && slot.orig_go == orig_go && slot.generation == alloc_gen) {
                slot.shadow_playing_id = shadow_pid;
            } else {
                // Slot was released/unregistered concurrently while start_shadow_voice was running.
                stop_orphan = true;
            }
        }
        if (stop_orphan) {
            if (dispatch_copy.stop_playing_id) {
                dispatch_copy.stop_playing_id(shadow_pid, 0,
                                              wwise::AkCurveInterpolation_Linear);
            }
            return false;
        }
    }

    if (dispatch_copy.on_active_hijacks_changed) {
        dispatch_copy.on_active_hijacks_changed();
    }
    if (dispatch_copy.log_line) {
        std::ostringstream oss;
        oss << "HijackManager: hijacked origGo=0x" << std::hex << orig_go << " event=0x"
            << event_id << " -> shadowGo=0x" << shadow_go << " (\"" << rule.label << "\")";
        dispatch_copy.log_line(oss.str());
    }
    return true;
}

bool HijackManager::OnPostEvent(wwise::AkGameObjectID orig_go, wwise::AkUniqueID event_id,
                                wwise::AkPlayingID orig_playing_id, std::uint64_t now_ms) {
    if (!enabled_.load(std::memory_order_acquire) || orig_go == wwise::AK_INVALID_GAME_OBJECT ||
        wwise::IsEdmpOwnGameObject(orig_go)) {
        return false;
    }

    HijackRule matched_rule{};
    {
        std::shared_lock<std::shared_mutex> lk(mutex_);
        const HijackRule* r = FindMatchingRuleLocked(event_id);
        if (!r) {
            return false;
        }
        matched_rule = *r;
    }
    return BeginHijackInternal(orig_go, event_id, orig_playing_id, matched_rule, now_ms);
}

void HijackManager::OnSetPosition(wwise::AkGameObjectID orig_go, const wwise::AkTransform& tf) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go)) {
        return;
    }
    wwise::AkGameObjectID shadow_go = wwise::AK_INVALID_GAME_OBJECT;
    WwiseApi::FnSetPosition fn_set_pos = nullptr;
    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        EnsureOrigCacheCapacityLocked();
        auto& cache = orig_cache_[orig_go];
        cache.has_single_pos = true;
        cache.single_pos = tf;
        cache.has_multi_pos = false;
        cache.multi_pos_count = 0u;

        const auto it = active_by_orig_.find(orig_go);
        if (it != active_by_orig_.end() && pool_[it->second].state == SlotState::Active) {
            shadow_go = pool_[it->second].shadow_go;
            fn_set_pos = dispatch_.set_position;
        }
    }
    if (shadow_go != wwise::AK_INVALID_GAME_OBJECT && fn_set_pos) {
        (void)fn_set_pos(shadow_go, tf);
    }
}

void HijackManager::OnSetMultiplePositions(wwise::AkGameObjectID orig_go,
                                           const wwise::AkTransform* positions,
                                           wwise::AkUInt16 count,
                                           wwise::MultiPositionType multi_pos_type) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go) ||
        !positions || count == 0u) {
        return;
    }
    wwise::AkGameObjectID shadow_go = wwise::AK_INVALID_GAME_OBJECT;
    WwiseApi::FnSetMultiplePositions fn_set_multi = nullptr;
    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        EnsureOrigCacheCapacityLocked();
        auto& cache = orig_cache_[orig_go];
        const wwise::AkUInt16 capped =
            std::min<wwise::AkUInt16>(count, static_cast<wwise::AkUInt16>(kMaxCachedMultiPositions));
        cache.has_multi_pos = true;
        cache.multi_pos_count = capped;
        cache.multi_pos_type = multi_pos_type;
        for (wwise::AkUInt16 i = 0u; i < capped; ++i) {
            cache.multi_pos[i] = positions[i];
        }
        cache.has_single_pos = false;

        const auto it = active_by_orig_.find(orig_go);
        if (it != active_by_orig_.end() && pool_[it->second].state == SlotState::Active) {
            shadow_go = pool_[it->second].shadow_go;
            fn_set_multi = dispatch_.set_multiple_positions;
        }
    }
    if (shadow_go != wwise::AK_INVALID_GAME_OBJECT && fn_set_multi) {
        (void)fn_set_multi(shadow_go, positions, count, multi_pos_type);
    }
}

void HijackManager::OnSetObstructionOcclusion(wwise::AkGameObjectID orig_go,
                                              wwise::AkGameObjectID listener_id, float obs,
                                              float occ) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go)) {
        return;
    }
    wwise::AkGameObjectID shadow_go = wwise::AK_INVALID_GAME_OBJECT;
    WwiseApi::FnSetObjectObstructionAndOcclusion fn_obs_occ = nullptr;
    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        EnsureOrigCacheCapacityLocked();
        auto& cache = orig_cache_[orig_go];
        cache.listener_obs_occ[listener_id] = {obs, occ};

        const auto it = active_by_orig_.find(orig_go);
        if (it != active_by_orig_.end() && pool_[it->second].state == SlotState::Active) {
            shadow_go = pool_[it->second].shadow_go;
            fn_obs_occ = dispatch_.set_obstruction_occlusion;
        }
    }
    if (shadow_go != wwise::AK_INVALID_GAME_OBJECT && fn_obs_occ) {
        (void)fn_obs_occ(shadow_go, listener_id, obs, occ);
    }
}

void HijackManager::OnSetAuxSendValues(wwise::AkGameObjectID orig_go,
                                       const wwise::AkAuxSendValue* sends,
                                       wwise::AkUInt32 count) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go)) {
        return;
    }
    wwise::AkGameObjectID shadow_go = wwise::AK_INVALID_GAME_OBJECT;
    WwiseApi::FnSetGameObjectAuxSendValues fn_aux = nullptr;
    wwise::AkAuxSendValue local_sends[kMaxCachedAuxSends]{};
    wwise::AkUInt32 capped = 0u;
    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        EnsureOrigCacheCapacityLocked();
        auto& cache = orig_cache_[orig_go];
        if (sends && count > 0u) {
            capped = std::min<wwise::AkUInt32>(count, static_cast<wwise::AkUInt32>(kMaxCachedAuxSends));
            cache.aux_send_count = capped;
            for (wwise::AkUInt32 i = 0u; i < capped; ++i) {
                cache.aux_sends[i] = sends[i];
                local_sends[i] = sends[i];
            }
        } else {
            cache.aux_send_count = 0u;
            capped = 0u;
        }

        const auto it = active_by_orig_.find(orig_go);
        if (it != active_by_orig_.end() && pool_[it->second].state == SlotState::Active) {
            shadow_go = pool_[it->second].shadow_go;
            fn_aux = dispatch_.set_aux_send_values;
        }
    }
    if (shadow_go != wwise::AK_INVALID_GAME_OBJECT && fn_aux) {
        (void)fn_aux(shadow_go, (capped > 0u) ? local_sends : nullptr, capped);
    }
}

bool HijackManager::OnSetOutputBusVolume(wwise::AkGameObjectID orig_go,
                                         wwise::AkGameObjectID listener_id, float vol) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go)) {
        return false;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    EnsureOrigCacheCapacityLocked();
    orig_cache_[orig_go].listener_vols[listener_id] = vol;

    const auto it = active_by_orig_.find(orig_go);
    if (it != active_by_orig_.end() && pool_[it->second].state == SlotState::Active) {
        pool_[it->second].cached_listener_vols[listener_id] = vol;
        return true;
    }
    return false;
}

void HijackManager::OnExecuteActionOnEvent(wwise::AkGameObjectID orig_go,
                                           wwise::AkUniqueID event_id,
                                           wwise::AkActionOnEventType action,
                                           std::uint64_t now_ms) {
    if (action != wwise::AkActionOnEventType_Stop) {
        return;
    }
    if (orig_go != wwise::AK_INVALID_GAME_OBJECT && wwise::IsEdmpOwnGameObject(orig_go)) {
        return;
    }

    std::vector<StopOp> stop_ops;
    std::vector<VolumeOp> restore_ops;
    HijackOrigDispatch dispatch_copy{};
    bool changed = false;

    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        dispatch_copy = dispatch_;
        for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
            auto& slot = pool_[i];
            if (slot.state != SlotState::Active) {
                continue;
            }
            const bool go_matches =
                (orig_go == wwise::AK_INVALID_GAME_OBJECT) || (slot.orig_go == orig_go);
            if (!go_matches || slot.event_id != event_id) {
                continue;
            }
            if (slot.shadow_playing_id != wwise::AK_INVALID_PLAYING_ID) {
                stop_ops.push_back({slot.shadow_playing_id, kHijackFadeOutMs});
            }
            for (const auto& [lid, vol] : slot.cached_listener_vols) {
                restore_ops.push_back({slot.orig_go, lid, vol});
            }
            active_by_orig_.erase(slot.orig_go);
            slot.orig_go = wwise::AK_INVALID_GAME_OBJECT;
            slot.event_id = 0u;
            slot.orig_playing_id = wwise::AK_INVALID_PLAYING_ID;
            slot.cached_listener_vols.clear();
            slot.state = SlotState::FadingOut;
            slot.fade_start_ms = now_ms;
            changed = true;
        }
    }

    if (dispatch_copy.stop_playing_id) {
        for (const auto& op : stop_ops) {
            dispatch_copy.stop_playing_id(op.playing_id, op.fade_ms,
                                          wwise::AkCurveInterpolation_Linear);
        }
    }
    if (dispatch_copy.set_output_bus_volume) {
        for (const auto& op : restore_ops) {
            (void)dispatch_copy.set_output_bus_volume(op.emitter, op.listener, op.volume);
        }
    }
    if (changed && dispatch_copy.on_active_hijacks_changed) {
        dispatch_copy.on_active_hijacks_changed();
    }
}

void HijackManager::OnUnregisterGameObj(wwise::AkGameObjectID orig_go, std::uint64_t now_ms) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go)) {
        return;
    }

    StopOp stop_op{};
    bool had_active = false;
    HijackOrigDispatch dispatch_copy{};

    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        // Always erase cached state so a reused 0x4c0 pool slot never inherits stale data.
        orig_cache_.erase(orig_go);

        const auto it = active_by_orig_.find(orig_go);
        if (it != active_by_orig_.end()) {
            auto& slot = pool_[it->second];
            if (slot.state == SlotState::Active) {
                dispatch_copy = dispatch_;
                stop_op = {slot.shadow_playing_id, kHijackFadeOutMs};
                slot.orig_go = wwise::AK_INVALID_GAME_OBJECT;
                slot.event_id = 0u;
                slot.orig_playing_id = wwise::AK_INVALID_PLAYING_ID;
                slot.cached_listener_vols.clear();
                slot.state = SlotState::FadingOut;
                slot.fade_start_ms = now_ms;
                had_active = true;
            }
            active_by_orig_.erase(it);
        }
    }

    if (had_active) {
        // origGo is already unregistered -> never call set_output_bus_volume on it!
        if (dispatch_copy.stop_playing_id &&
            stop_op.playing_id != wwise::AK_INVALID_PLAYING_ID) {
            dispatch_copy.stop_playing_id(stop_op.playing_id, stop_op.fade_ms,
                                          wwise::AkCurveInterpolation_Linear);
        }
        if (dispatch_copy.on_active_hijacks_changed) {
            dispatch_copy.on_active_hijacks_changed();
        }
    }
}

void HijackManager::OnUnregisterAllGameObj(std::uint64_t now_ms) {
    std::vector<StopOp> stop_ops;
    HijackOrigDispatch dispatch_copy{};
    bool changed = false;

    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        orig_cache_.clear();
        active_by_orig_.clear();
        dispatch_copy = dispatch_;
        for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
            auto& slot = pool_[i];
            if (slot.state == SlotState::Active) {
                if (slot.shadow_playing_id != wwise::AK_INVALID_PLAYING_ID) {
                    stop_ops.push_back({slot.shadow_playing_id, kHijackFadeOutMs});
                }
                slot.orig_go = wwise::AK_INVALID_GAME_OBJECT;
                slot.event_id = 0u;
                slot.orig_playing_id = wwise::AK_INVALID_PLAYING_ID;
                slot.cached_listener_vols.clear();
                slot.state = SlotState::FadingOut;
                slot.fade_start_ms = now_ms;
                changed = true;
            }
        }
    }

    if (dispatch_copy.stop_playing_id) {
        for (const auto& op : stop_ops) {
            dispatch_copy.stop_playing_id(op.playing_id, op.fade_ms,
                                          wwise::AkCurveInterpolation_Linear);
        }
    }
    if (changed && dispatch_copy.on_active_hijacks_changed) {
        dispatch_copy.on_active_hijacks_changed();
    }
}

bool HijackManager::ManualHijack(wwise::AkGameObjectID orig_go, wwise::AkUniqueID event_id,
                                 std::uint64_t now_ms) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go)) {
        return false;
    }

    HijackRule rule{};
    {
        std::shared_lock<std::shared_mutex> lk(mutex_);
        const HijackRule* existing = FindMatchingRuleLocked(event_id);
        if (existing) {
            rule = *existing;
        } else {
            rule.event_id = event_id;
            rule.label = "Manual Hijack";
            rule.enabled = true;
            rule.max_distance_m = kDefaultMaxDistanceM;
            rule.duck_suit_helmet = true;
        }
    }
    return BeginHijackInternal(orig_go, event_id, wwise::AK_INVALID_PLAYING_ID, rule, now_ms);
}

bool HijackManager::ManualRelease(wwise::AkGameObjectID orig_go, std::uint64_t now_ms) {
    if (orig_go == wwise::AK_INVALID_GAME_OBJECT || wwise::IsEdmpOwnGameObject(orig_go)) {
        return false;
    }

    StopOp stop_op{};
    std::vector<VolumeOp> restore_ops;
    HijackOrigDispatch dispatch_copy{};
    bool released = false;

    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        const auto it = active_by_orig_.find(orig_go);
        if (it != active_by_orig_.end()) {
            auto& slot = pool_[it->second];
            if (slot.state == SlotState::Active) {
                dispatch_copy = dispatch_;
                stop_op = {slot.shadow_playing_id, kHijackFadeOutMs};
                for (const auto& [lid, vol] : slot.cached_listener_vols) {
                    restore_ops.push_back({orig_go, lid, vol});
                }
                slot.orig_go = wwise::AK_INVALID_GAME_OBJECT;
                slot.event_id = 0u;
                slot.orig_playing_id = wwise::AK_INVALID_PLAYING_ID;
                slot.cached_listener_vols.clear();
                slot.state = SlotState::FadingOut;
                slot.fade_start_ms = now_ms;
                released = true;
            }
            active_by_orig_.erase(it);
        }
    }

    if (!released) {
        return false;
    }

    if (dispatch_copy.stop_playing_id && stop_op.playing_id != wwise::AK_INVALID_PLAYING_ID) {
        dispatch_copy.stop_playing_id(stop_op.playing_id, stop_op.fade_ms,
                                      wwise::AkCurveInterpolation_Linear);
    }
    if (dispatch_copy.set_output_bus_volume) {
        for (const auto& op : restore_ops) {
            (void)dispatch_copy.set_output_bus_volume(op.emitter, op.listener, op.volume);
        }
    }
    if (dispatch_copy.on_active_hijacks_changed) {
        dispatch_copy.on_active_hijacks_changed();
    }
    return true;
}

void HijackManager::DisableAll(bool immediate, std::uint64_t now_ms) {
    std::vector<StopOp> stop_ops;
    std::vector<VolumeOp> restore_ops;
    std::vector<StoppedNotify> stopped_notifies;
    HijackOrigDispatch dispatch_copy{};
    bool changed = false;

    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        dispatch_copy = dispatch_;
        active_by_orig_.clear();

        for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
            auto& slot = pool_[i];
            if (slot.state == SlotState::Active) {
                if (slot.shadow_playing_id != wwise::AK_INVALID_PLAYING_ID) {
                    stop_ops.push_back(
                        {slot.shadow_playing_id, immediate ? 0 : kHijackFadeOutMs});
                }
                for (const auto& [lid, vol] : slot.cached_listener_vols) {
                    restore_ops.push_back({slot.orig_go, lid, vol});
                }
                slot.orig_go = wwise::AK_INVALID_GAME_OBJECT;
                slot.event_id = 0u;
                slot.orig_playing_id = wwise::AK_INVALID_PLAYING_ID;
                slot.cached_listener_vols.clear();
                if (immediate) {
                    slot.shadow_playing_id = wwise::AK_INVALID_PLAYING_ID;
                    slot.state = SlotState::Free;
                    slot.fade_start_ms = 0u;
                    stopped_notifies.push_back({slot.shadow_go, i, true});
                } else {
                    slot.state = SlotState::FadingOut;
                    slot.fade_start_ms = now_ms;
                }
                changed = true;
            } else if (immediate && slot.state == SlotState::FadingOut) {
                if (slot.shadow_playing_id != wwise::AK_INVALID_PLAYING_ID) {
                    stop_ops.push_back({slot.shadow_playing_id, 0});
                    slot.shadow_playing_id = wwise::AK_INVALID_PLAYING_ID;
                }
                slot.state = SlotState::Free;
                slot.fade_start_ms = 0u;
                stopped_notifies.push_back({slot.shadow_go, i, true});
            }
        }
        if (immediate) {
            orig_cache_.clear();
        }
    }

    if (dispatch_copy.stop_playing_id) {
        for (const auto& op : stop_ops) {
            dispatch_copy.stop_playing_id(op.playing_id, op.fade_ms,
                                          wwise::AkCurveInterpolation_Linear);
        }
    }
    if (dispatch_copy.set_output_bus_volume) {
        for (const auto& op : restore_ops) {
            (void)dispatch_copy.set_output_bus_volume(op.emitter, op.listener, op.volume);
        }
    }
    if (dispatch_copy.on_shadow_stopped) {
        for (const auto& n : stopped_notifies) {
            dispatch_copy.on_shadow_stopped(n.shadow_go, n.slot_index, n.immediate);
        }
    }
    if (changed && dispatch_copy.on_active_hijacks_changed) {
        dispatch_copy.on_active_hijacks_changed();
    }
}

void HijackManager::Tick(std::uint64_t now_ms) {
    std::vector<StoppedNotify> finished;
    HijackOrigDispatch dispatch_copy{};

    {
        std::unique_lock<std::shared_mutex> lk(mutex_);
        for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
            auto& slot = pool_[i];
            if (slot.state == SlotState::FadingOut && now_ms >= slot.fade_start_ms &&
                (now_ms - slot.fade_start_ms) >= static_cast<std::uint64_t>(kHijackFadeOutMs)) {
                slot.shadow_playing_id = wwise::AK_INVALID_PLAYING_ID;
                slot.state = SlotState::Free;
                slot.fade_start_ms = 0u;
                finished.push_back({slot.shadow_go, i, false});
            }
        }
        if (!finished.empty()) {
            dispatch_copy = dispatch_;
        }
    }

    if (dispatch_copy.on_shadow_stopped) {
        for (const auto& n : finished) {
            dispatch_copy.on_shadow_stopped(n.shadow_go, n.slot_index, n.immediate);
        }
    }
}

bool HijackManager::IsHijacked(wwise::AkGameObjectID orig_go) const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    const auto it = active_by_orig_.find(orig_go);
    return it != active_by_orig_.end() && pool_[it->second].state == SlotState::Active;
}

bool HijackManager::TryGetShadowGo(wwise::AkGameObjectID orig_go,
                                   wwise::AkGameObjectID& out_shadow_go) const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    const auto it = active_by_orig_.find(orig_go);
    if (it != active_by_orig_.end() && pool_[it->second].state == SlotState::Active) {
        out_shadow_go = pool_[it->second].shadow_go;
        return true;
    }
    return false;
}

std::size_t HijackManager::ActiveCount() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    return active_by_orig_.size();
}

bool HijackManager::ShouldDuckSuitHelmet() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    for (const auto& [orig_go, idx] : active_by_orig_) {
        (void)orig_go;
        const auto& slot = pool_[idx];
        if (slot.state == SlotState::Active && slot.rule.duck_suit_helmet &&
            (!dispatch_.start_shadow_voice ||
             slot.shadow_playing_id != wwise::AK_INVALID_PLAYING_ID)) {
            return true;
        }
    }
    return false;
}

std::vector<ActiveHijackInfo> HijackManager::SnapshotActive() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    std::vector<ActiveHijackInfo> out;
    out.reserve(active_by_orig_.size());
    for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
        const auto& slot = pool_[i];
        if (slot.state == SlotState::Active) {
            out.push_back({i, slot.orig_go, slot.shadow_go, slot.event_id, slot.rule.label,
                           slot.rule.duck_suit_helmet});
        }
    }
    return out;
}

}  // namespace edmp
