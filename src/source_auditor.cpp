#include "source_auditor.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>

namespace edmp {
namespace {

bool IsFiniteVec(const wwise::AkVector& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

float Distance3D(const wwise::AkVector& a, const wwise::AkVector& b) noexcept {
    const double dx = static_cast<double>(a.X) - static_cast<double>(b.X);
    const double dy = static_cast<double>(a.Y) - static_cast<double>(b.Y);
    const double dz = static_cast<double>(a.Z) - static_cast<double>(b.Z);
    return static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
}

void AppendUniqueListener(std::vector<wwise::AkGameObjectID>& out,
                          wwise::AkGameObjectID id) {
    if (id == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    if (std::find(out.begin(), out.end(), id) == out.end()) {
        out.push_back(id);
    }
}

}  // namespace

// ============================================================================
// SourceRegistry
// ============================================================================

SourceRecord& SourceRegistry::EnsureRecordLocked(wwise::AkGameObjectID game_obj,
                                                 std::uint64_t now_ms) {
    auto it = records_.find(game_obj);
    if (it != records_.end()) {
        return it->second;
    }
    if (records_.size() >= kMaxEntries) {
        auto oldest = records_.begin();
        for (auto cur = records_.begin(); cur != records_.end(); ++cur) {
            const std::uint64_t cur_t =
                std::max({cur->second.first_seen_ms, cur->second.last_event_ms,
                          cur->second.last_pos_ms});
            const std::uint64_t old_t =
                std::max({oldest->second.first_seen_ms, oldest->second.last_event_ms,
                          oldest->second.last_pos_ms});
            if (cur_t < old_t) {
                oldest = cur;
            }
        }
        if (oldest != records_.end()) {
            records_.erase(oldest);
        }
    }
    SourceRecord rec{};
    rec.game_obj = game_obj;
    rec.first_seen_ms = now_ms;
    auto [inserted, ok] = records_.emplace(game_obj, std::move(rec));
    (void)ok;
    return inserted->second;
}

ListenerLinkState* SourceRegistry::FindOrInsertLink(SourceRecord& rec,
                                                    wwise::AkGameObjectID listener_id) noexcept {
    if (listener_id == wwise::AK_INVALID_GAME_OBJECT) {
        return nullptr;
    }
    for (std::uint32_t i = 0u; i < rec.link_count && i < SourceRecord::kMaxListenerLinks; ++i) {
        if (rec.links[i].listener_id == listener_id) {
            return &rec.links[i];
        }
    }
    if (rec.link_count < SourceRecord::kMaxListenerLinks) {
        ListenerLinkState& slot = rec.links[rec.link_count++];
        slot = ListenerLinkState{};
        slot.listener_id = listener_id;
        return &slot;
    }
    return nullptr;
}

void SourceRegistry::OnRegisterGameObj(wwise::AkGameObjectID game_obj, const char* name,
                                       std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    SourceRecord& rec = EnsureRecordLocked(game_obj, now_ms);
    if (name && name[0] != '\0') {
        rec.name.assign(name, std::min<std::size_t>(std::char_traits<char>::length(name), 96u));
    }
}

void SourceRegistry::OnUnregisterGameObj(wwise::AkGameObjectID game_obj) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    records_.erase(game_obj);
}

void SourceRegistry::OnUnregisterAllGameObj() {
    std::unique_lock<std::shared_mutex> lk(mutex_);
    records_.clear();
}

void SourceRegistry::OnPostEvent(wwise::AkGameObjectID game_obj, wwise::AkUniqueID event_id,
                                 std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT ||
        event_id == 0u) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    SourceRecord& rec = EnsureRecordLocked(game_obj, now_ms);
    rec.last_event_id = event_id;
    rec.last_event_ms = now_ms;
    // Maintain up to 4 most recent unique events (MRU at index 0)
    std::uint32_t existing_idx = rec.recent_event_count;
    for (std::uint32_t i = 0u; i < rec.recent_event_count; ++i) {
        if (rec.recent_events[i] == event_id) {
            existing_idx = i;
            break;
        }
    }
    if (existing_idx < rec.recent_event_count) {
        for (std::uint32_t i = existing_idx; i > 0u; --i) {
            rec.recent_events[i] = rec.recent_events[i - 1u];
        }
        rec.recent_events[0] = event_id;
    } else {
        const std::uint32_t limit = std::min<std::uint32_t>(
            rec.recent_event_count, static_cast<std::uint32_t>(SourceRecord::kMaxRecentEvents - 1u));
        for (std::uint32_t i = limit; i > 0u; --i) {
            rec.recent_events[i] = rec.recent_events[i - 1u];
        }
        rec.recent_events[0] = event_id;
        if (rec.recent_event_count < SourceRecord::kMaxRecentEvents) {
            ++rec.recent_event_count;
        }
    }
}

void SourceRegistry::OnSetDefaultListeners(const wwise::AkGameObjectID* listener_ids,
                                           wwise::AkUInt32 count) {
    std::unique_lock<std::shared_mutex> lk(mutex_);
    default_listener_count_ = 0u;
    if (!listener_ids || count == 0u) {
        return;
    }
    for (wwise::AkUInt32 i = 0u;
         i < count && default_listener_count_ < kMaxDefaultListeners; ++i) {
        if (listener_ids[i] != wwise::AK_INVALID_GAME_OBJECT) {
            default_listeners_[default_listener_count_++] = listener_ids[i];
        }
    }
    if (default_listener_count_ > 0u) {
        active_listener_id_ = default_listeners_[0];
    }
}

void SourceRegistry::OnAddDefaultListener(wwise::AkGameObjectID listener_id) {
    if (listener_id == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    for (std::uint32_t i = 0u; i < default_listener_count_; ++i) {
        if (default_listeners_[i] == listener_id) {
            return;
        }
    }
    if (default_listener_count_ < kMaxDefaultListeners) {
        default_listeners_[default_listener_count_++] = listener_id;
    }
    if (active_listener_id_ == wwise::AK_INVALID_GAME_OBJECT) {
        active_listener_id_ = listener_id;
    }
}

void SourceRegistry::OnSetListeners(wwise::AkGameObjectID emitter_id,
                                    const wwise::AkGameObjectID* listener_ids,
                                    wwise::AkUInt32 count) {
    if (IsEdmpOwnGameObject(emitter_id) || emitter_id == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    SourceRecord& rec = EnsureRecordLocked(emitter_id, 0u);
    ListenerLinkState prev_links[SourceRecord::kMaxListenerLinks]{};
    const std::uint32_t prev_count = rec.link_count;
    for (std::uint32_t i = 0u; i < prev_count; ++i) {
        prev_links[i] = rec.links[i];
    }

    rec.link_count = 0u;
    if (!listener_ids || count == 0u) {
        return;
    }
    for (wwise::AkUInt32 i = 0u; i < count && rec.link_count < SourceRecord::kMaxListenerLinks;
         ++i) {
        const wwise::AkGameObjectID lid = listener_ids[i];
        if (lid == wwise::AK_INVALID_GAME_OBJECT) {
            continue;
        }
        ListenerLinkState next{};
        next.listener_id = lid;
        // Preserve cached volume/obs/occ if this listener was already linked.
        for (std::uint32_t j = 0u; j < prev_count; ++j) {
            if (prev_links[j].listener_id == lid) {
                next = prev_links[j];
                break;
            }
        }
        rec.links[rec.link_count++] = next;
    }
}

void SourceRegistry::OnAddListener(wwise::AkGameObjectID emitter_id,
                                   wwise::AkGameObjectID listener_id) {
    if (IsEdmpOwnGameObject(emitter_id) || emitter_id == wwise::AK_INVALID_GAME_OBJECT ||
        listener_id == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    SourceRecord& rec = EnsureRecordLocked(emitter_id, 0u);
    (void)FindOrInsertLink(rec, listener_id);
}

void SourceRegistry::OnListenerTransform(wwise::AkGameObjectID listener_id,
                                         const wwise::AkTransform& tf,
                                         std::uint64_t /*now_ms*/) {
    if (listener_id == wwise::AK_INVALID_GAME_OBJECT || !IsFiniteVec(tf.position) ||
        !IsFiniteVec(tf.orientationFront) || !IsFiniteVec(tf.orientationTop)) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    active_listener_id_ = listener_id;
    listener_tf_ = tf;
    listener_tf_valid_ = true;
}

void SourceRegistry::OnSetPosition(wwise::AkGameObjectID game_obj, const wwise::AkTransform& tf,
                                   std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT ||
        !IsFiniteVec(tf.position)) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    SourceRecord& rec = EnsureRecordLocked(game_obj, now_ms);
    rec.has_position = true;
    rec.transform = tf;
    rec.is_multi_pos = false;
    rec.saved_multi_pos_count = 0u;
    rec.last_pos_ms = now_ms;
}

void SourceRegistry::OnSetMultiplePositions(wwise::AkGameObjectID game_obj,
                                            const wwise::AkTransform* positions,
                                            wwise::AkUInt16 count,
                                            wwise::MultiPositionType multi_pos_type,
                                            std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT || !positions ||
        count == 0u) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    SourceRecord& rec = EnsureRecordLocked(game_obj, now_ms);
    const std::uint16_t save_count =
        std::min<std::uint16_t>(count, static_cast<std::uint16_t>(SourceRecord::kMaxMultiPositions));
    rec.is_multi_pos = true;
    rec.saved_multi_pos_count = save_count;
    rec.multi_pos_type = multi_pos_type;
    for (std::uint16_t i = 0u; i < save_count; ++i) {
        rec.saved_multi_pos[i] = positions[i];
    }

    // Store nearest position to listener (or positions[0]) as primary transform for distance sorting.
    wwise::AkTransform best = positions[0];
    if (listener_tf_valid_) {
        float best_dist = std::numeric_limits<float>::infinity();
        for (std::uint16_t i = 0u; i < save_count; ++i) {
            if (!IsFiniteVec(positions[i].position)) {
                continue;
            }
            const float d = Distance3D(positions[i].position, listener_tf_.position);
            if (d < best_dist) {
                best_dist = d;
                best = positions[i];
            }
        }
    }
    rec.has_position = IsFiniteVec(best.position);
    rec.transform = best;
    rec.last_pos_ms = now_ms;
}

void SourceRegistry::OnSetOutputBusVolume(wwise::AkGameObjectID emitter_id,
                                          wwise::AkGameObjectID listener_id, float vol,
                                          std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(emitter_id) || emitter_id == wwise::AK_INVALID_GAME_OBJECT ||
        listener_id == wwise::AK_INVALID_GAME_OBJECT || !std::isfinite(vol)) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    SourceRecord& rec = EnsureRecordLocked(emitter_id, now_ms);
    if (ListenerLinkState* link = FindOrInsertLink(rec, listener_id)) {
        link->cached_game_vol = std::clamp(vol, 0.0f, 16.0f);
        link->has_vol = true;
    }
}

void SourceRegistry::OnSetObstructionOcclusion(wwise::AkGameObjectID emitter_id,
                                               wwise::AkGameObjectID listener_id, float obs,
                                               float occ, std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(emitter_id) || emitter_id == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    const float c_obs = std::isfinite(obs) ? std::clamp(obs, 0.0f, 1.0f) : 0.0f;
    const float c_occ = std::isfinite(occ) ? std::clamp(occ, 0.0f, 1.0f) : 0.0f;
    std::unique_lock<std::shared_mutex> lk(mutex_);
    SourceRecord& rec = EnsureRecordLocked(emitter_id, now_ms);
    rec.last_obstruction = c_obs;
    rec.last_occlusion = c_occ;
    if (ListenerLinkState* link = FindOrInsertLink(rec, listener_id)) {
        link->cached_obs = c_obs;
        link->cached_occ = c_occ;
        link->has_obs_occ = true;
    }
}

void SourceRegistry::OnSetAuxSendValues(wwise::AkGameObjectID game_obj,
                                        const wwise::AkAuxSendValue* sends, wwise::AkUInt32 count,
                                        std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    SourceRecord& rec = EnsureRecordLocked(game_obj, now_ms);
    rec.aux_send_count = 0u;
    if (!sends || count == 0u) {
        return;
    }
    for (wwise::AkUInt32 i = 0u; i < count && rec.aux_send_count < SourceRecord::kMaxAuxSends;
         ++i) {
        if (sends[i].auxBusID != 0u && std::isfinite(sends[i].fControlValue) &&
            sends[i].fControlValue > 0.001f) {
            rec.aux_sends[rec.aux_send_count++] =
                CapturedAuxSend{sends[i].auxBusID, std::clamp(sends[i].fControlValue, 0.0f, 1.0f)};
        }
    }
}

bool SourceRegistry::TryGetRecord(wwise::AkGameObjectID game_obj, SourceRecord& out) const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    const auto it = records_.find(game_obj);
    if (it == records_.end()) {
        return false;
    }
    out = it->second;
    return true;
}

