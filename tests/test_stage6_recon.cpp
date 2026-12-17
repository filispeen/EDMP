#include "edmp/wwise_abi.h"
#include "test_check.h"
#include "wwise_api.h"
#include "wwise_recon.h"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <unordered_set>

namespace {

void TestEdmpOwnGameObjectPrefix() {
    using edmp::IsEdmpOwnGameObject;

    // Boundary range 0x45444D5000000000 .. 0x45444D500000031F and max lower 32 bits
    EDMP_CHECK(IsEdmpOwnGameObject(0x45444D5000000000ULL));
    EDMP_CHECK(IsEdmpOwnGameObject(0x45444D5000000001ULL));
    EDMP_CHECK(IsEdmpOwnGameObject(0x45444D500000031FULL));
    EDMP_CHECK(IsEdmpOwnGameObject(0x45444D50FFFFFFFFULL));

    // Game pool pointers (0x4c0 stride), global listener 0x1, zero, invalid, neighbor prefixes
    EDMP_CHECK(!IsEdmpOwnGameObject(0x000002167AEA0080ULL));
    EDMP_CHECK(!IsEdmpOwnGameObject(0x000002167AEA0540ULL));
    EDMP_CHECK(!IsEdmpOwnGameObject(0x1ULL));
    EDMP_CHECK(!IsEdmpOwnGameObject(0x0ULL));
    EDMP_CHECK(!IsEdmpOwnGameObject(edmp::wwise::AK_INVALID_GAME_OBJECT));
    EDMP_CHECK(!IsEdmpOwnGameObject(0x45444D5100000000ULL));
    EDMP_CHECK(!IsEdmpOwnGameObject(0x45444D4FFFFFFFFFULL));
}

void TestWwise2019Enums() {
    using namespace edmp::wwise;

    static_assert(AkActionOnEventType_Stop == 0);
    static_assert(AkActionOnEventType_Pause == 1);
    static_assert(AkActionOnEventType_Resume == 2);
    static_assert(AkActionOnEventType_Break == 3);
    static_assert(AkActionOnEventType_ReleaseEnvelope == 4);

    static_assert(MultiPositionType_SingleSource == 0);
    static_assert(MultiPositionType_MultiSources == 1);
    static_assert(MultiPositionType_MultiDirections == 2);

    EDMP_CHECK(static_cast<int>(AkActionOnEventType_Stop) == 0);
    EDMP_CHECK(static_cast<int>(AkActionOnEventType_ReleaseEnvelope) == 4);
    EDMP_CHECK(static_cast<int>(MultiPositionType_SingleSource) == 0);
    EDMP_CHECK(static_cast<int>(MultiPositionType_MultiSources) == 1);
    EDMP_CHECK(static_cast<int>(MultiPositionType_MultiDirections) == 2);
}

void TestOptionalExportsFailOpen() {
    const std::unordered_set<std::string> new_optional_exports = {
        "?RegisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z",
        "?UnregisterAllGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@XZ",
        "?SetGameObjectOutputBusVolume@SoundEngine@AK@@YA?AW4AKRESULT@@_K0M@Z",
        "?SetObjectObstructionAndOcclusion@SoundEngine@AK@@YA?AW4AKRESULT@@_K0MM@Z",
        "?ExecuteActionOnEvent@SoundEngine@AK@@YA?AW4AKRESULT@@KW4AkActionOnEventType@12@_KJW4AkCurveInterpolation@@K@Z",
        "?StopAll@SoundEngine@AK@@YAX_K@Z",
    };

    // Resolver returns valid dummy pointer for everything EXCEPT the 6 new optional exports.
    auto partial_resolver = [](const char* name, void* ctx) -> void* {
        const auto* omitted = static_cast<const std::unordered_set<std::string>*>(ctx);
        if (omitted->find(name) != omitted->end()) {
            return nullptr;
        }
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x2000));
    };

    edmp::WwiseApi api{};
    const edmp::WwiseResolveResult res = api.ResolveWith(partial_resolver,
                                                         const_cast<std::unordered_set<std::string>*>(&new_optional_exports));
    EDMP_CHECK(res.ok);
    EDMP_CHECK(res.missing_required.empty());
    EDMP_CHECK(res.missing_optional.size() == new_optional_exports.size());

    // All new optional pointers must be nullptr (fail-open), while required ones stay populated.
    EDMP_CHECK(api.RegisterGameObj == nullptr);
    EDMP_CHECK(api.UnregisterAllGameObj == nullptr);
    EDMP_CHECK(api.SetGameObjectOutputBusVolume == nullptr);
    EDMP_CHECK(api.SetObjectObstructionAndOcclusion == nullptr);
    EDMP_CHECK(api.ExecuteActionOnEventById == nullptr);
    EDMP_CHECK(api.StopAll == nullptr);
    EDMP_CHECK(api.RegisterGameObjAnsi != nullptr);
    EDMP_CHECK(api.UnregisterGameObj != nullptr);

    // Install -> GetOriginalTrampolines -> Uninstall round-trip must expose resolved pointers
    // while keeping omitted optional exports nullptr, and zero everything on Uninstall.
    edmp::Config cfg{};
    cfg.log_path = "test_stage6_recon_tmp.log";
    EDMP_CHECK(edmp::WwiseRecon::Install(api, cfg));
    const edmp::WwiseTrampolines t_live = edmp::WwiseRecon::GetOriginalTrampolines();
    EDMP_CHECK(t_live.PostEventById != nullptr);
    EDMP_CHECK(t_live.SetPosition != nullptr);
    EDMP_CHECK(t_live.SetGameObjectOutputBusVolume == nullptr);
    EDMP_CHECK(t_live.SetObjectObstructionAndOcclusion == nullptr);
    EDMP_CHECK(t_live.ExecuteActionOnEventById == nullptr);
    EDMP_CHECK(t_live.StopAll == nullptr);

    edmp::WwiseRecon::Uninstall();
    const edmp::WwiseTrampolines t_after = edmp::WwiseRecon::GetOriginalTrampolines();
    EDMP_CHECK(t_after.PostEventById == nullptr);
    EDMP_CHECK(t_after.SetPosition == nullptr);
    std::error_code ec;
    std::filesystem::remove(cfg.log_path, ec);
}

