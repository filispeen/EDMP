#include "config.h"
#include "wwise_api.h"
#include "wwise_bank_builder.h"
#include "wwise_recon.h"

#include "test_check.h"
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_set>
#include <vector>

#ifndef EDMP_BASELINE_PATH
#define EDMP_BASELINE_PATH "docs/wwise_exports_baseline.txt"
#endif

namespace {

void TestIniParser() {
    const edmp::Config defaults{};
    EDMP_CHECK(!defaults.recon_enabled);
    EDMP_CHECK(!defaults.recon_verbose_hooks);
    EDMP_CHECK(defaults.max_log_size_mb == 4u);

    const char* sample = R"(
        # Comment line
        [General]
        recon_enabled = true
        recon_verbose_hooks = true
        log_path = custom_recon.log ; inline comment
        recon_dedup_window_ms = 2500
        max_log_size_mb = 250
        debug_test_tone = 1
        volume = 1.5

        [Routing]
        mode = cockpit
        bank_generator_version = 135
        cockpit_bus_id = 0x1234ABCD
        galnet_bus_id = 424242
        music_bus_id = 0xDEADBEEF
        cockpit_game_object_id = 0x0000000100000042
        auto_env_reverb = false
        auto_env_reverb_scale = 0.45

        [IPC]
        enabled = false
        disconnect_timeout_ms = 10
    )";

    const edmp::Config cfg = edmp::ParseConfigString(sample);
    EDMP_CHECK(cfg.recon_enabled == true);
    EDMP_CHECK(cfg.recon_verbose_hooks == true);
    EDMP_CHECK(cfg.log_path == "custom_recon.log");
    EDMP_CHECK(cfg.recon_dedup_window_ms == 2500u);
    EDMP_CHECK(cfg.max_log_size_mb == 100u);  // clamped to [1, 100]
    EDMP_CHECK(cfg.debug_test_tone == true);
    EDMP_CHECK(cfg.volume == 1.0f);  // clamped to [0, 1]

    EDMP_CHECK(cfg.routing_mode == edmp::RoutingMode::Cockpit);
    EDMP_CHECK(cfg.bank_generator_version == 135u);
    EDMP_CHECK(cfg.cockpit_bus_id == 0x1234ABCDu);
    EDMP_CHECK(cfg.galnet_bus_id == 424242u);
    EDMP_CHECK(cfg.music_bus_id == 0xDEADBEEFu);
    EDMP_CHECK(cfg.cockpit_game_object_id == 0x0000000100000042ULL);
    EDMP_CHECK(cfg.auto_env_reverb == false);
    EDMP_CHECK(cfg.auto_env_reverb_scale > 0.44f && cfg.auto_env_reverb_scale < 0.46f);

    EDMP_CHECK(edmp::ParseRoutingMode("radio_atc") == edmp::RoutingMode::RadioAtc);
    EDMP_CHECK(edmp::ParseRoutingMode("atc") == edmp::RoutingMode::RadioAtc);
    EDMP_CHECK(edmp::ParseRoutingMode("audio_logs") == edmp::RoutingMode::AudioLogs);
    EDMP_CHECK(edmp::ParseRoutingMode("station_pa") == edmp::RoutingMode::StationPa);
    EDMP_CHECK(edmp::ParseRoutingMode("suit_helmet") == edmp::RoutingMode::SuitHelmet);
    EDMP_CHECK(std::string(edmp::RoutingModeToString(edmp::RoutingMode::RadioAtc)) == "radio_atc");
    EDMP_CHECK(std::string(edmp::RoutingModeToString(edmp::RoutingMode::AudioLogs)) == "audio_logs");
    EDMP_CHECK(std::string(edmp::RoutingModeToString(edmp::RoutingMode::StationPa)) == "station_pa");
    EDMP_CHECK(std::string(edmp::RoutingModeToString(edmp::RoutingMode::SuitHelmet)) == "suit_helmet");

    EDMP_CHECK(cfg.ipc_enabled == false);
    EDMP_CHECK(cfg.disconnect_timeout_ms == 50u);  // clamped to [50, 5000]
}

