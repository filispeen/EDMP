#include "audio_ring_buffer.h"
#include "audio_source.h"
#include "audio_source_plugin.h"
#include "c_abi_provider_adapter.h"
#include "edmp/audio_ring_abi.h"
#include "edmp/provider_abi.h"
#include "media_provider.h"
#include "provider_registry.h"
#include "test_check.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <type_traits>
#include <vector>

namespace {

// Compile-time ABI layout assertions for all 15 public structs in include/edmp/provider_abi.h
#define EDMP_ASSERT_ABI_HEADER(StructType)                                                       \
    static_assert(offsetof(StructType, struct_size) == 0, #StructType " struct_size offset");    \
    static_assert(offsetof(StructType, abi_version) == 4, #StructType " abi_version offset");    \
    static_assert(std::is_standard_layout_v<StructType>, #StructType " must be standard layout")

EDMP_ASSERT_ABI_HEADER(EdmpProviderInfo);
EDMP_ASSERT_ABI_HEADER(EdmpProviderInitConfig);
EDMP_ASSERT_ABI_HEADER(EdmpSpscRingDesc);
EDMP_ASSERT_ABI_HEADER(EdmpTrackMetadata);
EDMP_ASSERT_ABI_HEADER(EdmpPlaybackState);
EDMP_ASSERT_ABI_HEADER(EdmpQueueItem);
EDMP_ASSERT_ABI_HEADER(EdmpSearchItem);
EDMP_ASSERT_ABI_HEADER(EdmpAuthState);
EDMP_ASSERT_ABI_HEADER(EdmpLyricLine);
EDMP_ASSERT_ABI_HEADER(EdmpLyricsPayload);
EDMP_ASSERT_ABI_HEADER(EdmpArtworkPayload);
EDMP_ASSERT_ABI_HEADER(EdmpSettingDesc);
EDMP_ASSERT_ABI_HEADER(EdmpCommand);
EDMP_ASSERT_ABI_HEADER(EdmpHostCallbacks);
EDMP_ASSERT_ABI_HEADER(EdmpProviderVTable);

static_assert(sizeof(EdmpPlaybackState) == 40, "EdmpPlaybackState must be 40 bytes");
static_assert(offsetof(EdmpPlaybackState, position_ms) == 8, "position_ms offset");
static_assert(offsetof(EdmpPlaybackState, duration_ms) == 16, "duration_ms offset");
static_assert(offsetof(EdmpPlaybackState, is_playing) == 24, "is_playing offset");
static_assert(offsetof(EdmpPlaybackState, repeat_mode) == 25, "repeat_mode offset");
static_assert(offsetof(EdmpPlaybackState, shuffle) == 26, "shuffle offset");
static_assert(offsetof(EdmpPlaybackState, like_status) == 27, "like_status offset");
static_assert(offsetof(EdmpPlaybackState, volume) == 28, "volume offset");
static_assert(offsetof(EdmpPlaybackState, generation) == 32, "generation offset");

static_assert(sizeof(edmp::ipc::AudioRingHeader) == 192, "AudioRingHeader must be 192 bytes");
static_assert(offsetof(edmp::ipc::AudioRingHeader, magic) == 0, "magic offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, flags) == 20, "flags offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, write_pos) == 64, "write_pos offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, producer_heartbeat_ms) == 72, "hb offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, stream_generation) == 80, "gen offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, producer_sample_rate) == 84, "rate offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, read_pos) == 128, "read_pos offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, underrun_count) == 136, "underrun offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, overrun_count) == 144, "overrun offset");

static_assert(!std::is_copy_constructible_v<edmp::OwnedSpscAudioRing>,
              "OwnedSpscAudioRing must not be copy constructible");
static_assert(!std::is_copy_assignable_v<edmp::OwnedSpscAudioRing>,
              "OwnedSpscAudioRing must not be copy assignable");