std::vector<SourceRecord> SourceRegistry::SnapshotAll() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    std::vector<SourceRecord> out;
    out.reserve(records_.size());
    for (const auto& kv : records_) {
        out.push_back(kv.second);
    }
    return out;
}

std::vector<wwise::AkGameObjectID> SourceRegistry::GetDefaultListeners() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    std::vector<wwise::AkGameObjectID> out;
    out.reserve(default_listener_count_);
    for (std::uint32_t i = 0u; i < default_listener_count_; ++i) {
        out.push_back(default_listeners_[i]);
    }
    return out;
}

bool SourceRegistry::GetListenerTransform(wwise::AkGameObjectID& out_listener_id,
                                          wwise::AkTransform& out_tf) const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    out_listener_id = active_listener_id_;
    out_tf = listener_tf_;
    return listener_tf_valid_;
}

std::size_t SourceRegistry::Size() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    return records_.size();
}

std::vector<wwise::AkGameObjectID> SourceRegistry::CollectEffectiveListeners(
    const SourceRecord& rec, const std::vector<wwise::AkGameObjectID>& default_listeners,
    wwise::AkGameObjectID active_listener_id) {
    std::vector<wwise::AkGameObjectID> out;
    out.reserve(SourceRecord::kMaxListenerLinks + default_listeners.size() + 1u);
    for (std::uint32_t i = 0u; i < rec.link_count && i < SourceRecord::kMaxListenerLinks; ++i) {
        AppendUniqueListener(out, rec.links[i].listener_id);
    }
    for (wwise::AkGameObjectID lid : default_listeners) {
        AppendUniqueListener(out, lid);
    }
    if (out.empty()) {
        AppendUniqueListener(out, active_listener_id);
    }
    return out;
}

