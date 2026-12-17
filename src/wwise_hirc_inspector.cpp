#include "wwise_hirc_inspector.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace edmp {
namespace {

constexpr float kRadToDeg = 57.2957795130823208768f;
constexpr std::uint32_t kExpectedBkhdVersion = 135u;
constexpr std::uint32_t kMaxHircScanObjects = 65536u;

class BoundedReader {
public:
    BoundedReader(const std::uint8_t* data, std::size_t size) noexcept
        : data_(data), size_(size), pos_(0u) {}

    [[nodiscard]] std::size_t Pos() const noexcept { return pos_; }
    [[nodiscard]] std::size_t Remaining() const noexcept {
        return (pos_ <= size_) ? (size_ - pos_) : 0u;
    }

    bool ReadU8(std::uint8_t& out) noexcept {
        if (Remaining() < 1u) {
            return false;
        }
        out = data_[pos_];
        pos_ += 1u;
        return true;
    }

    bool ReadU32(std::uint32_t& out) noexcept {
        if (Remaining() < 4u) {
            return false;
        }
        const std::uint8_t* p = data_ + pos_;
        out = static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u) |
              (static_cast<std::uint32_t>(p[2]) << 16u) |
              (static_cast<std::uint32_t>(p[3]) << 24u);
        pos_ += 4u;
        return true;
    }

    bool Skip(std::size_t count) noexcept {
        if (count > Remaining()) {
            return false;
        }
        pos_ += count;
        return true;
    }

    [[nodiscard]] const std::uint8_t* PtrAt(std::size_t offset) const noexcept {
        return (offset <= size_) ? (data_ + offset) : nullptr;
    }

private:
    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t pos_;
};

std::string BytesToHex(const std::vector<std::uint8_t>& bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 3u);
    for (std::size_t i = 0u; i < bytes.size(); ++i) {
        if (i > 0u) {
            out.push_back(' ');
        }
        out.push_back(kHex[(bytes[i] >> 4u) & 0x0Fu]);
        out.push_back(kHex[bytes[i] & 0x0Fu]);
    }
    return out;
}