void TestExportsAgainstBaseline() {
    std::ifstream ifs(EDMP_BASELINE_PATH);
    EDMP_CHECK(ifs.is_open() && "Failed to open docs/wwise_exports_baseline.txt");

    std::unordered_set<std::string> baseline;
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            baseline.insert(line);
        }
    }
    EDMP_CHECK(baseline.size() >= 200u);

    for (const auto& desc : edmp::WwiseApi::Descriptors()) {
        if (baseline.find(desc.mangled_name) == baseline.end()) {
            std::cerr << "Missing from baseline: " << desc.logical_name << " -> "
                      << desc.mangled_name << "\n";
            std::abort();
        }
    }

    // Verify full resolution succeeds against baseline
    auto baseline_resolver = [](const char* name, void* ctx) -> void* {
        const auto* set = static_cast<const std::unordered_set<std::string>*>(ctx);
        if (set->find(name) != set->end()) {
            return reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1000));
        }
        return nullptr;
    };

    edmp::WwiseApi api{};
    const auto ok_res = api.ResolveWith(baseline_resolver, &baseline);
    EDMP_CHECK(ok_res.ok);
    EDMP_CHECK(ok_res.missing_required.empty());
    EDMP_CHECK(ok_res.missing_optional.empty());

    // Verify fail-open when a required export is absent
    baseline.erase("?PlaySourcePlugin@SoundEngine@AK@@YAKKK_K@Z");
    edmp::WwiseApi api_missing{};
    const auto fail_res = api_missing.ResolveWith(baseline_resolver, &baseline);
    EDMP_CHECK(!fail_res.ok);
    EDMP_CHECK(fail_res.missing_required.size() == 1u);
    EDMP_CHECK(fail_res.missing_required[0] == "?PlaySourcePlugin@SoundEngine@AK@@YAKKK_K@Z");

    // Verify ResolveWith(nullptr) clears previously populated function pointers
    const auto null_res = api.ResolveWith(nullptr, nullptr);
    EDMP_CHECK(!null_res.ok);
    EDMP_CHECK(api.IsInitialized == nullptr);
    EDMP_CHECK(api.PlaySourcePlugin == nullptr);
}

void TestReconDeduplicator() {
    edmp::ReconDeduplicator dedup(1000, 16);
    const edmp::ReconKey k1{1, 0xAA, 0, 0x10};
    const edmp::ReconKey k2{1, 0xBB, 0, 0x10};

    auto d0 = dedup.Check(k1, 100);
    EDMP_CHECK(d0.should_log && d0.suppressed_before_this == 0);

    // Same key inside window -> suppressed
    auto d1 = dedup.Check(k1, 200);
    EDMP_CHECK(!d1.should_log);
    auto d2 = dedup.Check(k1, 900);
    EDMP_CHECK(!d2.should_log);

    // Distinct key -> logged immediately
    auto d_other = dedup.Check(k2, 300);
    EDMP_CHECK(d_other.should_log && d_other.suppressed_before_this == 0);

    // Window expired for k1 -> logged with suppressed count == 2
    auto d3 = dedup.Check(k1, 1100);
    EDMP_CHECK(d3.should_log && d3.suppressed_before_this == 2);
}