float SourceRegistry::CachedGameVolumeFor(const SourceRecord& rec,
                                          wwise::AkGameObjectID listener_id) noexcept {
    for (std::uint32_t i = 0u; i < rec.link_count && i < SourceRecord::kMaxListenerLinks; ++i) {
        if (rec.links[i].listener_id == listener_id && rec.links[i].has_vol) {
            return rec.links[i].cached_game_vol;
        }
    }
    return 1.0f;
}

// ============================================================================
// SourceAuditor
// ============================================================================

void SourceAuditor::SetOps(const AuditorWwiseOps& ops) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    ops_ = ops;
}

wwise::AkTransform SourceAuditor::ComputeBringTransform(
    const wwise::AkTransform& listener) noexcept {
    wwise::AkTransform out = listener;
    float fx = listener.orientationFront.X;
    float fy = listener.orientationFront.Y;
    float fz = listener.orientationFront.Z;
    const float len = std::sqrt(fx * fx + fy * fy + fz * fz);
    if (std::isfinite(len) && len > 1e-5f) {
        fx /= len;
        fy /= len;
        fz /= len;
    } else {
        fx = 0.0f;
        fy = 0.0f;
        fz = 1.0f;
    }
    out.position.X = listener.position.X + fx * kBringDistanceMeters;
    out.position.Y = listener.position.Y + fy * kBringDistanceMeters;
    out.position.Z = listener.position.Z + fz * kBringDistanceMeters;
    return out;
}

void SourceAuditor::ExecuteVolumeOps(const AuditorWwiseOps& ops,
                                     const std::vector<VolumeOp>& vol_ops) const {
    if (!ops.set_output_bus_volume) {
        return;
    }
    for (const auto& op : vol_ops) {
        if (!IsEdmpOwnGameObject(op.emitter) && op.emitter != wwise::AK_INVALID_GAME_OBJECT &&
            op.listener != wwise::AK_INVALID_GAME_OBJECT) {
            ops.set_output_bus_volume(op.emitter, op.listener, op.volume);
        }
    }
}

void SourceAuditor::ExecuteRestorePosOp(const AuditorWwiseOps& ops,
                                        const RestorePosOp& pos_op) const {
    if (!pos_op.valid || IsEdmpOwnGameObject(pos_op.game_obj) ||
        pos_op.game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    if (pos_op.is_multi_pos && pos_op.multi_pos_count > 0u) {
        if (ops.set_multiple_positions) {
            ops.set_multiple_positions(pos_op.game_obj, pos_op.multi_pos, pos_op.multi_pos_count,
                                       pos_op.multi_pos_type);
        } else if (ops.set_position) {
            ops.set_position(pos_op.game_obj, pos_op.multi_pos[0]);
        }
    } else if (ops.set_position) {
        ops.set_position(pos_op.game_obj, pos_op.single_pos);
    }
}

void SourceAuditor::ExecuteStopPingOp(const AuditorWwiseOps& ops,
                                      const StopPingOp& ping_op) const {
    if (!ping_op.valid) {
        return;
    }
    if (ping_op.playing_id != wwise::AK_INVALID_PLAYING_ID && ops.stop_playing_id) {
        ops.stop_playing_id(ping_op.playing_id, 0, wwise::AkCurveInterpolation_Linear);
    } else if (ping_op.event_id != 0u && ops.execute_action_on_event_by_id) {
        ops.execute_action_on_event_by_id(ping_op.event_id, wwise::AkActionOnEventType_Stop,
                                          ping_op.game_obj, 0, wwise::AkCurveInterpolation_Linear,
                                          ping_op.playing_id);
    }
}

float SourceAuditor::InterceptOutputBusVolume(wwise::AkGameObjectID emitter_id,
                                              wwise::AkGameObjectID listener_id, float game_vol,
                                              std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(emitter_id) || emitter_id == wwise::AK_INVALID_GAME_OBJECT) {
        return game_vol;
    }
    registry_.OnSetOutputBusVolume(emitter_id, listener_id, game_vol, now_ms);

    std::lock_guard<std::mutex> lk(state_mutex_);
    if (solo_active_ && emitter_id != solo_target_) {
        return 0.0f;
    }
    if (muted_targets_.find(emitter_id) != muted_targets_.end()) {
        return 0.0f;
    }
    return game_vol;
}