static_assert(edmp::ProviderCapabilities::SupportsSeek == EDMP_CAP_SUPPORTS_SEEK);
static_assert(edmp::ProviderCapabilities::SupportsQueueEdit == EDMP_CAP_SUPPORTS_QUEUE_EDIT);
static_assert(edmp::ProviderCapabilities::SupportsSearch == EDMP_CAP_SUPPORTS_SEARCH);
static_assert(edmp::ProviderCapabilities::SupportsLibrary == EDMP_CAP_SUPPORTS_LIBRARY);
static_assert(edmp::ProviderCapabilities::SupportsLyrics == EDMP_CAP_SUPPORTS_LYRICS);
static_assert(edmp::ProviderCapabilities::SupportsArtwork == EDMP_CAP_SUPPORTS_ARTWORK);
static_assert(edmp::ProviderCapabilities::SupportsLikes == EDMP_CAP_SUPPORTS_LIKES);
static_assert(edmp::ProviderCapabilities::SupportsSponsorBlock == EDMP_CAP_SUPPORTS_SPONSORBLOCK);
static_assert(edmp::ProviderCapabilities::SupportsEq == EDMP_CAP_SUPPORTS_EQ);
static_assert(edmp::ProviderCapabilities::SupportsOfflineCache == EDMP_CAP_SUPPORTS_OFFLINE_CACHE);
static_assert(edmp::ProviderCapabilities::SupportsConnectDevice == EDMP_CAP_SUPPORTS_CONNECT_DEVICE);

// ============================================================================
// Mock C-ABI Provider Infrastructure
// ============================================================================
struct MockProviderSharedLog {
    std::vector<std::string> events;
};

struct MockProviderInstance {
    std::string id;
    EdmpHostCallbacks cb{};
    EdmpSpscRingDesc ring{};
    bool ring_attached = false;
    bool detach_returns_timeout = false;
    bool cmd_returns_panicked = false;
    bool destroyed = false;
    std::uint32_t destroy_terminating_flag = 99u;
    MockProviderSharedLog* event_log = nullptr;
};

MockProviderSharedLog* g_mock_event_log = nullptr;
bool g_mock_a_detach_timeout = false;
bool g_mock_a_cmd_panic = false;
std::atomic<int> g_mock_destroy_terminating_count{0};
MockProviderInstance* g_last_mock_a = nullptr;
MockProviderInstance* g_last_mock_b = nullptr;

