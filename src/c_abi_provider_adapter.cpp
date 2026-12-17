#include "c_abi_provider_adapter.h"

#include "wwise_recon.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>

namespace edmp {
namespace {

constexpr std::size_t kMaxLogBytes = 512u;

std::uint64_t HostEpochMs() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

template <typename T>
bool ValidateAbiStruct(const T* ptr) noexcept {
    return ptr != nullptr && ptr->abi_version == EDMP_PROVIDER_ABI_VERSION &&
           ptr->struct_size >= static_cast<std::uint32_t>(sizeof(T));
}

std::string CopyNullableUtf8(const char* s) { return s ? std::string(s) : std::string(); }

std::string SanitizeLogMessage(const char* msg) {
    if (!msg) {
        return {};
    }
    std::string out;
    const std::size_t raw_len = std::strlen(msg);
    const std::size_t clamped_len = std::min(raw_len, kMaxLogBytes);
    out.reserve(clamped_len);
    for (std::size_t i = 0u; i < clamped_len; ++i) {
        const char ch = msg[i];
        if (ch == '\r' || ch == '\n') {
            out.push_back(' ');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

const char* LogLevelTag(std::uint32_t level) noexcept {
    switch (level) {
        case EDMP_LOG_TRACE:
            return "TRACE";
        case EDMP_LOG_DEBUG:
            return "DEBUG";
        case EDMP_LOG_INFO:
            return "INFO";
        case EDMP_LOG_WARN:
            return "WARN";
        case EDMP_LOG_ERROR:
            return "ERROR";
        default:
            return "LOG";
    }
}

struct GateReadGuard {
    CAbiProviderAdapter* adapter = nullptr;
    std::atomic<std::uint32_t>* active_counter = nullptr;

    template <typename GateType>
    explicit GateReadGuard(void* user_data, GateType* /*tag*/) noexcept {
        auto* gate = static_cast<GateType*>(user_data);
        if (!gate || !gate->alive.load(std::memory_order_acquire)) {
            return;
        }
        gate->active_callbacks.fetch_add(1u, std::memory_order_acq_rel);
        if (!gate->alive.load(std::memory_order_acquire)) {
            gate->active_callbacks.fetch_sub(1u, std::memory_order_release);
            return;
        }
        adapter = gate->adapter;
        active_counter = &gate->active_callbacks;
    }

    ~GateReadGuard() noexcept {
        if (active_counter) {
            active_counter->fetch_sub(1u, std::memory_order_release);
        }
    }

    GateReadGuard(const GateReadGuard&) = delete;
    GateReadGuard& operator=(const GateReadGuard&) = delete;
};

}  // namespace

std::unique_ptr<CAbiProviderAdapter> CAbiProviderAdapter::Create(const EdmpProviderVTable* vtable,
                                                                 LogSink log_sink) {
    if (!ValidateAbiStruct(vtable)) {
        return nullptr;
    }
    if (!vtable->get_info || !vtable->create || !vtable->attach_ring || !vtable->detach_ring ||
        !vtable->send_command || !vtable->enumerate_settings || !vtable->destroy) {
        return nullptr;
    }

    EdmpProviderInfo info{};
    info.struct_size = static_cast<std::uint32_t>(sizeof(EdmpProviderInfo));
    info.abi_version = EDMP_PROVIDER_ABI_VERSION;
    if (vtable->get_info(&info) != EDMP_PROVIDER_OK) {
        return nullptr;
    }
    if (!ValidateAbiStruct(&info) || !info.id || info.id[0] == '\0' || !info.display_name) {
        return nullptr;
    }

    return std::unique_ptr<CAbiProviderAdapter>(
        new CAbiProviderAdapter(vtable, info, std::move(log_sink)));
}

CAbiProviderAdapter::CAbiProviderAdapter(const EdmpProviderVTable* vtable,
                                         const EdmpProviderInfo& info, LogSink log_sink)
    : vtable_(vtable),
      id_(CopyNullableUtf8(info.id)),
      display_name_(CopyNullableUtf8(info.display_name)),
      version_(CopyNullableUtf8(info.version)),
      capabilities_(info.capabilities_mask),
      log_sink_(std::move(log_sink)) {
    // Intentionally leaked process-lifetime gate (Invariant 4: zero UAF on detached callbacks).
    gate_ = new CallbackGate{};
    gate_->adapter = this;
    gate_->alive.store(false, std::memory_order_release);

    callbacks_.struct_size = static_cast<std::uint32_t>(sizeof(EdmpHostCallbacks));
    callbacks_.abi_version = EDMP_PROVIDER_ABI_VERSION;
    callbacks_.user_data = gate_;
    callbacks_.now_epoch_ms = &CAbiProviderAdapter::CbNowEpochMs;
    callbacks_.on_playback_state = &CAbiProviderAdapter::CbOnPlaybackState;
    callbacks_.on_metadata = &CAbiProviderAdapter::CbOnMetadata;
    callbacks_.on_queue = &CAbiProviderAdapter::CbOnQueue;
    callbacks_.on_search_results = &CAbiProviderAdapter::CbOnSearchResults;
    callbacks_.on_browse_results = &CAbiProviderAdapter::CbOnBrowseResults;
    callbacks_.on_auth_state = &CAbiProviderAdapter::CbOnAuthState;
    callbacks_.on_lyrics = &CAbiProviderAdapter::CbOnLyrics;
    callbacks_.on_artwork = &CAbiProviderAdapter::CbOnArtwork;
    callbacks_.on_log = &CAbiProviderAdapter::CbOnLog;
}

CAbiProviderAdapter::~CAbiProviderAdapter() { Shutdown(/*process_terminating=*/false); }

bool CAbiProviderAdapter::IsConnected() const noexcept {
    return handle_.load(std::memory_order_acquire) != nullptr &&
           !shutting_down_.load(std::memory_order_acquire) &&
           !panicked_.load(std::memory_order_acquire);
}

bool CAbiProviderAdapter::Initialize(const ProviderInitConfig& cfg) {
    if (handle_.load(std::memory_order_acquire) != nullptr) {
        return true;
    }
    shutting_down_.store(false, std::memory_order_release);
    panicked_.store(false, std::memory_order_release);
    gate_->alive.store(true, std::memory_order_release);

    EdmpProviderInitConfig abi_cfg{};
    abi_cfg.struct_size = static_cast<std::uint32_t>(sizeof(EdmpProviderInitConfig));
    abi_cfg.abi_version = EDMP_PROVIDER_ABI_VERSION;
    abi_cfg.data_dir_utf8 = cfg.data_dir_utf8.c_str();
    abi_cfg.locale_utf8 = cfg.locale_utf8.empty() ? nullptr : cfg.locale_utf8.c_str();
    abi_cfg.is_wine_or_proton = cfg.is_wine_or_proton ? 1u : 0u;

    EdmpProviderHandle* raw_handle = nullptr;
    const EdmpProviderResult res = vtable_->create(&abi_cfg, &callbacks_, &raw_handle);
    last_result_.store(res, std::memory_order_release);
    if (res == EDMP_PROVIDER_ERR_PANICKED) {
        panicked_.store(true, std::memory_order_release);
    }
    if (res != EDMP_PROVIDER_OK || !raw_handle) {
        gate_->alive.store(false, std::memory_order_release);
        return false;
    }

    handle_.store(raw_handle, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        settings_dirty_ = true;
    }
    return true;
}

std::uint32_t CAbiProviderAdapter::AttachAudioRing(const EdmpSpscRingDesc& ring) {
    auto* h = handle_.load(std::memory_order_acquire);
    if (!h || shutting_down_.load(std::memory_order_acquire)) {
        return EDMP_PROVIDER_ERR_SHUTTING_DOWN;
    }
    const EdmpProviderResult res = vtable_->attach_ring(h, &ring);
    last_result_.store(res, std::memory_order_release);
    if (res == EDMP_PROVIDER_ERR_PANICKED) {
        panicked_.store(true, std::memory_order_release);
    }
    return res;
}

std::uint32_t CAbiProviderAdapter::DetachAudioRing() {
    auto* h = handle_.load(std::memory_order_acquire);
    if (!h) {
        return EDMP_PROVIDER_OK;
    }
    const EdmpProviderResult res = vtable_->detach_ring(h);
    last_result_.store(res, std::memory_order_release);
    if (res == EDMP_PROVIDER_ERR_PANICKED) {
        panicked_.store(true, std::memory_order_release);
    }
    return res;
}

void CAbiProviderAdapter::Shutdown(bool process_terminating) noexcept {
    shutting_down_.store(true, std::memory_order_release);
    if (gate_) {
        gate_->alive.store(false, std::memory_order_release);
    }

    auto* h = handle_.exchange(nullptr, std::memory_order_acq_rel);
    if (process_terminating) {
        // Strictly lock-free fast-path under Windows loader lock: no mutexes, no joins, no sleeps.
        if (h && vtable_ && vtable_->destroy) {
            (void)vtable_->destroy(h, 1u);
        }
        return;
    }

    if (h && vtable_ && vtable_->destroy) {
        const EdmpProviderResult res = vtable_->destroy(h, 0u);
        last_result_.store(res, std::memory_order_release);
    }

    if (gate_) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
        while (gate_->active_callbacks.load(std::memory_order_acquire) > 0u &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
    }
}

std::uint32_t CAbiProviderAdapter::SendCommandRaw(const EdmpCommand& cmd) noexcept {
    auto* h = handle_.load(std::memory_order_acquire);
    if (!h || shutting_down_.load(std::memory_order_acquire)) {
        last_result_.store(EDMP_PROVIDER_ERR_SHUTTING_DOWN, std::memory_order_release);
        return EDMP_PROVIDER_ERR_SHUTTING_DOWN;
    }
    const EdmpProviderResult res = vtable_->send_command(h, &cmd);
    last_result_.store(res, std::memory_order_release);
    if (res == EDMP_PROVIDER_ERR_PANICKED) {
        panicked_.store(true, std::memory_order_release);
    } else if (res == EDMP_PROVIDER_OK && cmd.type == EDMP_CMD_APPLY_SETTING) {
        std::lock_guard<std::mutex> lk(state_mutex_);
        settings_dirty_ = true;
    }
    return res;
}

bool CAbiProviderAdapter::SendCommand(const EdmpCommand& cmd) noexcept {
    return SendCommandRaw(cmd) == EDMP_PROVIDER_OK;
}

bool CAbiProviderAdapter::CopyPlaybackState(PlaybackStateSnapshot& out,
                                            std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (playback_state_.generation == in_out_gen) {
        return false;
    }
    out = playback_state_;
    in_out_gen = playback_state_.generation;
    return true;
}

bool CAbiProviderAdapter::CopyMetadata(TrackMetadataSnapshot& out,
                                       std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (metadata_.generation == in_out_gen) {
        return false;
    }
    out = metadata_;
    in_out_gen = metadata_.generation;
    return true;
}

bool CAbiProviderAdapter::CopyAuthState(AuthStateSnapshot& out, std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (auth_state_.generation == in_out_gen) {
        return false;
    }
    out = auth_state_;
    in_out_gen = auth_state_.generation;
    return true;
}

bool CAbiProviderAdapter::CopyQueue(QueueSnapshot& out, std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (queue_.generation == in_out_gen) {
        return false;
    }
    out = queue_;
    in_out_gen = queue_.generation;
    return true;
}

bool CAbiProviderAdapter::CopySearchResults(CatalogListSnapshot& out,
                                            std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (search_results_.generation == in_out_gen) {
        return false;
    }
    out = search_results_;
    in_out_gen = search_results_.generation;
    return true;
}

bool CAbiProviderAdapter::CopyBrowseResults(CatalogListSnapshot& out,
                                            std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (browse_results_.generation == in_out_gen) {
        return false;
    }
    out = browse_results_;
    in_out_gen = browse_results_.generation;
    return true;
}

bool CAbiProviderAdapter::CopyLyrics(LyricsSnapshot& out, std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (lyrics_.generation == in_out_gen) {
        return false;
    }
    out = lyrics_;
    in_out_gen = lyrics_.generation;
    return true;
}

bool CAbiProviderAdapter::CopyArtwork(ArtworkSnapshot& out, std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (artwork_.generation == in_out_gen) {
        return false;
    }
    out = artwork_;
    in_out_gen = artwork_.generation;
    return true;
}

void CAbiProviderAdapter::RefreshSettingsCache() const {
    auto* h = handle_.load(std::memory_order_acquire);
    if (!h || shutting_down_.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<ProviderSettingDesc> collected;
    auto visitor = [](void* ctx, const EdmpSettingDesc* desc) {
        if (!ctx || !ValidateAbiStruct(desc) || !desc->key || !desc->label) {
            return;
        }
        auto* vec = static_cast<std::vector<ProviderSettingDesc>*>(ctx);
        ProviderSettingDesc entry{};
        entry.type = static_cast<SettingType>(desc->type);
        entry.requires_restart = (desc->requires_restart != 0u);
        entry.key = CopyNullableUtf8(desc->key);
        entry.label = CopyNullableUtf8(desc->label);
        entry.current_value_utf8 = CopyNullableUtf8(desc->current_value_utf8);
        entry.min_value = desc->min_value;
        entry.max_value = desc->max_value;
        if (desc->enum_labels && desc->enum_count > 0u) {
            entry.enum_labels.reserve(desc->enum_count);
            for (std::uint32_t i = 0u; i < desc->enum_count; ++i) {
                entry.enum_labels.push_back(CopyNullableUtf8(desc->enum_labels[i]));
            }
        }
        vec->push_back(std::move(entry));
    };

    if (vtable_->enumerate_settings(h, visitor, &collected) == EDMP_PROVIDER_OK) {
        std::lock_guard<std::mutex> lk(state_mutex_);
        settings_cache_ = std::move(collected);
        ++settings_generation_;
        settings_dirty_ = false;
    }
}

bool CAbiProviderAdapter::CopySettingsSchema(std::vector<ProviderSettingDesc>& out,
                                             std::uint64_t& in_out_gen) const {
    bool needs_refresh = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        needs_refresh = settings_dirty_;
    }
    if (needs_refresh) {
        RefreshSettingsCache();
    }
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (settings_generation_ == in_out_gen) {
        return false;
    }
    out = settings_cache_;
    in_out_gen = settings_generation_;
    return true;
}

std::uint64_t CAbiProviderAdapter::CbNowEpochMs(void* /*user_data*/) noexcept {
    return HostEpochMs();
}

void CAbiProviderAdapter::CbOnPlaybackState(void* user_data,
                                            const EdmpPlaybackState* state) noexcept {
    GateReadGuard guard(user_data, static_cast<CallbackGate*>(nullptr));
    if (guard.adapter) {
        guard.adapter->HandlePlaybackState(state);
    }
}

void CAbiProviderAdapter::CbOnMetadata(void* user_data, const EdmpTrackMetadata* meta) noexcept {
    GateReadGuard guard(user_data, static_cast<CallbackGate*>(nullptr));
    if (guard.adapter) {
        guard.adapter->HandleMetadata(meta);
    }
}

void CAbiProviderAdapter::CbOnQueue(void* user_data, const EdmpQueueItem* items,
                                    std::uint32_t count, std::uint32_t item_stride,
                                    std::uint64_t queue_generation) noexcept {
    GateReadGuard guard(user_data, static_cast<CallbackGate*>(nullptr));
    if (guard.adapter) {
        guard.adapter->HandleQueue(items, count, item_stride, queue_generation);
    }
}

void CAbiProviderAdapter::CbOnSearchResults(void* user_data, const EdmpSearchItem* items,
                                            std::uint32_t count, std::uint32_t item_stride,
                                            const char* continuation_token_utf8,
                                            std::uint64_t request_generation) noexcept {
    GateReadGuard guard(user_data, static_cast<CallbackGate*>(nullptr));
    if (guard.adapter) {
        guard.adapter->HandleCatalogResults(true, items, count, item_stride,
                                            continuation_token_utf8, request_generation);
    }
}

void CAbiProviderAdapter::CbOnBrowseResults(void* user_data, const EdmpSearchItem* items,
                                            std::uint32_t count, std::uint32_t item_stride,
                                            const char* continuation_token_utf8,
                                            std::uint64_t request_generation) noexcept {
    GateReadGuard guard(user_data, static_cast<CallbackGate*>(nullptr));
    if (guard.adapter) {
        guard.adapter->HandleCatalogResults(false, items, count, item_stride,
                                            continuation_token_utf8, request_generation);
    }
}

void CAbiProviderAdapter::CbOnAuthState(void* user_data, const EdmpAuthState* auth) noexcept {
    GateReadGuard guard(user_data, static_cast<CallbackGate*>(nullptr));
    if (guard.adapter) {
        guard.adapter->HandleAuthState(auth);
    }
}

void CAbiProviderAdapter::CbOnLyrics(void* user_data, const EdmpLyricsPayload* lyrics) noexcept {
    GateReadGuard guard(user_data, static_cast<CallbackGate*>(nullptr));
    if (guard.adapter) {
        guard.adapter->HandleLyrics(lyrics);
    }
}

void CAbiProviderAdapter::CbOnArtwork(void* user_data,
                                      const EdmpArtworkPayload* artwork) noexcept {
    GateReadGuard guard(user_data, static_cast<CallbackGate*>(nullptr));
    if (guard.adapter) {
        guard.adapter->HandleArtwork(artwork);
    }
}

void CAbiProviderAdapter::CbOnLog(void* user_data, std::uint32_t level,
                                  const char* message_utf8) noexcept {
    GateReadGuard guard(user_data, static_cast<CallbackGate*>(nullptr));
    if (guard.adapter) {
        guard.adapter->HandleLog(level, message_utf8);
    }
}

void CAbiProviderAdapter::HandlePlaybackState(const EdmpPlaybackState* state) {
    if (!ValidateAbiStruct(state)) {
        return;
    }
    std::lock_guard<std::mutex> lk(state_mutex_);
    playback_state_.position_ms = state->position_ms;
    playback_state_.duration_ms = state->duration_ms;
    playback_state_.is_playing = (state->is_playing != 0u);
    playback_state_.repeat_mode = static_cast<RepeatMode>(state->repeat_mode);
    playback_state_.shuffle = (state->shuffle != 0u);
    playback_state_.like_status = static_cast<LikeStatus>(state->like_status);
    playback_state_.volume = state->volume;
    playback_state_.generation =
        (state->generation > playback_state_.generation) ? state->generation
                                                         : (playback_state_.generation + 1u);
}

void CAbiProviderAdapter::HandleMetadata(const EdmpTrackMetadata* meta) {
    if (!ValidateAbiStruct(meta)) {
        return;
    }
    std::lock_guard<std::mutex> lk(state_mutex_);
    metadata_.track_id = CopyNullableUtf8(meta->track_id);
    metadata_.title = CopyNullableUtf8(meta->title);
    metadata_.artist = CopyNullableUtf8(meta->artist);
    metadata_.album = CopyNullableUtf8(meta->album);
    metadata_.artwork_id = CopyNullableUtf8(meta->artwork_id);
    metadata_.duration_ms = meta->duration_ms;
    metadata_.generation = (meta->generation > metadata_.generation) ? meta->generation
                                                                     : (metadata_.generation + 1u);
}

void CAbiProviderAdapter::HandleQueue(const EdmpQueueItem* items, std::uint32_t count,
                                      std::uint32_t item_stride, std::uint64_t queue_generation) {
    if (count > 0u && (!items || item_stride < sizeof(EdmpQueueItem))) {
        return;
    }
    std::vector<QueueItemEntry> parsed;
    parsed.reserve(count);
    const auto* base = reinterpret_cast<const std::uint8_t*>(items);
    for (std::uint32_t i = 0u; i < count; ++i) {
        const auto* item =
            reinterpret_cast<const EdmpQueueItem*>(base + static_cast<std::size_t>(i) * item_stride);
        if (!ValidateAbiStruct(item)) {
            continue;
        }
        QueueItemEntry entry{};
        entry.index = item->index;
        entry.is_current = (item->is_current != 0u);
        entry.item_id = CopyNullableUtf8(item->item_id);
        entry.title = CopyNullableUtf8(item->title);
        entry.artist = CopyNullableUtf8(item->artist);
        entry.album = CopyNullableUtf8(item->album);
        entry.duration_ms = item->duration_ms;
        parsed.push_back(std::move(entry));
    }

    std::lock_guard<std::mutex> lk(state_mutex_);
    queue_.items = std::move(parsed);
    queue_.generation =
        (queue_generation > queue_.generation) ? queue_generation : (queue_.generation + 1u);
}

void CAbiProviderAdapter::HandleCatalogResults(bool is_search, const EdmpSearchItem* items,
                                               std::uint32_t count, std::uint32_t item_stride,
                                               const char* continuation_token_utf8,
                                               std::uint64_t request_generation) {
    if (count > 0u && (!items || item_stride < sizeof(EdmpSearchItem))) {
        return;
    }
    std::vector<CatalogItemEntry> parsed;
    parsed.reserve(count);
    const auto* base = reinterpret_cast<const std::uint8_t*>(items);
    for (std::uint32_t i = 0u; i < count; ++i) {
        const auto* item =
            reinterpret_cast<const EdmpSearchItem*>(base + static_cast<std::size_t>(i) * item_stride);
        if (!ValidateAbiStruct(item)) {
            continue;
        }
        CatalogItemEntry entry{};
        entry.kind = static_cast<CatalogItemKind>(item->kind);
        entry.item_id = CopyNullableUtf8(item->item_id);
        entry.title = CopyNullableUtf8(item->title);
        entry.subtitle = CopyNullableUtf8(item->subtitle);
        entry.duration_ms = item->duration_ms;
        parsed.push_back(std::move(entry));
    }

    std::lock_guard<std::mutex> lk(state_mutex_);
    CatalogListSnapshot& target = is_search ? search_results_ : browse_results_;
    target.items = std::move(parsed);
    target.continuation_token = CopyNullableUtf8(continuation_token_utf8);
    target.request_generation = request_generation;
    ++target.generation;
}

void CAbiProviderAdapter::HandleAuthState(const EdmpAuthState* auth) {
    if (!ValidateAbiStruct(auth)) {
        return;
    }
    std::lock_guard<std::mutex> lk(state_mutex_);
    auth_state_.status = static_cast<AuthStatus>(auth->status);
    auth_state_.expires_in_sec = auth->expires_in_sec;
    auth_state_.verification_uri = CopyNullableUtf8(auth->verification_uri);
    auth_state_.user_code = CopyNullableUtf8(auth->user_code);
    auth_state_.account_label = CopyNullableUtf8(auth->account_label);
    auth_state_.error_message = CopyNullableUtf8(auth->error_message);
    ++auth_state_.generation;
}

void CAbiProviderAdapter::HandleLyrics(const EdmpLyricsPayload* lyrics) {
    if (!ValidateAbiStruct(lyrics)) {
        return;
    }
    if (lyrics->line_count > 0u &&
        (!lyrics->lines || lyrics->line_stride < sizeof(EdmpLyricLine))) {
        return;
    }
    std::vector<LyricLineEntry> parsed;
    parsed.reserve(lyrics->line_count);
    const auto* base = reinterpret_cast<const std::uint8_t*>(lyrics->lines);
    for (std::uint32_t i = 0u; i < lyrics->line_count; ++i) {
        const auto* line = reinterpret_cast<const EdmpLyricLine*>(
            base + static_cast<std::size_t>(i) * lyrics->line_stride);
        if (!ValidateAbiStruct(line)) {
            continue;
        }
        LyricLineEntry entry{};
        entry.time_ms = line->time_ms;
        entry.text_utf8 = CopyNullableUtf8(line->text_utf8);
        parsed.push_back(std::move(entry));
    }

    std::lock_guard<std::mutex> lk(state_mutex_);
    lyrics_.is_synced = (lyrics->is_synced != 0u);
    lyrics_.lines = std::move(parsed);
    lyrics_.source_attribution = CopyNullableUtf8(lyrics->source_attribution);
    lyrics_.generation =
        (lyrics->generation > lyrics_.generation) ? lyrics->generation : (lyrics_.generation + 1u);
}

void CAbiProviderAdapter::HandleArtwork(const EdmpArtworkPayload* artwork) {
    if (!ValidateAbiStruct(artwork)) {
        return;
    }
    if (artwork->data_len > 0u && !artwork->data) {
        return;
    }
    std::lock_guard<std::mutex> lk(state_mutex_);
    artwork_.format = static_cast<ArtworkFormat>(artwork->format);
    artwork_.width = artwork->width;
    artwork_.height = artwork->height;
    if (artwork->data && artwork->data_len > 0u) {
        artwork_.bytes.assign(artwork->data, artwork->data + artwork->data_len);
    } else {
        artwork_.bytes.clear();
    }
    artwork_.generation = (artwork->generation > artwork_.generation) ? artwork->generation
                                                                      : (artwork_.generation + 1u);
}

void CAbiProviderAdapter::HandleLog(std::uint32_t level, const char* message_utf8) {
    const std::string clean = SanitizeLogMessage(message_utf8);
    if (log_sink_) {
        log_sink_(level, clean);
        return;
    }
    WwiseRecon::LogLine("[provider:" + id_ + "][" + LogLevelTag(level) + "] " + clean);
}

}  // namespace edmp