void TestBkhdParser() {
    const std::uint8_t valid_bkhd[16] = {
        'B', 'K', 'H', 'D',
        0x14, 0x00, 0x00, 0x00,  // chunk_size = 20
        0x87, 0x00, 0x00, 0x00,  // bank_generator_version = 135
        0x78, 0x56, 0x34, 0x12,  // bank_id = 0x12345678
    };
    const auto parsed = edmp::ParseBkhdHeader(valid_bkhd, sizeof(valid_bkhd));
    EDMP_CHECK(parsed.has_value());
    EDMP_CHECK(parsed->chunk_size == 20u);
    EDMP_CHECK(parsed->bank_generator_version == 135u);
    EDMP_CHECK(parsed->bank_id == 0x12345678u);

    // Truncated, invalid magic, or implausibly small chunk_size (< 8)
    EDMP_CHECK(!edmp::ParseBkhdHeader(valid_bkhd, 12u).has_value());
    const std::uint8_t bad_magic[16] = {'H', 'I', 'R', 'C'};
    EDMP_CHECK(!edmp::ParseBkhdHeader(bad_magic, sizeof(bad_magic)).has_value());
    const std::uint8_t tiny_chunk[16] = {'B', 'K', 'H', 'D', 0x04, 0x00, 0x00, 0x00,
                                         0x87, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00};
    EDMP_CHECK(!edmp::ParseBkhdHeader(tiny_chunk, sizeof(tiny_chunk)).has_value());

    // Disk .bnk BKHD parsing (valid, truncated, corrupt, missing) + directory scan
    const auto tmp_dir = std::filesystem::temp_directory_path() / "edmp_stage4_bkhd_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir / "nested", ec);

    const auto missing_path = tmp_dir / "does_not_exist.bnk";
    EDMP_CHECK(!edmp::ParseBkhdFile(missing_path).has_value());

    const auto trunc_path = tmp_dir / "truncated.bnk";
    {
        std::ofstream ofs(trunc_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(valid_bkhd), 10);
    }
    EDMP_CHECK(!edmp::ParseBkhdFile(trunc_path).has_value());

    const auto corrupt_path = tmp_dir / "corrupt.bnk";
    {
        std::ofstream ofs(corrupt_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(bad_magic), sizeof(bad_magic));
    }
    EDMP_CHECK(!edmp::ParseBkhdFile(corrupt_path).has_value());

    const auto valid_path = tmp_dir / "nested" / "init.bnk";
    {
        std::ofstream ofs(valid_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(valid_bkhd), sizeof(valid_bkhd));
    }
    const auto file_parsed = edmp::ParseBkhdFile(valid_path);
    EDMP_CHECK(file_parsed.has_value());
    EDMP_CHECK(file_parsed->bank_generator_version == 135u);
    EDMP_CHECK(file_parsed->bank_id == 0x12345678u);

    const auto scanned = edmp::ScanDirectoryForBkhdVersion(tmp_dir, 16u);
    EDMP_CHECK(scanned.has_value());
    EDMP_CHECK(scanned->header.bank_generator_version == 135u);

    // Verify new [Routing] aux_send_* config keys
    const auto aux_cfg = edmp::ParseConfigString(
        "[Routing]\naux_send_enabled = true\naux_bus_id = 0x31e1f146\naux_send_gain = 0.75\n");
    EDMP_CHECK(aux_cfg.aux_send_enabled);
    EDMP_CHECK(aux_cfg.aux_bus_id == 0x31e1f146u);
    EDMP_CHECK(aux_cfg.aux_send_gain > 0.74f && aux_cfg.aux_send_gain < 0.76f);

    std::filesystem::remove_all(tmp_dir, ec);
}