bool TryInspectSound3DObject(const std::uint8_t* obj_payload, std::uint32_t sec_size,
                             std::uint32_t bank_id, CapturedSound3DSample& out) noexcept {
    BoundedReader r(obj_payload, static_cast<std::size_t>(sec_size));

    std::uint32_t obj_id = 0u;
    if (!r.ReadU32(obj_id)) {
        return false;
    }

    // AkBankSourceData (Wwise 2019.2 v135)
    std::uint32_t plugin_id = 0u;
    std::uint8_t stream_type = 0u;
    std::uint32_t source_id = 0u;
    std::uint32_t in_mem_media_size = 0u;
    std::uint8_t source_bits = 0u;
    if (!r.ReadU32(plugin_id) || !r.ReadU8(stream_type) || !r.ReadU32(source_id) ||
        !r.ReadU32(in_mem_media_size) || !r.ReadU8(source_bits)) {
        return false;
    }
    (void)stream_type;
    (void)source_id;
    (void)in_mem_media_size;
    (void)source_bits;

    // Source plugins (type == AkPluginTypeSource == 2) serialize uParamSize + params.
    const std::uint32_t plugin_type = plugin_id & 0x0Fu;
    if (plugin_type == static_cast<std::uint32_t>(wwise::AkPluginTypeSource)) {
        std::uint32_t param_size = 0u;
        if (!r.ReadU32(param_size) || !r.Skip(static_cast<std::size_t>(param_size))) {
            return false;
        }
    }

    // NodeBaseParams::NodeInitialFxParams
    std::uint8_t is_override_parent_fx = 0u;
    std::uint8_t num_fx = 0u;
    if (!r.ReadU8(is_override_parent_fx) || !r.ReadU8(num_fx)) {
        return false;
    }
    (void)is_override_parent_fx;
    if (num_fx > 0u) {
        // bitsFXBypass (1B) + num_fx * (uFXIndex:1, fxID:4, bIsShareSet:1, bIsRendered:1)
        const std::size_t fx_bytes = 1u + static_cast<std::size_t>(num_fx) * 7u;
        if (!r.Skip(fx_bytes)) {
            return false;
        }
    }

    // bOverrideAttachmentParams(1), OverrideBusId(4), DirectParentID(4), byBitVector(1)
    std::uint8_t override_attach = 0u;
    std::uint32_t override_bus_id = 0u;
    std::uint32_t direct_parent_id = 0u;
    std::uint8_t bit_vector = 0u;
    if (!r.ReadU8(override_attach) || !r.ReadU32(override_bus_id) ||
        !r.ReadU32(direct_parent_id) || !r.ReadU8(bit_vector)) {
        return false;
    }
    (void)override_attach;
    (void)direct_parent_id;
    (void)bit_vector;

    // NodeInitialParams: PropBundle (cProps * 5B) + RangedPropBundle (cProps * 9B)
    std::uint8_t c_props = 0u;
    if (!r.ReadU8(c_props) || !r.Skip(static_cast<std::size_t>(c_props) * 5u)) {
        return false;
    }
    std::uint8_t c_ranged_props = 0u;
    if (!r.ReadU8(c_ranged_props) || !r.Skip(static_cast<std::size_t>(c_ranged_props) * 9u)) {
        return false;
    }

    // PositioningParams starts here.
    const std::size_t positioning_offset = r.Pos();
    std::uint8_t u_bits_positioning = 0u;
    if (!r.ReadU8(u_bits_positioning)) {
        return false;
    }
    if (u_bits_positioning == 0u) {
        return false;
    }

    const std::size_t avail = static_cast<std::size_t>(sec_size) - positioning_offset;
    const std::size_t dump_len = std::min(avail, kMaxSoundPositioningDumpBytes);
    const std::uint8_t* start_ptr = r.PtrAt(positioning_offset);
    if (!start_ptr) {
        return false;
    }

    try {
        out.found = true;
        out.bank_id = bank_id;
        out.object_id = obj_id;
        out.object_size = sec_size;
        out.override_bus_id = override_bus_id;
        out.positioning_offset = static_cast<std::uint32_t>(positioning_offset);
        out.u_bits_positioning = u_bits_positioning;
        out.positioning_bytes.assign(start_ptr, start_ptr + dump_len);
        return true;
    } catch (...) {
        out = CapturedSound3DSample{};
        return false;
    }
}

bool TryInspectAttenuationObject(const std::uint8_t* obj_payload, std::uint32_t sec_size,
                                 std::uint32_t bank_id, CapturedAttenuationSample& out) noexcept {
    if (!obj_payload || sec_size < 4u) {
        return false;
    }
    BoundedReader r(obj_payload, static_cast<std::size_t>(sec_size));
    std::uint32_t obj_id = 0u;
    if (!r.ReadU32(obj_id)) {
        return false;
    }

    const std::size_t dump_len =
        std::min(static_cast<std::size_t>(sec_size), kMaxAttenuationDumpBytes);
    try {
        out.found = true;
        out.bank_id = bank_id;
        out.object_id = obj_id;
        out.object_size = sec_size;
        out.payload_bytes.assign(obj_payload, obj_payload + dump_len);
        return true;
    } catch (...) {
        out = CapturedAttenuationSample{};
        return false;
    }
}

bool IsFiniteVec(const wwise::AkVector& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

float Distance3D(const wwise::AkVector& a, const wwise::AkVector& b) noexcept {
    const double dx = static_cast<double>(a.X) - static_cast<double>(b.X);
    const double dy = static_cast<double>(a.Y) - static_cast<double>(b.Y);
    const double dz = static_cast<double>(a.Z) - static_cast<double>(b.Z);
    return static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
}

}  // namespace

