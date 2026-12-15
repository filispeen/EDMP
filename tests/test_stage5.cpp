#include "edpe_plugin_abi.h"

#include "test_check.h"
#include <iostream>

extern "C" {
bool EdpePlugin_GetInfo(EdpePluginInfo* outInfo);
bool EdpePlugin_Init(const EdpeHostApi* hostApi);
void EdpePlugin_Shutdown();
}

namespace {

void TestPluginInfoAndAbiValidation() {
    EdpePluginInfo info{};
    EDMP_CHECK(EdpePlugin_GetInfo(&info));
    EDMP_CHECK(edmp::ValidatePluginInfo(info));
    EDMP_CHECK(info.abiVersion == EDPE_PLUGIN_ABI_VERSION);

    // Reject null outInfo
    EDMP_CHECK(!EdpePlugin_GetInfo(nullptr));

    // Reject mismatched ABI version
    EdpePluginInfo wrong_abi{999u, "EDMP", "0.1.0"};
    EDMP_CHECK(!edmp::ValidatePluginInfo(wrong_abi));

    EdpePluginInfo empty_name{EDPE_PLUGIN_ABI_VERSION, "", "0.1.0"};
    EDMP_CHECK(!edmp::ValidatePluginInfo(empty_name));

    // Reject incompatible hostApi on Init (fail-open)
    EdpeHostApi bad_host{EDPE_PLUGIN_ABI_VERSION + 1u, nullptr, nullptr};
    EDMP_CHECK(!EdpePlugin_Init(&bad_host));
    EDMP_CHECK(!EdpePlugin_Init(nullptr));
}

}  // namespace

int main() {
    TestPluginInfoAndAbiValidation();
    std::cout << "[PASS] Stage 5 EDMP tests (EDPE Plugin ABI info & version mismatch fail-open)\n";
    return 0;
}