void TestParseBankBusEntriesAndCapturedVersion() {
    auto push_u32 = [](std::vector<std::uint8_t>& out, std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
    };

    std::vector<std::uint8_t> bank;
    // BKHD chunk (20 bytes)
    bank.insert(bank.end(), {'B', 'K', 'H', 'D'});
    push_u32(bank, 20u);
    push_u32(bank, 135u);
    push_u32(bank, 0x11112222u);
    push_u32(bank, 0u);
    push_u32(bank, 0u);
    push_u32(bank, 0u);

    // HIRC chunk with 4 objects: CAkActorMixer(0x07), CAkBus(0x08), CAkBus(0x08), CAkAuxBus(0x12)
    std::vector<std::uint8_t> hirc;
    push_u32(hirc, 4u);

    // 1) CAkActorMixer (0x07 - ignored by ParseBankBusEntries)
    hirc.push_back(0x07u);
    push_u32(hirc, 8u);
    push_u32(hirc, 0xAAAAAAAAu);
    push_u32(hirc, 0xBBBBBBBBu);

    // 2) Master Bus (0x08) containing Canopy & Vacuum state/RTPC IDs
    hirc.push_back(0x08u);
    push_u32(hirc, 16u);
    push_u32(hirc, 0x8E9EFDA3u);
    push_u32(hirc, 0u);
    push_u32(hirc, 0xBCF9566Fu);  // cockpit_atmosphere
    push_u32(hirc, 0x66ED1701u);  // inside_vacuum

    // 3) Child Bus (0x08)
    hirc.push_back(0x08u);
    push_u32(hirc, 8u);
    push_u32(hirc, 0x11223344u);
    push_u32(hirc, 0x8E9EFDA3u);

    // 4) AuxBus (0x12)
    hirc.push_back(0x12u);
    push_u32(hirc, 8u);
    push_u32(hirc, 0x31E1F146u);
    push_u32(hirc, 0x8E9EFDA3u);

    bank.insert(bank.end(), {'H', 'I', 'R', 'C'});
    push_u32(bank, static_cast<std::uint32_t>(hirc.size()));
    bank.insert(bank.end(), hirc.begin(), hirc.end());

    const auto buses = edmp::ParseBankBusEntries(bank.data(), static_cast<std::uint32_t>(bank.size()));
    EDMP_CHECK(buses.size() == 3u);
    EDMP_CHECK(buses[0].hirc_type == 0x08u && buses[0].bus_id == 0x8E9EFDA3u && buses[0].parent_bus_id == 0u);
    EDMP_CHECK(buses[0].payload_size == 16u);
    EDMP_CHECK((buses[0].tag_flags & edmp::kBusTagCanopy) != 0u);
    EDMP_CHECK((buses[0].tag_flags & edmp::kBusTagVacuum) != 0u);
    EDMP_CHECK((buses[0].tag_flags & edmp::kBusTagHelmet) == 0u);
    EDMP_CHECK(buses[1].hirc_type == 0x08u && buses[1].bus_id == 0x11223344u && buses[1].parent_bus_id == 0x8E9EFDA3u);
    EDMP_CHECK(buses[2].hirc_type == 0x12u && buses[2].bus_id == 0x31E1F146u && buses[2].parent_bus_id == 0x8E9EFDA3u);

    EDMP_CHECK(edmp::ParseBankBusEntries(nullptr, 100u).empty());
    EDMP_CHECK(edmp::ParseBankBusEntries(bank.data(), 10u).empty());

    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    EDMP_CHECK(edmp::WwiseRecon::CapturedBankGeneratorVersion() == 0u);
    edmp::WwiseRecon::RecordCapturedBankGeneratorVersion(0u);
    EDMP_CHECK(edmp::WwiseRecon::CapturedBankGeneratorVersion() == 0u);
    edmp::WwiseRecon::RecordCapturedBankGeneratorVersion(135u);
    EDMP_CHECK(edmp::WwiseRecon::CapturedBankGeneratorVersion() == 135u);
    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    EDMP_CHECK(edmp::WwiseRecon::CapturedBankGeneratorVersion() == 0u);

    edmp::WwiseRecon::ResetCapturedBusIds();
    EDMP_CHECK(!edmp::WwiseRecon::HasCapturedBusId(0xEDF036D6u));
    edmp::WwiseRecon::RecordCapturedBusId(0u);
    EDMP_CHECK(!edmp::WwiseRecon::HasCapturedBusId(0u));
    edmp::WwiseRecon::RecordCapturedBusId(0xEDF036D6u);
    EDMP_CHECK(edmp::WwiseRecon::HasCapturedBusId(0xEDF036D6u));
    EDMP_CHECK(!edmp::WwiseRecon::HasCapturedBusId(0x12345678u));
    edmp::WwiseRecon::ResetCapturedBusIds();
    EDMP_CHECK(!edmp::WwiseRecon::HasCapturedBusId(0xEDF036D6u));

    // Env AuxSend capture ignores EDMP own gameObj and zero-gain slots, retains active sends
    edmp::WwiseRecon::ResetCapturedEnvAuxState();
    edmp::wwise::AkAuxSendValue own_send{1u, 0x31E1F146u, 0.8f};
    edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x45444D5000000001ULL, &own_send, 1u, 100u);
    edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x45444D5000000004ULL, &own_send, 1u, 100u);
    edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x45444D5000000008ULL, &own_send, 1u, 100u);
    EDMP_CHECK(edmp::WwiseRecon::CapturedEnvAuxState().count == 0u);

    edmp::wwise::AkAuxSendValue mixed_sends[2]{
        {1u, 0x3A912ABCu, 0.0f},
        {1u, 0x78BE7A6Bu, 0.52f},
    };
    edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x216E8EE80C0ULL, mixed_sends, 2u, 250u);
    const auto captured_env = edmp::WwiseRecon::CapturedEnvAuxState();
    EDMP_CHECK(captured_env.count == 1u);
    EDMP_CHECK(captured_env.sends[0].aux_bus_id == 0x78BE7A6Bu);
    EDMP_CHECK(captured_env.sends[0].gain > 0.51f && captured_env.sends[0].gain < 0.53f);
    EDMP_CHECK(captured_env.updated_ms == 250u);

    // Zero-only clears sent by game objects do not wipe the active environment preset immediately
    edmp::wwise::AkAuxSendValue zero_send{1u, 0x3A912ABCu, 0.0f};
    edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x216E8EE80C0ULL, &zero_send, 1u, 300u);
    EDMP_CHECK(edmp::WwiseRecon::CapturedEnvAuxState().count == 1u);

    // Multi-bus station blend on a single emitter preserves simultaneous buses
    edmp::WwiseRecon::ResetCapturedEnvAuxState();
    edmp::WwiseRecon::ResetCapturedEmitterPositions();
    edmp::WwiseRecon::ResetCapturedListenerTransform();
    edmp::wwise::AkAuxSendValue station_blend[2]{
        {1u, 0x78BE7A6Bu, 0.60f},
        {1u, 0x53E0172Fu, 0.40f},
    };
    edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x216E8EE80C0ULL, station_blend, 2u, 305u);
    const auto blended = edmp::WwiseRecon::CapturedEnvAuxState();
    EDMP_CHECK(blended.count == 2u);
    EDMP_CHECK(blended.sends[0].aux_bus_id == 0x78BE7A6Bu);
    EDMP_CHECK(std::fabs(blended.sends[0].gain - 0.60f) < 0.01f);
    EDMP_CHECK(blended.sends[1].aux_bus_id == 0x53E0172Fu);
    EDMP_CHECK(std::fabs(blended.sends[1].gain - 0.40f) < 0.01f);

    // Per-GameObject deduplication: 1 spammy emitter does not outweigh 2 distinct emitters
    edmp::WwiseRecon::ResetCapturedEnvAuxState();
    for (int i = 0; i < 10; ++i) {
        edmp::wwise::AkAuxSendValue spam{1u, 0x64F359CCu, 1.0f};
        edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x216E8EE80C1ULL, &spam, 1u, 310u + i);
    }
    edmp::wwise::AkAuxSendValue room_a{1u, 0x78BE7A6Bu, 1.0f};
    edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x216E8EE80C2ULL, &room_a, 1u, 320u);
    edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x216E8EE80C3ULL, &room_a, 1u, 321u);
    const auto deduped = edmp::WwiseRecon::CapturedEnvAuxState();
    EDMP_CHECK(deduped.count == 2u);
    EDMP_CHECK(deduped.sends[0].aux_bus_id == 0x78BE7A6Bu);
    EDMP_CHECK(deduped.sends[0].gain > deduped.sends[1].gain);

    // Listener-proximity weighting: nearby emitter dominates cluster of distant emitters
    edmp::WwiseRecon::ResetCapturedEnvAuxState();
    edmp::WwiseRecon::ResetCapturedEmitterPositions();
    edmp::wwise::AkTransform listener_tf{};
    listener_tf.position = {0.0f, 0.0f, 0.0f};
    edmp::WwiseRecon::RecordCapturedListenerTransform(1u, listener_tf, 325u);

    edmp::wwise::AkAuxSendValue near_send{1u, 0x53E0172Fu, 1.0f};
    edmp::WwiseRecon::RecordCapturedEmitterPosition(0x3001ULL, {2.0f, 0.0f, 0.0f}, 325u);
    edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x3001ULL, &near_send, 1u, 325u);

    edmp::wwise::AkAuxSendValue far_send{1u, 0x64F359CCu, 1.0f};
    for (int i = 0; i < 4; ++i) {
        const auto go = static_cast<edmp::wwise::AkGameObjectID>(0x4000ULL + i);
        edmp::WwiseRecon::RecordCapturedEmitterPosition(go, {80.0f, 0.0f, 0.0f}, 325u);
        edmp::WwiseRecon::RecordCapturedEnvAuxSends(go, &far_send, 1u, 325u);
    }
    const auto prox = edmp::WwiseRecon::CapturedEnvAuxState();
    EDMP_CHECK(prox.count >= 1u);
    EDMP_CHECK(prox.sends[0].aux_bus_id == 0x53E0172Fu);

    // Advance past 2000ms window with a new room
    edmp::wwise::AkAuxSendValue next_room{1u, 0x31E1F146u, 0.40f};
    edmp::WwiseRecon::RecordCapturedEnvAuxSends(0x216E8EE80C4ULL, &next_room, 1u, 2500u);
    const auto expired_prev = edmp::WwiseRecon::CapturedEnvAuxState();
    EDMP_CHECK(expired_prev.count == 1u);
    EDMP_CHECK(expired_prev.sends[0].aux_bus_id == 0x31E1F146u);

    edmp::WwiseRecon::ResetCapturedListenerTransform();
    edmp::WwiseRecon::ResetCapturedEmitterPositions();
    edmp::WwiseRecon::ResetCapturedEnvAuxState();
    EDMP_CHECK(edmp::WwiseRecon::CapturedEnvAuxState().count == 0u);
}