Bank3DSchemaInspection InspectBankMemoryFor3DSchema(const void* data, std::size_t size) noexcept {
    Bank3DSchemaInspection result{};
    if (!data || size < 16u) {
        return result;
    }
    const auto* bytes = static_cast<const std::uint8_t*>(data);

    // Check leading BKHD chunk
    if (bytes[0] != 'B' || bytes[1] != 'K' || bytes[2] != 'H' || bytes[3] != 'D') {
        return result;
    }
    BoundedReader hdr_reader(bytes + 4u, size - 4u);
    std::uint32_t bkhd_size = 0u;
    std::uint32_t version = 0u;
    std::uint32_t bank_id = 0u;
    if (!hdr_reader.ReadU32(bkhd_size) || bkhd_size < 8u) {
        return result;
    }
    if (static_cast<std::size_t>(bkhd_size) > size - 8u) {
        return result;
    }
    if (!hdr_reader.ReadU32(version) || !hdr_reader.ReadU32(bank_id)) {
        return result;
    }
    result.bank_generator_version = version;
    result.bank_id = bank_id;
    if (version != kExpectedBkhdVersion) {
        return result;
    }
    result.valid_bkhd_v135 = true;

    // Walk top-level RIFF-style chunks safely to locate HIRC
    std::size_t offset = 8u + static_cast<std::size_t>(bkhd_size);
    while (offset + 8u <= size) {
        BoundedReader ch_r(bytes + offset + 4u, size - (offset + 4u));
        std::uint32_t chunk_size = 0u;
        if (!ch_r.ReadU32(chunk_size)) {
            break;
        }
        const std::size_t chunk_start = offset + 8u;
        if (static_cast<std::size_t>(chunk_size) > size - chunk_start) {
            break;
        }
        const std::size_t chunk_end = chunk_start + static_cast<std::size_t>(chunk_size);

        if (bytes[offset] == 'H' && bytes[offset + 1u] == 'I' && bytes[offset + 2u] == 'R' &&
            bytes[offset + 3u] == 'C' && chunk_size >= 4u) {
            BoundedReader hr(bytes + chunk_start, static_cast<std::size_t>(chunk_size));
            std::uint32_t raw_count = 0u;
            if (!hr.ReadU32(raw_count)) {
                break;
            }
            result.hirc_object_count = raw_count;
            const std::uint32_t obj_count = std::min<std::uint32_t>(raw_count, kMaxHircScanObjects);
            std::size_t cursor = chunk_start + 4u;

            for (std::uint32_t i = 0u; i < obj_count && cursor + 5u <= chunk_end; ++i) {
                const std::uint8_t hirc_type = bytes[cursor];
                BoundedReader sr(bytes + cursor + 1u, chunk_end - (cursor + 1u));
                std::uint32_t sec_size = 0u;
                if (!sr.ReadU32(sec_size)) {
                    break;
                }
                const std::size_t payload_start = cursor + 5u;
                if (sec_size < 4u || static_cast<std::size_t>(sec_size) > chunk_end - payload_start) {
                    break;
                }

                if (hirc_type == 0x02u && !result.sound_3d.found) {
                    TryInspectSound3DObject(bytes + payload_start, sec_size, bank_id,
                                            result.sound_3d);
                } else if (hirc_type == 0x0Eu && !result.attenuation.found) {
                    TryInspectAttenuationObject(bytes + payload_start, sec_size, bank_id,
                                                result.attenuation);
                }

                if (result.sound_3d.found && result.attenuation.found) {
                    return result;
                }
                cursor = payload_start + static_cast<std::size_t>(sec_size);
            }
            break;
        }
        offset = chunk_end;
    }

    return result;
}

std::vector<std::string> FormatBkhd135SchemaDump(const Bank3DSchemaInspection& info) {
    std::vector<std::string> lines;
    if (!info.valid_bkhd_v135) {
        return lines;
    }
    if (info.sound_3d.found) {
        std::ostringstream oss;
        oss << "BKHD135_DUMP type=CAkSound3D(0x02) bankId=0x" << std::hex << info.sound_3d.bank_id
            << " objectId=0x" << info.sound_3d.object_id << " objSize=" << std::dec
            << info.sound_3d.object_size << " overrideBus=0x" << std::hex
            << info.sound_3d.override_bus_id << " posOff=" << std::dec
            << info.sound_3d.positioning_offset << " uBitsPos=0x" << std::hex
            << static_cast<unsigned>(info.sound_3d.u_bits_positioning) << " dumpLen=" << std::dec
            << info.sound_3d.positioning_bytes.size()
            << " hex=" << BytesToHex(info.sound_3d.positioning_bytes);
        lines.push_back(oss.str());
    }
    if (info.attenuation.found) {
        std::ostringstream oss;
        oss << "BKHD135_DUMP type=CAkAttenuation(0x0E) bankId=0x" << std::hex
            << info.attenuation.bank_id << " objectId=0x" << info.attenuation.object_id
            << " objSize=" << std::dec << info.attenuation.object_size
            << " dumpLen=" << info.attenuation.payload_bytes.size()
            << " hex=" << BytesToHex(info.attenuation.payload_bytes);
        lines.push_back(oss.str());
    }
    return lines;
}