bool SourceAuditor::InterceptSetPosition(wwise::AkGameObjectID game_obj,
                                         const wwise::AkTransform& game_tf, std::uint64_t now_ms,
                                         wwise::AkTransform& out_effective_tf) {
    out_effective_tf = game_tf;
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return false;
    }
    registry_.OnSetPosition(game_obj, game_tf, now_ms);

    wwise::AkGameObjectID lid = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkTransform listener_tf{};
    const bool has_listener = registry_.GetListenerTransform(lid, listener_tf);

    std::lock_guard<std::mutex> lk(state_mutex_);
    if (!bring_active_ || bring_target_ != game_obj) {
        return false;
    }
    // Keep saved rollback position fresh with the game's latest real transform.
    saved_bring_pos_.valid = true;
    saved_bring_pos_.game_obj = game_obj;
    saved_bring_pos_.is_multi_pos = false;
    saved_bring_pos_.single_pos = game_tf;
    saved_bring_pos_.multi_pos_count = 0u;
    if (has_listener) {
        out_effective_tf = ComputeBringTransform(listener_tf);
        return true;
    }
    return false;
}

bool SourceAuditor::InterceptSetMultiplePositions(wwise::AkGameObjectID game_obj,
                                                  const wwise::AkTransform* positions,
                                                  wwise::AkUInt16 count,
                                                  wwise::MultiPositionType multi_pos_type,
                                                  std::uint64_t now_ms,
                                                  wwise::AkTransform& out_brought_tf) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT || !positions ||
        count == 0u) {
        return false;
    }
    registry_.OnSetMultiplePositions(game_obj, positions, count, multi_pos_type, now_ms);

    wwise::AkGameObjectID lid = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkTransform listener_tf{};
    const bool has_listener = registry_.GetListenerTransform(lid, listener_tf);

    std::lock_guard<std::mutex> lk(state_mutex_);
    if (!bring_active_ || bring_target_ != game_obj) {
        return false;
    }
    const std::uint16_t save_count = std::min<std::uint16_t>(
        count, static_cast<std::uint16_t>(SourceRecord::kMaxMultiPositions));
    saved_bring_pos_.valid = true;
    saved_bring_pos_.game_obj = game_obj;
    saved_bring_pos_.is_multi_pos = true;
    saved_bring_pos_.multi_pos_count = save_count;
    saved_bring_pos_.multi_pos_type = multi_pos_type;
    for (std::uint16_t i = 0u; i < save_count; ++i) {
        saved_bring_pos_.multi_pos[i] = positions[i];
    }
    if (has_listener) {
        out_brought_tf = ComputeBringTransform(listener_tf);
        return true;
    }
    return false;
}

void SourceAuditor::OnUnregisterGameObj(wwise::AkGameObjectID game_obj) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    registry_.OnUnregisterGameObj(game_obj);

    AuditorWwiseOps ops_copy{};
    std::vector<VolumeOp> vol_ops;
    bool need_restore_others = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        ops_copy = ops_;
        muted_targets_.erase(game_obj);
        if (bring_active_ && bring_target_ == game_obj) {
            bring_active_ = false;
            bring_target_ = wwise::AK_INVALID_GAME_OBJECT;
            saved_bring_pos_ = RestorePosOp{};
        }
        if (ping_active_ && ping_target_go_ == game_obj) {
            ping_active_ = false;
            ping_playing_id_ = wwise::AK_INVALID_PLAYING_ID;
            ping_event_id_ = 0u;
            ping_target_go_ = wwise::AK_INVALID_GAME_OBJECT;
            ping_deadline_ms_ = 0u;
        }
        if (solo_active_ && solo_target_ == game_obj) {
            solo_active_ = false;
            solo_active_atomic_.store(false, std::memory_order_release);
            solo_target_ = wwise::AK_INVALID_GAME_OBJECT;
            need_restore_others = true;
        }
    }

    if (need_restore_others) {
        const auto records = registry_.SnapshotAll();
        const auto def_listeners = registry_.GetDefaultListeners();
        wwise::AkGameObjectID active_lid = wwise::AK_INVALID_GAME_OBJECT;
        wwise::AkTransform dummy_tf{};
        (void)registry_.GetListenerTransform(active_lid, dummy_tf);

        std::unordered_set<wwise::AkGameObjectID> muted_copy;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            muted_copy = muted_targets_;
        }
        for (const auto& rec : records) {
            const auto listeners =
                SourceRegistry::CollectEffectiveListeners(rec, def_listeners, active_lid);
            const bool is_muted = muted_copy.find(rec.game_obj) != muted_copy.end();
            for (wwise::AkGameObjectID lid : listeners) {
                const float target_vol =
                    is_muted ? 0.0f : SourceRegistry::CachedGameVolumeFor(rec, lid);
                vol_ops.push_back(VolumeOp{rec.game_obj, lid, target_vol});
            }
        }
        ExecuteVolumeOps(ops_copy, vol_ops);
    }
}

void SourceAuditor::OnUnregisterAllGameObj() {
    registry_.OnUnregisterAllGameObj();
    std::lock_guard<std::mutex> lk(state_mutex_);
    solo_active_ = false;
    solo_active_atomic_.store(false, std::memory_order_release);
    solo_target_ = wwise::AK_INVALID_GAME_OBJECT;
    muted_targets_.clear();
    bring_active_ = false;
    bring_target_ = wwise::AK_INVALID_GAME_OBJECT;
    saved_bring_pos_ = RestorePosOp{};
    ping_active_ = false;
    ping_playing_id_ = wwise::AK_INVALID_PLAYING_ID;
    ping_event_id_ = 0u;
    ping_target_go_ = wwise::AK_INVALID_GAME_OBJECT;
    ping_deadline_ms_ = 0u;
}


