#include "config.h"
#include "wwise_api.h"
#include "wwise_recon.h"

#include <cassert>
#include <cstdint>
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
    const char* sample = R"(
        # Comment line
        [General]
        recon_enabled = true
        log_path = custom_recon.log ; inline comment
        recon_dedup_window_ms = 2500
        debug_test_tone = 1
        volume = 1.5

        [Routing]
        mode = cockpit
        bank_generator_version = 135
        cockpit_bus_id = 0x1234ABCD
        galnet_bus_id = 424242
        music_bus_id = 0xDEADBEEF
        cockpit_game_object_id = 0x0000000100000042

        [IPC]
        enabled = false
        disconnect_timeout_ms = 10
    )";

    const edmp::Config cfg = edmp::ParseConfigString(sample);
    assert(cfg.recon_enabled == true);
    assert(cfg.log_path == "custom_recon.log");
    assert(cfg.recon_dedup_window_ms == 2500u);
    assert(cfg.debug_test_tone == true);
    assert(cfg.volume == 1.0f);  // clamped to [0, 1]

    assert(cfg.routing_mode == edmp::RoutingMode::Cockpit);
    assert(cfg.bank_generator_version == 135u);
    assert(cfg.cockpit_bus_id == 0x1234ABCDu);
    assert(cfg.galnet_bus_id == 424242u);
    assert(cfg.music_bus_id == 0xDEADBEEFu);
    assert(cfg.cockpit_game_object_id == 0x0000000100000042ULL);

    assert(cfg.ipc_enabled == false);
    assert(cfg.disconnect_timeout_ms == 50u);  // clamped to [50, 5000]
}

void TestExportsAgainstBaseline() {
    std::ifstream ifs(EDMP_BASELINE_PATH);
    assert(ifs.is_open() && "Failed to open docs/wwise_exports_baseline.txt");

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
    assert(baseline.size() >= 200u);

    for (const auto& desc : edmp::WwiseApi::Descriptors()) {
        if (baseline.find(desc.mangled_name) == baseline.end()) {
            std::cerr << "Missing from baseline: " << desc.logical_name << " -> "
                      << desc.mangled_name << "\n";
            assert(false && "Tracked Wwise export not found in baseline");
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
    assert(ok_res.ok);
    assert(ok_res.missing_required.empty());
    assert(ok_res.missing_optional.empty());

    // Verify fail-open when a required export is absent
    baseline.erase("?PlaySourcePlugin@SoundEngine@AK@@YAKKK_K@Z");
    edmp::WwiseApi api_missing{};
    const auto fail_res = api_missing.ResolveWith(baseline_resolver, &baseline);
    assert(!fail_res.ok);
    assert(fail_res.missing_required.size() == 1u);
    assert(fail_res.missing_required[0] == "?PlaySourcePlugin@SoundEngine@AK@@YAKKK_K@Z");
}

void TestReconDeduplicator() {
    edmp::ReconDeduplicator dedup(1000, 16);
    const edmp::ReconKey k1{1, 0xAA, 0, 0x10};
    const edmp::ReconKey k2{1, 0xBB, 0, 0x10};

    auto d0 = dedup.Check(k1, 100);
    assert(d0.should_log && d0.suppressed_before_this == 0);

    // Same key inside window -> suppressed
    auto d1 = dedup.Check(k1, 200);
    assert(!d1.should_log);
    auto d2 = dedup.Check(k1, 900);
    assert(!d2.should_log);

    // Distinct key -> logged immediately
    auto d_other = dedup.Check(k2, 300);
    assert(d_other.should_log && d_other.suppressed_before_this == 0);

    // Window expired for k1 -> logged with suppressed count == 2
    auto d3 = dedup.Check(k1, 1100);
    assert(d3.should_log && d3.suppressed_before_this == 2);
}

void TestBkhdParser() {
    const std::uint8_t valid_bkhd[16] = {
        'B', 'K', 'H', 'D',
        0x14, 0x00, 0x00, 0x00,  // chunk_size = 20
        0x87, 0x00, 0x00, 0x00,  // bank_generator_version = 135
        0x78, 0x56, 0x34, 0x12,  // bank_id = 0x12345678
    };
    const auto parsed = edmp::ParseBkhdHeader(valid_bkhd, sizeof(valid_bkhd));
    assert(parsed.has_value());
    assert(parsed->chunk_size == 20u);
    assert(parsed->bank_generator_version == 135u);
    assert(parsed->bank_id == 0x12345678u);

    // Truncated or invalid magic
    assert(!edmp::ParseBkhdHeader(valid_bkhd, 12u).has_value());
    const std::uint8_t bad_magic[16] = {'H', 'I', 'R', 'C'};
    assert(!edmp::ParseBkhdHeader(bad_magic, sizeof(bad_magic)).has_value());
}

}  // namespace

int main() {
    TestIniParser();
    TestExportsAgainstBaseline();
    TestReconDeduplicator();
    TestBkhdParser();
    std::cout << "[PASS] Stage 1 tests (edmp.ini, Wwise baseline exports, ReconDeduplicator, BKHD)\n";
    return 0;
}