void TestLifecycleTracking() {
    edmp::WwiseRecon::ResetTrackedGameObjects();
    EDMP_CHECK(edmp::WwiseRecon::TrackedGameObjectCount() == 0u);

    constexpr edmp::wwise::AkGameObjectID kGameSlot = 0x000002167AEA0080ULL;
    constexpr edmp::wwise::AkGameObjectID kEdmpSlot = 0x45444D5000000002ULL;

    edmp::WwiseRecon::RecordGameObjRegistered(edmp::wwise::AK_INVALID_GAME_OBJECT, "invalid", 99u);
    edmp::WwiseRecon::RecordGameObjRegistered(kEdmpSlot, "edmp_own", 100u);
    EDMP_CHECK(edmp::WwiseRecon::TrackedGameObjectCount() == 0u);
    EDMP_CHECK(!edmp::WwiseRecon::IsGameObjectTracked(kEdmpSlot));

    edmp::WwiseRecon::RecordGameObjRegistered(kGameSlot, "bar_jukebox", 101u);
    EDMP_CHECK(edmp::WwiseRecon::TrackedGameObjectCount() == 1u);
    EDMP_CHECK(edmp::WwiseRecon::IsGameObjectTracked(kGameSlot));

    edmp::WwiseRecon::RecordGameObjUnregistered(kGameSlot);
    EDMP_CHECK(edmp::WwiseRecon::TrackedGameObjectCount() == 0u);
    EDMP_CHECK(!edmp::WwiseRecon::IsGameObjectTracked(kGameSlot));

    edmp::WwiseRecon::RecordGameObjRegistered(kGameSlot, nullptr, 102u);
    edmp::WwiseRecon::RecordGameObjRegistered(kGameSlot + 0x4c0u, nullptr, 103u);
    EDMP_CHECK(edmp::WwiseRecon::TrackedGameObjectCount() == 2u);

    edmp::WwiseRecon::RecordAllGameObjUnregistered();
    EDMP_CHECK(edmp::WwiseRecon::TrackedGameObjectCount() == 0u);
}

}  // namespace

int main() {
    TestEdmpOwnGameObjectPrefix();
    TestWwise2019Enums();
    TestOptionalExportsFailOpen();
    TestLifecycleTracking();
    std::cout << "[PASS] stage6_recon\n";
    return 0;
}
