#pragma once

#include "edmp_engine.h"
#include "ipc_control_server.h"

namespace edmp {

void SetImGuiContext(void* imgui_ctx) noexcept;
void RenderEdmpImGuiTab(EdmpEngine& engine, IpcControlServer& control);

}  // namespace edmp