void SourceAuditor::EnforceSoloOnEmitter(wwise::AkGameObjectID game_obj) {
    if (!solo_active_atomic_.load(std::memory_order_acquire) || IsEdmpOwnGameObject(game_obj) ||
        game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    wwise::AkGameObjectID active_lid = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkTransform dummy_tf{};
    (void)registry_.GetListenerTransform(active_lid, dummy_tf);
    if (active_lid != wwise::AK_INVALID_GAME_OBJECT && game_obj == active_lid) {
        return;
    }

    AuditorWwiseOps ops_copy{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (!solo_active_ || solo_target_ == game_obj) {
            return;
        }
        ops_copy = ops_;
    }

    SourceRecord rec{};
    if (!registry_.TryGetRecord(game_obj, rec)) {
        rec.game_obj = game_obj;
    }
    const auto def_listeners = registry_.GetDefaultListeners();
    const auto listeners = SourceRegistry::CollectEffectiveListeners(rec, def_listeners, active_lid);
    std::vector<VolumeOp> vol_ops;
    vol_ops.reserve(listeners.size());
    for (wwise::AkGameObjectID lid : listeners) {
        vol_ops.push_back(VolumeOp{game_obj, lid, 0.0f});
    }
    ExecuteVolumeOps(ops_copy, vol_ops);
}

bool SourceAuditor::ToggleSolo(wwise::AkGameObjectID target_go, std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(target_go) || target_go == wwise::AK_INVALID_GAME_OBJECT) {
        return false;
    }

    const auto records = registry_.SnapshotAll();
    const auto def_listeners = registry_.GetDefaultListeners();
    wwise::AkGameObjectID active_lid = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkTransform dummy_tf{};
    (void)registry_.GetListenerTransform(active_lid, dummy_tf);
    if (active_lid != wwise::AK_INVALID_GAME_OBJECT && target_go == active_lid) {
        return false;
    }

    AuditorWwiseOps ops_copy{};
    bool enabling = false;
    std::unordered_set<wwise::AkGameObjectID> muted_copy;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        ops_copy = ops_;
        last_interaction_ms_ = now_ms;
        if (solo_active_ && solo_target_ == target_go) {
            solo_active_ = false;
            solo_active_atomic_.store(false, std::memory_order_release);
            solo_target_ = wwise::AK_INVALID_GAME_OBJECT;
            enabling = false;
        } else {
            solo_active_ = true;
            solo_active_atomic_.store(true, std::memory_order_release);
            solo_target_ = target_go;
            muted_targets_.erase(target_go);
            enabling = true;
        }
        muted_copy = muted_targets_;
    }

    std::vector<VolumeOp> vol_ops;
    vol_ops.reserve(records.size() * 2u);
    for (const auto& rec : records) {
        if (IsEdmpOwnGameObject(rec.game_obj) ||
            (active_lid != wwise::AK_INVALID_GAME_OBJECT && rec.game_obj == active_lid)) {
            continue;
        }
        const auto listeners =
            SourceRegistry::CollectEffectiveListeners(rec, def_listeners, active_lid);
        for (wwise::AkGameObjectID lid : listeners) {
            float target_vol = 0.0f;
            if (enabling) {
                target_vol = (rec.game_obj == target_go)
                                 ? SourceRegistry::CachedGameVolumeFor(rec, lid)
                                 : 0.0f;
            } else {
                const bool is_muted = muted_copy.find(rec.game_obj) != muted_copy.end();
                target_vol = is_muted ? 0.0f : SourceRegistry::CachedGameVolumeFor(rec, lid);
            }
            vol_ops.push_back(VolumeOp{rec.game_obj, lid, target_vol});
        }
    }
    ExecuteVolumeOps(ops_copy, vol_ops);
    return enabling;
}

bool SourceAuditor::ToggleMute(wwise::AkGameObjectID target_go, std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(target_go) || target_go == wwise::AK_INVALID_GAME_OBJECT) {
        return false;
    }

    SourceRecord rec{};
    const bool found = registry_.TryGetRecord(target_go, rec);
    if (!found) {
        rec.game_obj = target_go;
    }
    const auto def_listeners = registry_.GetDefaultListeners();
    wwise::AkGameObjectID active_lid = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkTransform dummy_tf{};
    (void)registry_.GetListenerTransform(active_lid, dummy_tf);
    if (active_lid != wwise::AK_INVALID_GAME_OBJECT && target_go == active_lid) {
        return false;
    }
    const auto listeners = SourceRegistry::CollectEffectiveListeners(rec, def_listeners, active_lid);

    AuditorWwiseOps ops_copy{};
    bool now_muted = false;
    bool suppressed_by_solo = false;
    bool cleared_solo = false;
    std::unordered_set<wwise::AkGameObjectID> muted_copy;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        ops_copy = ops_;
        last_interaction_ms_ = now_ms;
        if (muted_targets_.find(target_go) != muted_targets_.end()) {
            muted_targets_.erase(target_go);
            now_muted = false;
        } else {
            muted_targets_.insert(target_go);
            now_muted = true;
            if (solo_active_ && solo_target_ == target_go) {
                solo_active_ = false;
                solo_active_atomic_.store(false, std::memory_order_release);
                solo_target_ = wwise::AK_INVALID_GAME_OBJECT;
                cleared_solo = true;
            }
        }
        suppressed_by_solo = solo_active_ && (solo_target_ != target_go);
        if (cleared_solo) {
            muted_copy = muted_targets_;
        }
    }

    std::vector<VolumeOp> vol_ops;
    if (cleared_solo) {
        const auto all_records = registry_.SnapshotAll();
        vol_ops.reserve(all_records.size() * 2u);
        for (const auto& r : all_records) {
            if (IsEdmpOwnGameObject(r.game_obj) ||
                (active_lid != wwise::AK_INVALID_GAME_OBJECT && r.game_obj == active_lid)) {
                continue;
            }
            const auto eff_l = SourceRegistry::CollectEffectiveListeners(r, def_listeners, active_lid);
            const bool is_m = muted_copy.find(r.game_obj) != muted_copy.end();
            for (wwise::AkGameObjectID lid : eff_l) {
                vol_ops.push_back(VolumeOp{
                    r.game_obj, lid, is_m ? 0.0f : SourceRegistry::CachedGameVolumeFor(r, lid)});
            }
        }
    } else {
        vol_ops.reserve(listeners.size());
        for (wwise::AkGameObjectID lid : listeners) {
            const float target_vol = (now_muted || suppressed_by_solo)
                                         ? 0.0f
                                         : SourceRegistry::CachedGameVolumeFor(rec, lid);
            vol_ops.push_back(VolumeOp{target_go, lid, target_vol});
        }
    }
    ExecuteVolumeOps(ops_copy, vol_ops);
    return now_muted;
}