float ShipFrameOrientationProbe::ComputeYawDeg(const wwise::AkVector& front) noexcept {
    if (!std::isfinite(front.X) || !std::isfinite(front.Z)) {
        return 0.0f;
    }
    const float horiz_sq = front.X * front.X + front.Z * front.Z;
    if (horiz_sq < 1e-8f) {
        return 0.0f;
    }
    return std::atan2(front.X, front.Z) * kRadToDeg;
}

float ShipFrameOrientationProbe::WrapAngleDeltaDeg(float delta_deg) noexcept {
    if (!std::isfinite(delta_deg)) {
        return 0.0f;
    }
    while (delta_deg > 180.0f) {
        delta_deg -= 360.0f;
    }
    while (delta_deg < -180.0f) {
        delta_deg += 360.0f;
    }
    return delta_deg;
}

void ShipFrameOrientationProbe::OnListenerTransform(const wwise::AkTransform& tf,
                                                    std::uint64_t now_ms) {
    if (!IsFiniteVec(tf.position) || !IsFiniteVec(tf.orientationFront)) {
        return;
    }
    const float yaw = ComputeYawDeg(tf.orientationFront);
    std::lock_guard<std::mutex> lk(mutex_);
    listener_pos_ = tf.position;
    if (!listener_valid_) {
        listener_valid_ = true;
        listener_prev_yaw_deg_ = yaw;
        listener_unwrapped_yaw_deg_ = 0.0f;
        listener_window_min_yaw_deg_ = 0.0f;
        listener_window_max_yaw_deg_ = 0.0f;
        listener_window_start_ms_ = now_ms;
    } else {
        const float delta = WrapAngleDeltaDeg(yaw - listener_prev_yaw_deg_);
        listener_prev_yaw_deg_ = yaw;
        listener_unwrapped_yaw_deg_ += delta;
        if (now_ms >= listener_window_start_ms_ &&
            (now_ms - listener_window_start_ms_) > kWindowMs) {
            listener_window_min_yaw_deg_ = listener_unwrapped_yaw_deg_;
            listener_window_max_yaw_deg_ = listener_unwrapped_yaw_deg_;
            listener_window_start_ms_ = now_ms;
        } else {
            listener_window_min_yaw_deg_ =
                std::min(listener_window_min_yaw_deg_, listener_unwrapped_yaw_deg_);
            listener_window_max_yaw_deg_ =
                std::max(listener_window_max_yaw_deg_, listener_unwrapped_yaw_deg_);
        }
    }
    listener_last_seen_ms_ = now_ms;

    // Update active emitters' observed listener yaw span so static/less-frequent emitters
    // still reflect the listener's head rotation over the same window.
    for (auto& kv : emitters_) {
        EmitterState& e = kv.second;
        if (now_ms >= e.last_seen_ms && (now_ms - e.last_seen_ms) <= kWindowMs) {
            if (!e.has_listener_ref) {
                e.has_listener_ref = true;
                e.listener_anchor_rel_deg = listener_unwrapped_yaw_deg_;
                e.listener_min_rel_deg = 0.0f;
                e.listener_max_rel_deg = 0.0f;
            } else {
                const float lrel = listener_unwrapped_yaw_deg_ - e.listener_anchor_rel_deg;
                e.listener_min_rel_deg = std::min(e.listener_min_rel_deg, lrel);
                e.listener_max_rel_deg = std::max(e.listener_max_rel_deg, lrel);
            }
            e.dist_to_listener = Distance3D(e.current_pos, listener_pos_);
        }
    }
}