void TestIniRoundTripAndSave() {
    edmp::Config original{};
    original.recon_enabled = true;
    original.recon_verbose_hooks = true;
    original.log_path = "edmp_recon.log";
    original.recon_dedup_window_ms = 1500u;
    original.max_log_size_mb = 12u;
    original.debug_test_tone = true;
    original.volume = 0.625f;
    original.routing_mode = edmp::RoutingMode::RadioAtc;
    original.bank_generator_version = 135u;
    original.cockpit_bus_id = 0x80C77EB0u;
    original.galnet_bus_id = 0xD4FC004Au;
    original.music_bus_id = 0xEDF036D6u;
    original.auto_env_reverb = false;
    original.auto_env_reverb_scale = 0.33f;
    original.aux_send_enabled = true;
    original.aux_bus_id = 0x78BE7A6Bu;
    original.aux_send_gain = 0.42f;
    original.vacuum_filter_enabled = false;
    original.covas_ducking_enabled = true;
    original.covas_ducking_gain = 0.35f;
    original.covas_ducking_hold_ms = 2400u;
    original.spatial_3d_enabled = true;
    original.emitter_offset_x = -0.45f;
    original.emitter_offset_y = 0.30f;
    original.emitter_offset_z = 0.95f;
    original.ipc_enabled = true;
    original.disconnect_timeout_ms = 400u;

    const std::string ini_text = edmp::SerializeConfig(original);
    const edmp::Config reparsed = edmp::ParseConfigString(ini_text);
    EDMP_CHECK(reparsed.recon_enabled == original.recon_enabled);
    EDMP_CHECK(reparsed.recon_verbose_hooks == original.recon_verbose_hooks);
    EDMP_CHECK(reparsed.max_log_size_mb == original.max_log_size_mb);
    EDMP_CHECK(reparsed.log_path == original.log_path);
    EDMP_CHECK(std::fabs(reparsed.volume - original.volume) < 0.002f);
    EDMP_CHECK(reparsed.routing_mode == original.routing_mode);
    EDMP_CHECK(reparsed.bank_generator_version == 135u);
    EDMP_CHECK(reparsed.auto_env_reverb == false);
    EDMP_CHECK(std::fabs(reparsed.auto_env_reverb_scale - 0.33f) < 0.002f);
    EDMP_CHECK(reparsed.aux_send_enabled == true);
    EDMP_CHECK(reparsed.aux_bus_id == 0x78BE7A6Bu);
    EDMP_CHECK(reparsed.vacuum_filter_enabled == false);
    EDMP_CHECK(reparsed.covas_ducking_enabled == true);
    EDMP_CHECK(std::fabs(reparsed.covas_ducking_gain - 0.35f) < 0.002f);
    EDMP_CHECK(reparsed.covas_ducking_hold_ms == 2400u);
    EDMP_CHECK(reparsed.spatial_3d_enabled == true);
    EDMP_CHECK(std::fabs(reparsed.emitter_offset_x + 0.45f) < 0.002f);
    EDMP_CHECK(std::fabs(reparsed.emitter_offset_y - 0.30f) < 0.002f);
    EDMP_CHECK(std::fabs(reparsed.emitter_offset_z - 0.95f) < 0.002f);
    EDMP_CHECK(reparsed.disconnect_timeout_ms == 400u);

    const auto tmp_dir = std::filesystem::temp_directory_path() / "edmp_stage1_save_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    const auto ini_path = tmp_dir / "edmp.ini";
    EDMP_CHECK(edmp::SaveConfig(ini_path, original));
    const edmp::Config loaded = edmp::LoadConfig(ini_path);
    EDMP_CHECK(loaded.routing_mode == edmp::RoutingMode::RadioAtc);
    EDMP_CHECK(loaded.spatial_3d_enabled == true);
    EDMP_CHECK(loaded.log_path == "edmp_recon.log");
    std::filesystem::remove_all(tmp_dir, ec);
}