bool SourceAuditor::BringToListener(wwise::AkGameObjectID target_go, std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(target_go) || target_go == wwise::AK_INVALID_GAME_OBJECT) {
        return false;
    }

    wwise::AkGameObjectID lid = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkTransform listener_tf{};
    const bool has_listener = registry_.GetListenerTransform(lid, listener_tf);
    if (lid != wwise::AK_INVALID_GAME_OBJECT && target_go == lid) {
        return false;
    }

    SourceRecord rec{};
    const bool has_rec = registry_.TryGetRecord(target_go, rec);

    AuditorWwiseOps ops_copy{};
    RestorePosOp prev_restore{};
    bool toggling_off = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        ops_copy = ops_;
        last_interaction_ms_ = now_ms;

        if (bring_active_ && bring_target_ == target_go) {
            prev_restore = saved_bring_pos_;
            bring_active_ = false;
            bring_target_ = wwise::AK_INVALID_GAME_OBJECT;
            saved_bring_pos_ = RestorePosOp{};
            toggling_off = true;
        } else {
            if (!has_listener) {
                return false;
            }
            if (bring_active_) {
                prev_restore = saved_bring_pos_;
            }
            bring_active_ = true;
            bring_target_ = target_go;
            saved_bring_pos_ = RestorePosOp{};
            if (has_rec && (rec.has_position || rec.is_multi_pos)) {
                saved_bring_pos_.valid = true;
                saved_bring_pos_.game_obj = target_go;
                saved_bring_pos_.is_multi_pos = rec.is_multi_pos;
                saved_bring_pos_.single_pos = rec.transform;
                saved_bring_pos_.multi_pos_count = rec.saved_multi_pos_count;
                saved_bring_pos_.multi_pos_type = rec.multi_pos_type;
                for (std::uint16_t i = 0u; i < rec.saved_multi_pos_count; ++i) {
                    saved_bring_pos_.multi_pos[i] = rec.saved_multi_pos[i];
                }
            }
        }
    }

    ExecuteRestorePosOp(ops_copy, prev_restore);
    if (toggling_off) {
        return false;
    }

    if (ops_copy.set_position) {
        const wwise::AkTransform brought = ComputeBringTransform(listener_tf);
        ops_copy.set_position(target_go, brought);
    }
    return true;
}

bool SourceAuditor::Ping(wwise::AkGameObjectID target_go, wwise::AkUniqueID event_id,
                         std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(target_go) || target_go == wwise::AK_INVALID_GAME_OBJECT ||
        event_id == 0u) {
        return false;
    }

    AuditorWwiseOps ops_copy{};
    StopPingOp prev_ping{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        ops_copy = ops_;
        last_interaction_ms_ = now_ms;
        if (ping_active_) {
            prev_ping.valid = true;
            prev_ping.playing_id = ping_playing_id_;
            prev_ping.event_id = ping_event_id_;
            prev_ping.game_obj = ping_target_go_;
            ping_active_ = false;
            ping_playing_id_ = wwise::AK_INVALID_PLAYING_ID;
            ping_event_id_ = 0u;
            ping_target_go_ = wwise::AK_INVALID_GAME_OBJECT;
            ping_deadline_ms_ = 0u;
        }
    }

    ExecuteStopPingOp(ops_copy, prev_ping);
    if (!ops_copy.post_event_by_id) {
        return false;
    }

    const wwise::AkPlayingID pid = ops_copy.post_event_by_id(
        event_id, target_go, 0u, nullptr, nullptr, 0u, nullptr, wwise::AK_INVALID_PLAYING_ID);
    if (pid == wwise::AK_INVALID_PLAYING_ID) {
        return false;
    }

    std::lock_guard<std::mutex> lk(state_mutex_);
    ping_active_ = true;
    ping_playing_id_ = pid;
    ping_event_id_ = event_id;
    ping_target_go_ = target_go;
    ping_deadline_ms_ = now_ms + kPingDurationMs;
    return true;
}

void SourceAuditor::ResetAll() {
    const auto records = registry_.SnapshotAll();
    const auto def_listeners = registry_.GetDefaultListeners();
    wwise::AkGameObjectID active_lid = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkTransform dummy_tf{};
    (void)registry_.GetListenerTransform(active_lid, dummy_tf);

    AuditorWwiseOps ops_copy{};
    bool need_volume_restore = false;
    RestorePosOp restore_pos{};
    StopPingOp stop_ping{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        ops_copy = ops_;
        need_volume_restore = solo_active_ || !muted_targets_.empty();
        solo_active_ = false;
        solo_active_atomic_.store(false, std::memory_order_release);
        solo_target_ = wwise::AK_INVALID_GAME_OBJECT;
        muted_targets_.clear();

        if (bring_active_) {
            restore_pos = saved_bring_pos_;
            bring_active_ = false;
            bring_target_ = wwise::AK_INVALID_GAME_OBJECT;
            saved_bring_pos_ = RestorePosOp{};
        }

        if (ping_active_) {
            stop_ping.valid = true;
            stop_ping.playing_id = ping_playing_id_;
            stop_ping.event_id = ping_event_id_;
            stop_ping.game_obj = ping_target_go_;
            ping_active_ = false;
            ping_playing_id_ = wwise::AK_INVALID_PLAYING_ID;
            ping_event_id_ = 0u;
            ping_target_go_ = wwise::AK_INVALID_GAME_OBJECT;
            ping_deadline_ms_ = 0u;
        }
    }

    if (need_volume_restore) {
        std::vector<VolumeOp> vol_ops;
        vol_ops.reserve(records.size() * 2u);
        for (const auto& rec : records) {
            if (IsEdmpOwnGameObject(rec.game_obj)) {
                continue;
            }
            const auto listeners =
                SourceRegistry::CollectEffectiveListeners(rec, def_listeners, active_lid);
            for (wwise::AkGameObjectID lid : listeners) {
                vol_ops.push_back(
                    VolumeOp{rec.game_obj, lid, SourceRegistry::CachedGameVolumeFor(rec, lid)});
            }
        }
        ExecuteVolumeOps(ops_copy, vol_ops);
    }

    ExecuteRestorePosOp(ops_copy, restore_pos);
    ExecuteStopPingOp(ops_copy, stop_ping);
}

