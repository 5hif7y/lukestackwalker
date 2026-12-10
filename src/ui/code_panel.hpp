#pragma once
#include "ui/app_state.hpp"

namespace lukesw {

bool load_source_document(AppState& app, const std::string& orig_path, const std::string& open_from = "");
bool load_disassembly_for(AppState& app, const std::string& function, const std::string& module);
void retokenize_code_views(AppState& app);
void draw_code_panel(AppState& app, NuiUiRect r);

} // namespace lukesw
