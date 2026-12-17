#pragma once

#include "edmp_engine.h"
#include "edpe_plugin_abi.h"
#include "provider_registry.h"

namespace edmp {

void SetImGuiContext(void* imgui_ctx) noexcept;
void RenderEdmpImGuiTab(EdmpEngine& engine, ProviderRegistry& registry);
void RenderEdmpUi(const EdpeUiApi* ui, EdmpEngine& engine, ProviderRegistry& registry);

}  // namespace edmp