void SourceAuditor::TickWatchdog(std::uint64_t now_ms, bool overlay_visible) {
    AuditorWwiseOps ops_copy{};
    StopPingOp expired_ping{};
    bool trigger_reset = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        ops_copy = ops_;
        if (ping_active_ && now_ms >= ping_deadline_ms_) {
            expired_ping.valid = true;
            expired_ping.playing_id = ping_playing_id_;
            expired_ping.event_id = ping_event_id_;
            expired_ping.game_obj = ping_target_go_;
            ping_active_ = false;
            ping_playing_id_ = wwise::AK_INVALID_PLAYING_ID;
            ping_event_id_ = 0u;
            ping_target_go_ = wwise::AK_INVALID_GAME_OBJECT;
            ping_deadline_ms_ = 0u;
        }
        const bool any_override = solo_active_ || !muted_targets_.empty() || bring_active_;
        if (any_override) {
            if (!overlay_visible) {
                trigger_reset = true;
            } else if (now_ms >= last_interaction_ms_ &&
                       (now_ms - last_interaction_ms_) >= kWatchdogTimeoutMs) {
                trigger_reset = true;
            }
        }
    }

    ExecuteStopPingOp(ops_copy, expired_ping);
    if (trigger_reset) {
        ResetAll();
    }
}

void SourceAuditor::TouchInteraction(std::uint64_t now_ms) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    last_interaction_ms_ = now_ms;
}

bool SourceAuditor::HasActiveOverrides() const noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return solo_active_ || !muted_targets_.empty() || bring_active_ || ping_active_;
}

std::size_t SourceAuditor::DumpSpatialSnapshotToLog(const char* tag, const char* player_ctx_str,
                                                    std::uint64_t now_ms) const {
    AuditorWwiseOps ops_copy{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        ops_copy = ops_;
    }
    auto emit = [&](const std::string& line) {
        if (ops_copy.log_line) {
            ops_copy.log_line(line);
        } else {
            WwiseRecon::LogLine(line);
        }
    };

    const auto snap = BuildUiSnapshot(now_ms, AuditorFilterMode::All, 15u);
    const auto env_aux = WwiseRecon::CapturedEnvAuxState();

    std::ostringstream hdr;
    hdr << "SPATIAL_SNAPSHOT tag=\"" << (tag ? tag : "manual") << "\" now_ms=" << now_ms
        << " ctx=" << (player_ctx_str ? player_ctx_str : "Unknown")
        << " registered=" << snap.total_registered << " listener=0x" << std::hex
        << snap.listener_id << std::dec << std::fixed << std::setprecision(3);
    if (snap.listener_valid) {
        hdr << " pos=(" << snap.listener_transform.position.X << ","
            << snap.listener_transform.position.Y << "," << snap.listener_transform.position.Z
            << ") front=(" << snap.listener_transform.orientationFront.X << ","
            << snap.listener_transform.orientationFront.Y << ","
            << snap.listener_transform.orientationFront.Z << ") top=("
            << snap.listener_transform.orientationTop.X << ","
            << snap.listener_transform.orientationTop.Y << ","
            << snap.listener_transform.orientationTop.Z << ")";
    } else {
        hdr << " pos=(invalid)";
    }
    hdr << " activeAux=[";
    for (std::uint32_t i = 0u; i < env_aux.count && i < 4u; ++i) {
        if (i > 0u) {
            hdr << ",";
        }
        hdr << "0x" << std::hex << env_aux.sends[i].aux_bus_id << "@" << std::dec
            << std::setprecision(2) << env_aux.sends[i].gain;
    }
    hdr << "]";
    emit(hdr.str());

    for (std::size_t i = 0u; i < snap.items.size(); ++i) {
        const auto& it = snap.items[i];
        std::ostringstream oss;
        oss << "  Emitter[" << i << "] gameObj=0x" << std::hex << it.game_obj << std::dec
            << " name=\"" << it.name << "\" dist=" << std::fixed << std::setprecision(2)
            << it.dist_to_listener << "m";
        if (it.has_position) {
            oss << " pos=(" << std::setprecision(3) << it.position.X << "," << it.position.Y << ","
                << it.position.Z << ")";
        } else {
            oss << " pos=(none)";
        }
        oss << " multiPos=" << (it.is_multi_pos ? static_cast<unsigned>(it.multi_pos_count) : 0u)
            << " obs=" << std::setprecision(2) << it.obstruction << " occ=" << it.occlusion
            << " events=[";
        for (std::uint32_t e = 0u; e < it.recent_event_count; ++e) {
            if (e > 0u) {
                oss << ",";
            }
            oss << "0x" << std::hex << it.recent_events[e];
        }
        oss << "] aux=[";
        for (std::uint32_t a = 0u; a < it.aux_send_count; ++a) {
            if (a > 0u) {
                oss << ",";
            }
            oss << "0x" << std::hex << it.aux_sends[a].aux_bus_id << "@" << std::dec
                << std::setprecision(2) << it.aux_sends[a].gain;
        }
        oss << "] listeners=[";
        for (std::uint32_t l = 0u; l < it.listener_count; ++l) {
            if (l > 0u) {
                oss << ",";
            }
            oss << "0x" << std::hex << it.listeners[l];
        }
        oss << "]";
        emit(oss.str());
    }
    return snap.items.size();
}