template <const char* IdStr, const char* NameStr, bool IsMockA>
struct MockVTableImpl {
    static EdmpProviderResult GetInfo(EdmpProviderInfo* out_info) {
        if (!out_info || out_info->abi_version != EDMP_PROVIDER_ABI_VERSION ||
            out_info->struct_size < sizeof(EdmpProviderInfo)) {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        out_info->id = IdStr;
        out_info->display_name = NameStr;
        out_info->version = "0.1.0-test";
        out_info->capabilities_mask =
            EDMP_CAP_SUPPORTS_SEEK | EDMP_CAP_SUPPORTS_QUEUE_EDIT | EDMP_CAP_SUPPORTS_SEARCH |
            EDMP_CAP_SUPPORTS_LIBRARY | EDMP_CAP_SUPPORTS_LYRICS | EDMP_CAP_SUPPORTS_ARTWORK |
            EDMP_CAP_SUPPORTS_LIKES;
        return EDMP_PROVIDER_OK;
    }

    static EdmpProviderResult Create(const EdmpProviderInitConfig* cfg,
                                     const EdmpHostCallbacks* callbacks,
                                     EdmpProviderHandle** out_handle) {
        if (!cfg || cfg->abi_version != EDMP_PROVIDER_ABI_VERSION ||
            cfg->struct_size < sizeof(EdmpProviderInitConfig) || !callbacks ||
            callbacks->abi_version != EDMP_PROVIDER_ABI_VERSION ||
            callbacks->struct_size < sizeof(EdmpHostCallbacks) || !out_handle) {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        auto* inst = new MockProviderInstance{};
        inst->id = IdStr;
        inst->cb = *callbacks;
        inst->event_log = g_mock_event_log;
        if constexpr (IsMockA) {
            inst->detach_returns_timeout = g_mock_a_detach_timeout;
            inst->cmd_returns_panicked = g_mock_a_cmd_panic;
            g_last_mock_a = inst;
        } else {
            g_last_mock_b = inst;
        }
        if (inst->event_log) {
            inst->event_log->events.push_back(std::string("create:") + IdStr);
        }
        *out_handle = reinterpret_cast<EdmpProviderHandle*>(inst);
        return EDMP_PROVIDER_OK;
    }

    static EdmpProviderResult AttachRing(EdmpProviderHandle* handle, const EdmpSpscRingDesc* ring) {
        if (!handle || !ring || ring->abi_version != EDMP_PROVIDER_ABI_VERSION ||
            ring->struct_size < sizeof(EdmpSpscRingDesc) || !ring->header || !ring->samples) {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        auto* inst = reinterpret_cast<MockProviderInstance*>(handle);
        inst->ring = *ring;
        inst->ring_attached = true;
        if (inst->event_log) {
            inst->event_log->events.push_back(std::string("attach:") + IdStr);
        }
        return EDMP_PROVIDER_OK;
    }

    static EdmpProviderResult DetachRing(EdmpProviderHandle* handle) {
        if (!handle) {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        auto* inst = reinterpret_cast<MockProviderInstance*>(handle);
        if (inst->event_log) {
            inst->event_log->events.push_back(std::string("detach:") + IdStr);
        }
        if (inst->detach_returns_timeout) {
            return EDMP_PROVIDER_ERR_TIMEOUT;
        }
        inst->ring_attached = false;
        inst->ring = {};
        return EDMP_PROVIDER_OK;
    }

    static EdmpProviderResult SendCommand(EdmpProviderHandle* handle, const EdmpCommand* cmd) {
        if (!handle || !cmd || cmd->abi_version != EDMP_PROVIDER_ABI_VERSION ||
            cmd->struct_size < sizeof(EdmpCommand)) {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        auto* inst = reinterpret_cast<MockProviderInstance*>(handle);
        if (inst->cmd_returns_panicked) {
            return EDMP_PROVIDER_ERR_PANICKED;
        }
        return EDMP_PROVIDER_OK;
    }

    static EdmpProviderResult EnumerateSettings(
        EdmpProviderHandle* handle,
        void (*visitor)(void* ctx, const EdmpSettingDesc* desc),
        void* ctx) {
        if (!handle || !visitor) {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        static const char* kQualities[] = {"low", "normal", "high"};
        EdmpSettingDesc s{};
        s.struct_size = sizeof(EdmpSettingDesc);
        s.abi_version = EDMP_PROVIDER_ABI_VERSION;
        s.type = EDMP_SETTING_ENUM;
        s.key = "audio_quality";
        s.label = "Audio Quality";
        s.current_value_utf8 = "high";
        s.enum_count = 3u;
        s.enum_labels = kQualities;
        visitor(ctx, &s);
        return EDMP_PROVIDER_OK;
    }

    static EdmpProviderResult Destroy(EdmpProviderHandle* handle, uint32_t process_terminating) {
        if (!handle) {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        auto* inst = reinterpret_cast<MockProviderInstance*>(handle);
        inst->destroy_terminating_flag = process_terminating;
        if (process_terminating != 0u) {
            g_mock_destroy_terminating_count.fetch_add(1, std::memory_order_relaxed);
            // Mirror Rust fast-path: no delete/free under loader lock; only atomic stop flag.
            inst->destroyed = true;
            return EDMP_PROVIDER_OK;
        }
        if (inst->event_log) {
            inst->event_log->events.push_back(std::string("destroy:") + IdStr);
        }
        delete inst;
        if constexpr (IsMockA) {
            g_last_mock_a = nullptr;
        } else {
            g_last_mock_b = nullptr;
        }
        return EDMP_PROVIDER_OK;
    }

    static const EdmpProviderVTable* Table() {
        static const EdmpProviderVTable kTable = {
            sizeof(EdmpProviderVTable),
            EDMP_PROVIDER_ABI_VERSION,
            &GetInfo,
            &Create,
            &AttachRing,
            &DetachRing,
            &SendCommand,
            &EnumerateSettings,
            &Destroy,
        };
        return &kTable;
    }
};

constexpr char kMockAId[] = "mock_a";
constexpr char kMockAName[] = "Mock Provider A";
constexpr char kMockBId[] = "mock_b";
constexpr char kMockBName[] = "Mock Provider B";
using MockA = MockVTableImpl<kMockAId, kMockAName, true>;
using MockB = MockVTableImpl<kMockBId, kMockBName, false>;

// ============================================================================
// Stage 1 Test: InProcessAudioSource + Inactive GenReset Sync
// ============================================================================
void TestInProcessAudioSourceAndInactiveGenReset() {
    edmp::InProcessAudioSource src;
    EDMP_CHECK(!src.IsOpen());
    EDMP_CHECK(!src.Open(48000u, 1000u));
    EDMP_CHECK(!src.Open(1000u, 1024u));
    EDMP_CHECK(src.Open(48000u, 4096u));
    EDMP_CHECK(src.IsOpen());

    auto ring = src.View();
    EDMP_CHECK(ring.IsValid());
    auto* hdr = ring.Header();
    EDMP_CHECK(hdr != nullptr);
    EDMP_CHECK(ring.Samples() != nullptr);

    edmp::AudioEngineSharedState shared{};
    shared.ring_header.store(hdr, std::memory_order_release);
    shared.ring_samples.store(ring.Samples(), std::memory_order_release);
    shared.volume.store(1.0f, std::memory_order_relaxed);
    shared.bus_target_gain[0].store(1.0f, std::memory_order_relaxed);
    shared.ipc_volume_controlled.store(false, std::memory_order_relaxed);
    shared.current_time_ms.store(1000u, std::memory_order_relaxed);

    edmp::EdmpSourcePlugin plugin(&shared);
    edmp::wwise::AkAudioFormat fmt{};
    fmt.uSampleRate = 48000u;
    EDMP_CHECK(plugin.Init(nullptr, nullptr, nullptr, fmt) == edmp::wwise::AK_Success);

    constexpr std::uint32_t kFrames = 256u;
    std::vector<float> out_buf(kFrames * 2u, 0.0f);
    edmp::wwise::AkAudioBuffer ab{};
    ab.pData = out_buf.data();
    ab.channelConfig.SetStandard(edmp::wwise::AK_SPEAKER_SETUP_STEREO);
    ab.uValidFrames = 0u;
    ab.uMaxFrames = static_cast<std::uint16_t>(kFrames);

    auto run_tick = [&](std::uint64_t now_ms) {
        shared.current_time_ms.store(now_ms, std::memory_order_relaxed);
        std::fill(out_buf.begin(), out_buf.end(), 0.0f);
        ab.uValidFrames = 0u;
        plugin.Execute(&ab);
    };

    std::vector<float> pcm_a(kFrames * 2u, 0.25f);
    hdr->producer_sample_rate.store(48000u, std::memory_order_relaxed);
    EDMP_CHECK(ring.PushInterleaved(pcm_a.data(), kFrames, 1000u) == kFrames);
    hdr->flags.fetch_or(edmp::ipc::kAudioFlagActive, std::memory_order_release);
    EDMP_CHECK(src.IsProducerAlive(1050u, 250u));

    run_tick(1050u);
    EDMP_CHECK(shared.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::PlayingPcm));
    EDMP_CHECK(std::fabs(out_buf[0] - 0.25f) < 1e-4f);

    hdr->flags.fetch_or(edmp::ipc::kAudioFlagPaused, std::memory_order_release);
    EDMP_CHECK(!src.IsProducerAlive(1060u, 250u));
    run_tick(1060u);
    EDMP_CHECK(shared.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::RingPaused));

    const std::uint32_t gen_before = hdr->stream_generation.load(std::memory_order_acquire);
    src.SignalStreamReset();
    EDMP_CHECK(hdr->flags.load(std::memory_order_acquire) == 0u);
    EDMP_CHECK(hdr->producer_heartbeat_ms.load(std::memory_order_acquire) == 0u);
    EDMP_CHECK(hdr->stream_generation.load(std::memory_order_acquire) == gen_before + 1u);

    run_tick(1080u);
    EDMP_CHECK(shared.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::RingInactive));

    std::vector<float> pcm_b(kFrames * 2u, 0.75f);
    hdr->producer_sample_rate.store(48000u, std::memory_order_relaxed);
    EDMP_CHECK(ring.PushInterleaved(pcm_b.data(), kFrames, 1100u) == kFrames);
    hdr->flags.fetch_or(edmp::ipc::kAudioFlagActive, std::memory_order_release);

    run_tick(1100u);
    EDMP_CHECK(shared.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::PlayingPcm));
    EDMP_CHECK(std::fabs(out_buf[0] - 0.75f) < 1e-4f);
    EDMP_CHECK(std::fabs(out_buf[kFrames] - 0.75f) < 1e-4f);

    plugin.Term(nullptr);
    src.Close();
    EDMP_CHECK(!src.IsOpen());
}

// ============================================================================
// Stage 2 Tests: Validation, Stride, Switch, Quarantine, Panic, CallbackGate, Fast-Path
// ============================================================================
void TestVTableValidationAndInvalidArgs() {
    EDMP_CHECK(edmp::CAbiProviderAdapter::Create(nullptr) == nullptr);

    EdmpProviderVTable bad_ver = *MockA::Table();
    bad_ver.abi_version = 99u;
    EDMP_CHECK(edmp::CAbiProviderAdapter::Create(&bad_ver) == nullptr);

    EdmpProviderVTable bad_size = *MockA::Table();
    bad_size.struct_size = 8u;
    EDMP_CHECK(edmp::CAbiProviderAdapter::Create(&bad_size) == nullptr);

    // Direct provider pre-fill validation check
    EdmpProviderInfo bad_info{};
    bad_info.struct_size = 4u;
    bad_info.abi_version = EDMP_PROVIDER_ABI_VERSION;
    EDMP_CHECK(MockA::Table()->get_info(&bad_info) == EDMP_PROVIDER_ERR_INVALID_ARG);
    EDMP_CHECK(MockA::Table()->get_info(nullptr) == EDMP_PROVIDER_ERR_INVALID_ARG);

    EdmpProviderInfo bad_info_ver{};
    bad_info_ver.struct_size = sizeof(EdmpProviderInfo);
    bad_info_ver.abi_version = 0u;
    EDMP_CHECK(MockA::Table()->get_info(&bad_info_ver) == EDMP_PROVIDER_ERR_INVALID_ARG);
}

void TestStrideIterationLogSanitizationAndCallbackGate() {
    g_mock_event_log = nullptr;
    g_mock_a_detach_timeout = false;
    g_mock_a_cmd_panic = false;

    std::vector<std::string> captured_logs;
    auto adapter = edmp::CAbiProviderAdapter::Create(
        MockA::Table(), [&](std::uint32_t /*level*/, std::string_view msg) {
            captured_logs.emplace_back(msg);
        });
    EDMP_CHECK(adapter != nullptr);
    EDMP_CHECK(adapter->ProviderId() == "mock_a");
    EDMP_CHECK(adapter->Initialize({}));
    EDMP_CHECK(adapter->IsConnected());

    const auto cb = adapter->HostCallbacksForTesting();
    EDMP_CHECK(cb.now_epoch_ms(cb.user_data) > 1000000000000ULL);

    // Extended stride structs (sizeof(Item) + 16)
    struct ExtendedQueueItem {
        EdmpQueueItem base;
        std::uint64_t future_a;
        std::uint64_t future_b;
    };
    ExtendedQueueItem q[2]{};
    for (int i = 0; i < 2; ++i) {
        q[i].base.struct_size = sizeof(ExtendedQueueItem);
        q[i].base.abi_version = EDMP_PROVIDER_ABI_VERSION;
        q[i].base.index = static_cast<std::uint32_t>(i);
        q[i].base.is_current = (i == 0) ? 1u : 0u;
        q[i].base.item_id = (i == 0) ? "q0" : "q1";
        q[i].base.title = (i == 0) ? "Track Zero" : "Track One";
        q[i].base.artist = "Artist";
        q[i].base.duration_ms = 180000u;
    }
    cb.on_queue(cb.user_data, &q[0].base, 2u, sizeof(ExtendedQueueItem), 5u);

    edmp::QueueSnapshot q_snap{};
    std::uint64_t q_gen = 0u;
    EDMP_CHECK(adapter->CopyQueue(q_snap, q_gen));
    EDMP_CHECK(q_gen == 5u);
    EDMP_CHECK(q_snap.items.size() == 2u);
    EDMP_CHECK(q_snap.items[1].title == "Track One");
    EDMP_CHECK(!adapter->CopyQueue(q_snap, q_gen));  // generation-gated: no copy

    struct ExtendedSearchItem {
        EdmpSearchItem base;
        std::uint64_t future_a;
        std::uint64_t future_b;
    };
    ExtendedSearchItem s[2]{};
    for (int i = 0; i < 2; ++i) {
        s[i].base.struct_size = sizeof(ExtendedSearchItem);
        s[i].base.abi_version = EDMP_PROVIDER_ABI_VERSION;
        s[i].base.kind = EDMP_ITEM_TRACK;
        s[i].base.item_id = (i == 0) ? "s0" : "s1";
        s[i].base.title = (i == 0) ? "Hit A" : "Hit B";
        s[i].base.subtitle = "Sub";
    }
    cb.on_search_results(cb.user_data, &s[0].base, 2u, sizeof(ExtendedSearchItem), "tok_s", 7u);
    cb.on_browse_results(cb.user_data, &s[0].base, 2u, sizeof(ExtendedSearchItem), "tok_b", 8u);

    edmp::CatalogListSnapshot search_snap{}, browse_snap{};
    std::uint64_t s_gen = 0u, b_gen = 0u;
    EDMP_CHECK(adapter->CopySearchResults(search_snap, s_gen));
    EDMP_CHECK(search_snap.items.size() == 2u && search_snap.items[1].title == "Hit B");
    EDMP_CHECK(search_snap.continuation_token == "tok_s" && search_snap.request_generation == 7u);
    EDMP_CHECK(adapter->CopyBrowseResults(browse_snap, b_gen));
    EDMP_CHECK(browse_snap.items.size() == 2u && browse_snap.continuation_token == "tok_b");

    struct ExtendedLyricLine {
        EdmpLyricLine base;
        std::uint64_t future_a;
        std::uint64_t future_b;
    };
    ExtendedLyricLine lines[2]{};
    for (int i = 0; i < 2; ++i) {
        lines[i].base.struct_size = sizeof(ExtendedLyricLine);
        lines[i].base.abi_version = EDMP_PROVIDER_ABI_VERSION;
        lines[i].base.time_ms = static_cast<std::uint64_t>(i * 1000);
        lines[i].base.text_utf8 = (i == 0) ? "Line 0" : "Line 1";
    }
    EdmpLyricsPayload lp{};
    lp.struct_size = sizeof(EdmpLyricsPayload);
    lp.abi_version = EDMP_PROVIDER_ABI_VERSION;
    lp.is_synced = 1u;
    lp.line_count = 2u;
    lp.line_stride = sizeof(ExtendedLyricLine);
    lp.lines = &lines[0].base;
    lp.source_attribution = "LRCLIB";
    lp.generation = 3u;
    cb.on_lyrics(cb.user_data, &lp);

    edmp::LyricsSnapshot l_snap{};
    std::uint64_t l_gen = 0u;
    EDMP_CHECK(adapter->CopyLyrics(l_snap, l_gen));
    EDMP_CHECK(l_snap.lines.size() == 2u && l_snap.lines[1].text_utf8 == "Line 1");

    // Log sanitization: > 512 bytes + CR/LF stripped
    std::string long_msg(600u, 'A');
    long_msg[10] = '\n';
    long_msg[11] = '\r';
    cb.on_log(cb.user_data, EDMP_LOG_INFO, long_msg.c_str());
    EDMP_CHECK(captured_logs.size() == 1u);
    EDMP_CHECK(captured_logs[0].size() == 512u);
    EDMP_CHECK(captured_logs[0].find('\n') == std::string::npos);
    EDMP_CHECK(captured_logs[0].find('\r') == std::string::npos);

    // Settings enumeration
    std::vector<edmp::ProviderSettingDesc> settings;
    std::uint64_t set_gen = 0u;
    EDMP_CHECK(adapter->CopySettingsSchema(settings, set_gen));
    EDMP_CHECK(settings.size() == 1u && settings[0].key == "audio_quality");
    EDMP_CHECK(settings[0].enum_labels.size() == 3u);

    // Shutdown + late callback after destroy(h, 0) via immortal CallbackGate (zero UAF)
    adapter->Shutdown(/*process_terminating=*/false);
    EDMP_CHECK(!adapter->IsConnected());
    EDMP_CHECK(adapter->SendCommandRaw(edmp::MakeEdmpCommand(EDMP_CMD_PLAY)) ==
               EDMP_PROVIDER_ERR_SHUTTING_DOWN);

    adapter.reset();  // destroy CAbiProviderAdapter completely!
    // Detached thread firing callback on immortal CallbackGate must be a safe no-op:
    cb.on_log(cb.user_data, EDMP_LOG_WARN, "late message after adapter destroyed");
    EDMP_CHECK(captured_logs.size() == 1u);
}

void TestProviderSwitchAndExecutePlayback() {
    MockProviderSharedLog log{};
    g_mock_event_log = &log;
    g_mock_a_detach_timeout = false;
    g_mock_a_cmd_panic = false;

    edmp::AudioEngineSharedState shared{};
    shared.volume.store(1.0f, std::memory_order_relaxed);
    shared.bus_target_gain[0].store(1.0f, std::memory_order_relaxed);
    shared.ipc_volume_controlled.store(false, std::memory_order_relaxed);

    edmp::ProviderRegistry reg;
    reg.SetSwapRingCallback([&](edmp::IAudioSource* src) {
        if (src && src->IsOpen()) {
            auto v = src->View();
            shared.ring_samples.store(v.Samples(), std::memory_order_release);
            shared.ring_header.store(v.Header(), std::memory_order_release);
        } else {
            shared.ring_header.store(nullptr, std::memory_order_release);
            shared.ring_samples.store(nullptr, std::memory_order_release);
        }
    });

    EDMP_CHECK(reg.RegisterProvider(edmp::CAbiProviderAdapter::Create(MockA::Table())));
    EDMP_CHECK(reg.RegisterProvider(edmp::CAbiProviderAdapter::Create(MockB::Table())));
    EDMP_CHECK(reg.InitializeAllSync({}, "mock_a"));
    EDMP_CHECK(reg.ActiveProvider() != nullptr && reg.ActiveProvider()->ProviderId() == "mock_a");
    EDMP_CHECK(g_last_mock_a != nullptr && g_last_mock_a->ring_attached);

    edmp::EdmpSourcePlugin plugin(&shared);
    edmp::wwise::AkAudioFormat fmt{};
    fmt.uSampleRate = 48000u;
    EDMP_CHECK(plugin.Init(nullptr, nullptr, nullptr, fmt) == edmp::wwise::AK_Success);

    constexpr std::uint32_t kFrames = 256u;
    std::vector<float> out_buf(kFrames * 2u, 0.0f);
    edmp::wwise::AkAudioBuffer ab{};
    ab.pData = out_buf.data();
    ab.channelConfig.SetStandard(edmp::wwise::AK_SPEAKER_SETUP_STEREO);
    ab.uMaxFrames = static_cast<std::uint16_t>(kFrames);

    // MockA pushes 0.4f
    edmp::SpscAudioRingView ring_a(
        static_cast<edmp::ipc::AudioRingHeader*>(g_last_mock_a->ring.header),
        g_last_mock_a->ring.samples);
    std::vector<float> pcm_a(kFrames * 2u, 0.4f);
    ring_a.PushInterleaved(pcm_a.data(), kFrames, 2000u);
    ring_a.Header()->flags.fetch_or(edmp::ipc::kAudioFlagActive, std::memory_order_release);

    shared.current_time_ms.store(2010u, std::memory_order_relaxed);
    plugin.Execute(&ab);
    EDMP_CHECK(std::fabs(out_buf[0] - 0.4f) < 1e-4f);

    // Switch MockA -> MockB
    EDMP_CHECK(reg.SwitchProviderSync("mock_b"));
    EDMP_CHECK(reg.ActiveProvider()->ProviderId() == "mock_b");
    EDMP_CHECK(reg.QuarantinedRingCount() == 0u);

    // Verify strict ordering: detach:mock_a happened BEFORE attach:mock_b
    auto it_det = std::find(log.events.begin(), log.events.end(), "detach:mock_a");
    auto it_att = std::find(log.events.begin(), log.events.end(), "attach:mock_b");
    EDMP_CHECK(it_det != log.events.end() && it_att != log.events.end() && it_det < it_att);

    // Inactive tick syncs stream_generation
    shared.current_time_ms.store(2030u, std::memory_order_relaxed);
    plugin.Execute(&ab);
    EDMP_CHECK(shared.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::RingInactive));

    // MockB pushes 0.6f on the same ring without restarting Wwise voice
    edmp::SpscAudioRingView ring_b(
        static_cast<edmp::ipc::AudioRingHeader*>(g_last_mock_b->ring.header),
        g_last_mock_b->ring.samples);
    std::vector<float> pcm_b(kFrames * 2u, 0.6f);
    ring_b.PushInterleaved(pcm_b.data(), kFrames, 2050u);
    ring_b.Header()->flags.fetch_or(edmp::ipc::kAudioFlagActive, std::memory_order_release);

    shared.current_time_ms.store(2060u, std::memory_order_relaxed);
    plugin.Execute(&ab);
    EDMP_CHECK(shared.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::PlayingPcm));
    EDMP_CHECK(std::fabs(out_buf[0] - 0.6f) < 1e-4f);

    plugin.Term(nullptr);
    reg.ShutdownAll(/*process_terminating=*/false);
    g_mock_event_log = nullptr;
}

void TestDetachTimeoutQuarantinePanicAndFastPathShutdown() {
    g_mock_event_log = nullptr;
    g_mock_a_detach_timeout = true;
    g_mock_a_cmd_panic = true;

    edmp::ProviderRegistry reg;
    int swap_count = 0;
    edmp::IAudioSource* last_swapped = nullptr;
    reg.SetSwapRingCallback([&](edmp::IAudioSource* src) {
        ++swap_count;
        last_swapped = src;
    });

    EDMP_CHECK(reg.RegisterProvider(edmp::CAbiProviderAdapter::Create(MockA::Table())));
    EDMP_CHECK(reg.RegisterProvider(edmp::CAbiProviderAdapter::Create(MockB::Table())));
    EDMP_CHECK(reg.InitializeAllSync({}, "mock_a"));

    // Verify EDMP_PROVIDER_ERR_PANICKED marks adapter unhealthy without crashing
    auto* active_a = reg.ActiveProvider();
    EDMP_CHECK(!active_a->SendCommand(edmp::MakeEdmpCommand(EDMP_CMD_PLAY)));
    EDMP_CHECK(!active_a->IsConnected());

    const void* old_hdr = g_last_mock_a->ring.header;
    EDMP_CHECK(reg.SwitchProviderSync("mock_b"));
    // Old ring MUST be quarantined and a brand-new ring allocated for MockB
    EDMP_CHECK(reg.QuarantinedRingCount() == 1u);
    EDMP_CHECK(g_last_mock_b->ring.header != old_hdr);
    EDMP_CHECK(swap_count >= 2);
    EDMP_CHECK(last_swapped == reg.ActiveAudioSource());

    // Test lock-free DLL_PROCESS_DETACH fast-path (ShutdownAll(true))
    g_mock_destroy_terminating_count.store(0, std::memory_order_relaxed);
    reg.ShutdownAll(/*process_terminating=*/true);
    EDMP_CHECK(g_mock_destroy_terminating_count.load(std::memory_order_relaxed) == 2);

    g_mock_a_detach_timeout = false;
    g_mock_a_cmd_panic = false;
}

}  // namespace