void TestGameAudioContextAndListenerCapture() {
    edmp::WwiseRecon::ResetCapturedGameAudioContext();
    edmp::WwiseRecon::ResetCapturedListenerTransform();

    // Vacuum RTPC normalization (both 0..100 and 0..1)
    edmp::WwiseRecon::RecordObservedRtpc(0x66ED1701u, 100.0f, 100u);
    auto ctx = edmp::WwiseRecon::GetCapturedGameAudioContext();
    EDMP_CHECK(ctx.has_vacuum_rtpc && std::fabs(ctx.vacuum_rtpc - 1.0f) < 1e-4f);

    // Cockpit atmosphere drop only indicates breach after pressurized baseline was observed
    edmp::WwiseRecon::RecordObservedRtpc(0xBCF9566Fu, 100.0f, 150u);
    EDMP_CHECK(edmp::WwiseRecon::GetCapturedGameAudioContext().saw_pressurized_atmosphere);
    edmp::WwiseRecon::RecordObservedRtpc(0xBCF9566Fu, 0.0f, 200u);
    ctx = edmp::WwiseRecon::GetCapturedGameAudioContext();
    EDMP_CHECK(ctx.has_atmosphere_rtpc && std::fabs(ctx.cockpit_atmosphere_rtpc) < 1e-4f);

    // Helmet & Location states/switches
    // British spelling used by Elite Dangerous: "pressurised" (0x3ef470c8) / "depressurised"
    EDMP_CHECK(edmp::WwiseFnv1_32("pressurised") == 0x3EF470C8u);
    edmp::WwiseRecon::RecordObservedState(0xBCF9566Fu, 0x3EF470C8u, 220u);
    ctx = edmp::WwiseRecon::GetCapturedGameAudioContext();
    EDMP_CHECK(ctx.saw_pressurized_atmosphere && std::fabs(ctx.cockpit_atmosphere_rtpc - 1.0f) < 1e-4f);
    edmp::WwiseRecon::RecordObservedState(0xBCF9566Fu, edmp::WwiseFnv1_32("depressurised"), 230u);
    ctx = edmp::WwiseRecon::GetCapturedGameAudioContext();
    EDMP_CHECK(std::fabs(ctx.cockpit_atmosphere_rtpc) < 1e-4f);

    edmp::WwiseRecon::RecordObservedState(0x8E24E444u, edmp::WwiseFnv1_32("helmet_on"), 250u);
    EDMP_CHECK(edmp::WwiseRecon::GetCapturedGameAudioContext().helmet_on);
    edmp::WwiseRecon::RecordObservedState(0x8E24E444u, edmp::WwiseFnv1_32("helmet_off"), 260u);
    EDMP_CHECK(!edmp::WwiseRecon::GetCapturedGameAudioContext().helmet_on);
    edmp::WwiseRecon::RecordObservedSwitch(0xC10E8C4Cu, 0xABCD1234u, 270u);
    EDMP_CHECK(edmp::WwiseRecon::GetCapturedGameAudioContext().player_location_id == 0xABCD1234u);

    // COVAS / Voice activity filtering
    edmp::WwiseRecon::RecordObservedVoiceEvent("Play_COVAS_HullCritical", 0x45444D5000000001ULL,
                                               300u);
    EDMP_CHECK(edmp::WwiseRecon::GetCapturedGameAudioContext().last_voice_activity_ms == 0u);
    edmp::WwiseRecon::RecordObservedVoiceEvent("Play_UI_MenuClick", 0x1001ULL, 310u);
    EDMP_CHECK(edmp::WwiseRecon::GetCapturedGameAudioContext().last_voice_activity_ms == 0u);
    edmp::WwiseRecon::RecordObservedVoiceEvent("Play_COVAS_HullCritical", 0x1001ULL, 350u);
    EDMP_CHECK(edmp::WwiseRecon::GetCapturedGameAudioContext().last_voice_activity_ms == 350u);

    // Listener transform capture ignores EDMP gameObj and stores valid listener AkTransform
    edmp::wwise::AkTransform tf{};
    tf.position = {10.0f, 20.0f, 30.0f};
    edmp::WwiseRecon::RecordCapturedListenerTransform(0x45444D5000000001ULL, tf, 400u);
    EDMP_CHECK(!edmp::WwiseRecon::GetCapturedListenerTransform().valid);
    edmp::WwiseRecon::RecordCapturedListenerTransform(0x1ULL, tf, 420u);
    const auto cap_tf = edmp::WwiseRecon::GetCapturedListenerTransform();
    EDMP_CHECK(cap_tf.valid);
    EDMP_CHECK(std::fabs(cap_tf.transform.position.X - 10.0f) < 1e-4f);
    EDMP_CHECK(std::fabs(cap_tf.transform.position.Z - 30.0f) < 1e-4f);

    edmp::WwiseRecon::ResetCapturedGameAudioContext();
    edmp::WwiseRecon::ResetCapturedListenerTransform();
}