AuditorUiSnapshot SourceAuditor::BuildUiSnapshot(std::uint64_t now_ms, AuditorFilterMode filter,
                                                 std::size_t max_items) const {
    AuditorUiSnapshot snap{};
    const auto records = registry_.SnapshotAll();
    const auto def_listeners = registry_.GetDefaultListeners();
    snap.total_registered = records.size();
    snap.listener_valid =
        registry_.GetListenerTransform(snap.listener_id, snap.listener_transform);

    bool solo_active = false;
    wwise::AkGameObjectID solo_target = wwise::AK_INVALID_GAME_OBJECT;
    std::unordered_set<wwise::AkGameObjectID> muted_copy;
    bool bring_active = false;
    wwise::AkGameObjectID bring_target = wwise::AK_INVALID_GAME_OBJECT;
    bool ping_active = false;
    wwise::AkGameObjectID ping_target = wwise::AK_INVALID_GAME_OBJECT;
    std::uint64_t last_interact = 0u;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        solo_active = solo_active_;
        solo_target = solo_target_;
        muted_copy = muted_targets_;
        bring_active = bring_active_;
        bring_target = bring_target_;
        ping_active = ping_active_;
        ping_target = ping_target_go_;
        last_interact = last_interaction_ms_;
    }

    snap.solo_active = solo_active;
    snap.solo_target = solo_target;
    snap.muted_count = muted_copy.size();
    snap.bring_active = bring_active;
    snap.bring_target = bring_target;
    snap.ping_active = ping_active;
    snap.ping_target = ping_target;
    if (solo_active || !muted_copy.empty() || bring_active) {
        const std::uint64_t elapsed = (now_ms >= last_interact) ? (now_ms - last_interact) : 0u;
        const std::uint64_t rem =
            (elapsed < kWatchdogTimeoutMs) ? (kWatchdogTimeoutMs - elapsed) : 0u;
        snap.watchdog_remaining_sec = static_cast<float>(rem) * 0.001f;
    }

    std::vector<AuditorSourceItem> list;
    list.reserve(records.size());
    for (const auto& rec : records) {
        if (IsEdmpOwnGameObject(rec.game_obj) ||
            (snap.listener_id != wwise::AK_INVALID_GAME_OBJECT && rec.game_obj == snap.listener_id)) {
            continue;
        }
        AuditorSourceItem item{};
        item.game_obj = rec.game_obj;
        item.name = rec.name;
        item.last_event_id = rec.last_event_id;
        item.recent_event_count = rec.recent_event_count;
        for (std::uint32_t i = 0u; i < rec.recent_event_count; ++i) {
            item.recent_events[i] = rec.recent_events[i];
        }
        item.has_position = rec.has_position;
        item.position = rec.transform.position;
        if (rec.has_position && snap.listener_valid) {
            item.dist_to_listener = Distance3D(rec.transform.position, snap.listener_transform.position);
        } else {
            item.dist_to_listener = -1.0f;
        }
        item.is_multi_pos = rec.is_multi_pos;
        item.multi_pos_count = rec.saved_multi_pos_count;
        item.obstruction = rec.last_obstruction;
        item.occlusion = rec.last_occlusion;
        item.aux_send_count = rec.aux_send_count;
        for (std::uint32_t i = 0u; i < rec.aux_send_count; ++i) {
            item.aux_sends[i] = rec.aux_sends[i];
        }
        const auto eff_listeners =
            SourceRegistry::CollectEffectiveListeners(rec, def_listeners, snap.listener_id);
        item.listener_count = static_cast<std::uint32_t>(
            std::min<std::size_t>(eff_listeners.size(), SourceRecord::kMaxListenerLinks));
        for (std::uint32_t i = 0u; i < item.listener_count; ++i) {
            item.listeners[i] = eff_listeners[i];
        }
        const auto orient = WwiseRecon::GetEmitterOrientationSummary(rec.game_obj);
        if (orient.valid) {
            item.ship_frame_yaw_delta_deg = orient.emitter_yaw_span_deg;
        }
        item.last_event_ms = rec.last_event_ms;
        item.is_solo = solo_active && (solo_target == rec.game_obj);
        item.is_muted = muted_copy.find(rec.game_obj) != muted_copy.end();
        item.is_brought = bring_active && (bring_target == rec.game_obj);

        if (filter == AuditorFilterMode::Nearby25m) {
            if (!item.has_position || item.dist_to_listener < 0.0f ||
                item.dist_to_listener > 25.0f) {
                continue;
            }
        } else if (filter == AuditorFilterMode::RecentEvents) {
            if (item.last_event_id == 0u) {
                continue;
            }
        }
        list.push_back(std::move(item));
    }

    if (filter == AuditorFilterMode::RecentEvents) {
        std::sort(list.begin(), list.end(),
                  [](const AuditorSourceItem& a, const AuditorSourceItem& b) {
                      if (a.last_event_ms != b.last_event_ms) {
                          return a.last_event_ms > b.last_event_ms;
                      }
                      return a.game_obj < b.game_obj;
                  });
    } else {
        std::sort(list.begin(), list.end(),
                  [](const AuditorSourceItem& a, const AuditorSourceItem& b) {
                      const bool a_has = a.dist_to_listener >= 0.0f;
                      const bool b_has = b.dist_to_listener >= 0.0f;
                      if (a_has != b_has) {
                          return a_has;
                      }
                      if (a_has) {
                          const int a_bucket = static_cast<int>(a.dist_to_listener * 10.0f);
                          const int b_bucket = static_cast<int>(b.dist_to_listener * 10.0f);
                          if (a_bucket != b_bucket) {
                              return a_bucket < b_bucket;
                          }
                      }
                      const bool a_ev = a.last_event_id != 0u;
                      const bool b_ev = b.last_event_id != 0u;
                      if (a_ev != b_ev) {
                          return a_ev;
                      }
                      if (a_has && a.dist_to_listener != b.dist_to_listener) {
                          return a.dist_to_listener < b.dist_to_listener;
                      }
                      return a.game_obj < b.game_obj;
                  });
    }

    if (list.size() > max_items) {
        list.resize(max_items);
    }
    snap.items = std::move(list);
    return snap;
}

}  // namespace edmp