#ifdef EDMP_HAS_PROVIDER_YTM
void TestEmbeddedYtmStaticlibSmoke() {
    const EdmpProviderVTable* vt = edmp_provider_ytm_get_vtable();
    EDMP_CHECK(vt != nullptr);
    auto adapter = edmp::CAbiProviderAdapter::Create(vt);
    EDMP_CHECK(adapter != nullptr);
    EDMP_CHECK(adapter->ProviderId() == "ytm");
    EDMP_CHECK((adapter->Capabilities() & EDMP_CAP_SUPPORTS_SEARCH) != 0u);
    EDMP_CHECK((adapter->Capabilities() & EDMP_CAP_SUPPORTS_SPONSORBLOCK) != 0u);

    edmp::ProviderInitConfig cfg{};
    cfg.data_dir_utf8 = "/tmp/edmp_ytm_cpp_smoke";
    cfg.locale_utf8 = "en-US";
    EDMP_CHECK(adapter->Initialize(cfg));

    std::vector<edmp::ProviderSettingDesc> settings;
    std::uint64_t sgen = 0u;
    EDMP_CHECK(adapter->CopySettingsSchema(settings, sgen));
    EDMP_CHECK(settings.size() >= 4u);

    edmp::InProcessAudioSource ring;
    EDMP_CHECK(ring.Open(48000u, 256u));
    const auto view = ring.View();
    EdmpSpscRingDesc desc{};
    desc.struct_size = static_cast<std::uint32_t>(sizeof(EdmpSpscRingDesc));
    desc.abi_version = EDMP_PROVIDER_ABI_VERSION;
    desc.header = view.Header();
    desc.samples = view.Samples();
    desc.capacity_frames = view.CapacityFrames();
    desc.channels = 2u;
    desc.initial_sample_rate = 48000u;
    EDMP_CHECK(adapter->AttachAudioRing(desc) == EDMP_PROVIDER_OK);
    EDMP_CHECK(adapter->DetachAudioRing() == EDMP_PROVIDER_OK);
    adapter->Shutdown(false);
}
#endif

int main() {
    TestInProcessAudioSourceAndInactiveGenReset();
    TestVTableValidationAndInvalidArgs();
    TestStrideIterationLogSanitizationAndCallbackGate();
    TestProviderSwitchAndExecutePlayback();
    TestDetachTimeoutQuarantinePanicAndFastPathShutdown();
#ifdef EDMP_HAS_PROVIDER_YTM
    TestEmbeddedYtmStaticlibSmoke();
#endif
    std::cout << "[PASS] Stage 13 (Phase 5.1): C-ABI v1, CAbiProviderAdapter & ProviderRegistry\n";
    return 0;
}