void TestLogRotationCap() {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "edmp_stage1_log_rotate_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    const auto log_path = tmp_dir / "edmp_recon.log";
    auto prev_path = log_path;
    prev_path += ".prev";

    edmp::WwiseApi empty_api{};
    edmp::Config cfg{};
    cfg.recon_enabled = true;
    cfg.recon_verbose_hooks = false;
    cfg.log_path = log_path.string();
    cfg.max_log_size_mb = 1u;

    EDMP_CHECK(edmp::WwiseRecon::Install(empty_api, cfg));
    edmp::WwiseRecon::SetLogRotationThresholdBytes(512u);

    for (int i = 0; i < 30; ++i) {
        edmp::WwiseRecon::LogLine("Test recon rotation line padding 0123456789abcdef #" +
                                  std::to_string(i));
    }
    edmp::WwiseRecon::Uninstall();

    EDMP_CHECK(std::filesystem::exists(log_path, ec));
    EDMP_CHECK(std::filesystem::exists(prev_path, ec));
    const auto cur_size = std::filesystem::file_size(log_path, ec);
    const auto prev_size = std::filesystem::file_size(prev_path, ec);
    EDMP_CHECK(cur_size > 0u && cur_size < 2048u);
    EDMP_CHECK(prev_size >= 512u && prev_size < 2048u);

    std::ifstream ifs(log_path);
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    EDMP_CHECK(content.find("Log rotated") != std::string::npos);
    ifs.close();

    std::filesystem::remove_all(tmp_dir, ec);
}

