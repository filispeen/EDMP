#pragma once

#include "edmp_engine.h"
#include "provider_registry.h"

#include <cstdint>

namespace edmp {

struct OverlayRenderContext {
    bool* overlay_open = nullptr;
    void* artwork_texture_id = nullptr;
    std::uint32_t artwork_width = 0u;
    std::uint32_t artwork_height = 0u;
};

void RenderEdmpOverlay(EdmpEngine& engine, ProviderRegistry& registry,
                       OverlayRenderContext* ctx = nullptr);

}  // namespace edmp