void ShipFrameOrientationProbe::OnEmitterTransform(wwise::AkGameObjectID game_obj,
                                                   const wwise::AkTransform& tf,
                                                   std::uint64_t now_ms) {
    if (wwise::IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    if (!IsFiniteVec(tf.position) || !IsFiniteVec(tf.orientationFront)) {
        return;
    }

    const float yaw = ComputeYawDeg(tf.orientationFront);
    std::lock_guard<std::mutex> lk(mutex_);

    auto it = emitters_.find(game_obj);
    if (it == emitters_.end()) {
        if (emitters_.size() >= kMaxTrackedEmitters) {
            for (auto eit = emitters_.begin(); eit != emitters_.end();) {
                if (now_ms > eit->second.last_seen_ms &&
                    (now_ms - eit->second.last_seen_ms) > kWindowMs) {
                    eit = emitters_.erase(eit);
                } else {
                    ++eit;
                }
            }
            if (emitters_.size() >= kMaxTrackedEmitters) {
                auto oldest = emitters_.begin();
                for (auto eit = emitters_.begin(); eit != emitters_.end(); ++eit) {
                    if (eit->second.last_seen_ms < oldest->second.last_seen_ms) {
                        oldest = eit;
                    }
                }
                if (oldest != emitters_.end()) {
                    emitters_.erase(oldest);
                }
            }
        }
        EmitterState st{};
        st.initial_pos = tf.position;
        st.current_pos = tf.position;
        st.initial_front = tf.orientationFront;
        st.current_front = tf.orientationFront;
        st.anchor_yaw_deg = yaw;
        st.prev_yaw_deg = yaw;
        st.window_start_ms = now_ms;
        st.last_seen_ms = now_ms;
        if (listener_valid_) {
            st.has_listener_ref = true;
            st.listener_anchor_rel_deg = listener_unwrapped_yaw_deg_;
            st.dist_to_listener = Distance3D(tf.position, listener_pos_);
        }
        emitters_.emplace(game_obj, st);
        return;
    }

    EmitterState& st = it->second;
    if (now_ms >= st.window_start_ms && (now_ms - st.window_start_ms) > kWindowMs) {
        st.initial_pos = tf.position;
        st.initial_front = tf.orientationFront;
        st.anchor_yaw_deg = yaw;
        st.prev_yaw_deg = yaw;
        st.rel_yaw_deg = 0.0f;
        st.min_rel_yaw_deg = 0.0f;
        st.max_rel_yaw_deg = 0.0f;
        st.window_start_ms = now_ms;
        if (listener_valid_) {
            st.has_listener_ref = true;
            st.listener_anchor_rel_deg = listener_unwrapped_yaw_deg_;
            st.listener_min_rel_deg = 0.0f;
            st.listener_max_rel_deg = 0.0f;
        }
    } else {
        const float delta = WrapAngleDeltaDeg(yaw - st.prev_yaw_deg);
        st.prev_yaw_deg = yaw;
        st.rel_yaw_deg += delta;
        st.min_rel_yaw_deg = std::min(st.min_rel_yaw_deg, st.rel_yaw_deg);
        st.max_rel_yaw_deg = std::max(st.max_rel_yaw_deg, st.rel_yaw_deg);
        if (listener_valid_) {
            if (!st.has_listener_ref) {
                st.has_listener_ref = true;
                st.listener_anchor_rel_deg = listener_unwrapped_yaw_deg_;
                st.listener_min_rel_deg = 0.0f;
                st.listener_max_rel_deg = 0.0f;
            } else {
                const float lrel = listener_unwrapped_yaw_deg_ - st.listener_anchor_rel_deg;
                st.listener_min_rel_deg = std::min(st.listener_min_rel_deg, lrel);
                st.listener_max_rel_deg = std::max(st.listener_max_rel_deg, lrel);
            }
        }
    }
    st.current_pos = tf.position;
    st.current_front = tf.orientationFront;
    st.last_seen_ms = now_ms;
    if (listener_valid_) {
        st.dist_to_listener = Distance3D(tf.position, listener_pos_);
    }
}

void ShipFrameOrientationProbe::OnUnregisterGameObj(wwise::AkGameObjectID game_obj) {
    std::lock_guard<std::mutex> lk(mutex_);
    emitters_.erase(game_obj);
}

void ShipFrameOrientationProbe::OnUnregisterAllGameObj() { Clear(); }

void ShipFrameOrientationProbe::Clear() {
    std::lock_guard<std::mutex> lk(mutex_);
    listener_valid_ = false;
    listener_pos_ = wwise::AkVector{};
    listener_prev_yaw_deg_ = 0.0f;
    listener_unwrapped_yaw_deg_ = 0.0f;
    listener_window_min_yaw_deg_ = 0.0f;
    listener_window_max_yaw_deg_ = 0.0f;
    listener_window_start_ms_ = 0u;
    listener_last_seen_ms_ = 0u;
    emitters_.clear();
}

std::vector<ShipFrameCandidate> ShipFrameOrientationProbe::GetCandidates(
    std::uint64_t now_ms, std::size_t max_results) const {
    std::vector<ShipFrameCandidate> out;
    if (max_results == 0u) {
        return out;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!listener_valid_) {
        return out;
    }
    for (const auto& kv : emitters_) {
        const EmitterState& st = kv.second;
        if (now_ms > st.last_seen_ms && (now_ms - st.last_seen_ms) > kWindowMs) {
            continue;
        }
        if (!st.has_listener_ref) {
            continue;
        }
        const float listener_span = st.listener_max_rel_deg - st.listener_min_rel_deg;
        const float emitter_span = st.max_rel_yaw_deg - st.min_rel_yaw_deg;
        if (st.dist_to_listener < kMaxCandidateDistMeters &&
            listener_span > kMinListenerYawSpanDeg && emitter_span < kMaxEmitterYawSpanDeg) {
            ShipFrameCandidate c{};
            c.game_obj = kv.first;
            c.dist_to_listener = st.dist_to_listener;
            c.listener_yaw_span_deg = listener_span;
            c.emitter_yaw_span_deg = emitter_span;
            c.position = st.current_pos;
            c.orientation_front = st.current_front;
            c.last_seen_ms = st.last_seen_ms;
            out.push_back(c);
        }
    }
    std::sort(out.begin(), out.end(), [](const ShipFrameCandidate& a, const ShipFrameCandidate& b) {
        if (a.dist_to_listener != b.dist_to_listener) {
            return a.dist_to_listener < b.dist_to_listener;
        }
        return a.game_obj < b.game_obj;
    });
    if (out.size() > max_results) {
        out.resize(max_results);
    }
    return out;
}

bool ShipFrameOrientationProbe::TryGetCandidate(wwise::AkGameObjectID game_obj,
                                                ShipFrameCandidate& out) const {
    std::lock_guard<std::mutex> lk(mutex_);
    const auto it = emitters_.find(game_obj);
    if (it == emitters_.end()) {
        return false;
    }
    const EmitterState& st = it->second;
    out = ShipFrameCandidate{};
    out.game_obj = game_obj;
    out.dist_to_listener = st.dist_to_listener;
    out.listener_yaw_span_deg =
        st.has_listener_ref ? (st.listener_max_rel_deg - st.listener_min_rel_deg) : 0.0f;
    out.emitter_yaw_span_deg = st.max_rel_yaw_deg - st.min_rel_yaw_deg;
    out.position = st.current_pos;
    out.orientation_front = st.current_front;
    out.last_seen_ms = st.last_seen_ms;
    return true;
}

EmitterOrientationSummary ShipFrameOrientationProbe::GetEmitterSummary(
    wwise::AkGameObjectID game_obj) const {
    std::lock_guard<std::mutex> lk(mutex_);
    EmitterOrientationSummary out{};
    const auto it = emitters_.find(game_obj);
    if (it == emitters_.end()) {
        return out;
    }
    const EmitterState& st = it->second;
    out.valid = true;
    out.emitter_yaw_span_deg = st.max_rel_yaw_deg - st.min_rel_yaw_deg;
    out.listener_yaw_span_deg =
        st.has_listener_ref ? (st.listener_max_rel_deg - st.listener_min_rel_deg) : 0.0f;
    out.dist_to_listener = st.dist_to_listener;
    return out;
}

float ShipFrameOrientationProbe::ListenerYawSpanDeg() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!listener_valid_) {
        return 0.0f;
    }
    return listener_window_max_yaw_deg_ - listener_window_min_yaw_deg_;
}

}  // namespace edmp