void TestConsecutiveLogCollapse() {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "edmp_stage1_log_collapse_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    const auto log_path = tmp_dir / "edmp_recon.log";
    edmp::WwiseApi empty_api{};
    edmp::Config cfg{};
    cfg.recon_enabled = true;
    cfg.log_path = log_path.string();
    cfg.max_log_size_mb = 4u;

    EDMP_CHECK(edmp::WwiseRecon::Install(empty_api, cfg));
    edmp::WwiseRecon::LogLine("Unique line");
    for (int i = 0; i < 5; ++i) {
        edmp::WwiseRecon::LogLine("Repeated line");
    }
    edmp::WwiseRecon::LogLine("Next line");
    for (int i = 0; i < 3; ++i) {
        edmp::WwiseRecon::LogLine("Tail repeat");
    }
    edmp::WwiseRecon::Uninstall();

    std::ifstream ifs(log_path);
    EDMP_CHECK(ifs.is_open());
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    ifs.close();

    EDMP_CHECK(content.find("Unique line") != std::string::npos);
    EDMP_CHECK(content.find("(x1)") == std::string::npos);
    EDMP_CHECK(content.find("(x5) Repeated line") != std::string::npos);

    std::size_t rep_count = 0u;
    std::size_t pos = 0u;
    while ((pos = content.find("Repeated line", pos)) != std::string::npos) {
        ++rep_count;
        pos += 13u;
    }
    EDMP_CHECK(rep_count == 2u);

    const std::size_t tail_pos = content.find("(x3) Tail repeat");
    const std::size_t shutdown_pos = content.find("EDMP Recon shut down cleanly");
    EDMP_CHECK(tail_pos != std::string::npos);
    EDMP_CHECK(shutdown_pos != std::string::npos);
    EDMP_CHECK(tail_pos < shutdown_pos);

    std::filesystem::remove_all(tmp_dir, ec);
}

}  // namespace

int main() {
    TestIniParser();
    TestExportsAgainstBaseline();
    TestReconDeduplicator();
    {
        const std::uint8_t sample_code[4] = {0x48, 0x89, 0x5C, 0x0A};
        EDMP_CHECK(edmp::FormatCodeBytesHex(sample_code, sizeof(sample_code)) == "48 89 5c 0a");
        EDMP_CHECK(edmp::FormatCodeBytesHex(nullptr, 4u).empty());
        EDMP_CHECK(edmp::FormatCodeBytesHex(sample_code, 0u).empty());
    }
    TestBkhdParser();
    TestParseBankBusEntriesAndCapturedVersion();
    TestIniRoundTripAndSave();
    TestGameAudioContextAndListenerCapture();
    TestLogRotationCap();
    TestConsecutiveLogCollapse();
    std::cout << "[PASS] Stage 1 tests (edmp.ini, Wwise baseline exports, ReconDeduplicator, BKHD)\n";
    return 0;
}
