#pragma once
#include "ui/app_state.hpp"
#include <string>

namespace lukesw {

void rebuild_callgraph_for_active(AppState& app);
void draw_callgraph_view(AppState& app, NuiUiRect r);
bool save_callgraph_as_png(AppState& app, const std::string& filepath);

} // namespace lukesw
