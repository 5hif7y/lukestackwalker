#include "ui/results_table.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>

namespace lukesw {

namespace {
uint32_t lerp_heat_color(float frac) {
    frac = std::clamp(frac, 0.0f, 1.0f);
    // Green (0x30A46C) -> Yellow (0xF5A524) -> Red (0xE5484D)
    uint8_t r = 0, g = 0, b = 0;
    if (frac < 0.5f) {
        float t = frac * 2.0f;
        r = static_cast<uint8_t>(48 + t * (245 - 48));
        g = static_cast<uint8_t>(164 + t * (165 - 164));
        b = static_cast<uint8_t>(108 + t * (36 - 108));
    } else {
        float t = (frac - 0.5f) * 2.0f;
        r = static_cast<uint8_t>(245 + t * (229 - 245));
        g = static_cast<uint8_t>(165 + t * (72 - 165));
        b = static_cast<uint8_t>(36 + t * (77 - 36));
    }
    return 0xFF000000u | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
}

bool contains_match(const std::string& hay, const std::string& needle, bool case_sensitive) {
    if (needle.empty()) return false;
    if (case_sensitive) return hay.find(needle) != std::string::npos;
    std::string h = hay, n = needle;
    std::transform(h.begin(), h.end(), h.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return h.find(n) != std::string::npos;
}
} // namespace

void app_rebuild_table_rows(AppState& app) {
    app.table_rows.clear();
    if (!app.profile.displayed) return;
    app.table_rows = app.profile.displayed->sorted_function_samples;

    auto cmp = [&](const FunctionSample* a, const FunctionSample* b) {
        bool lt = false;
        switch (app.sort_col) {
            case 0: lt = app.settings.do_abbreviations(a->function_name) < app.settings.do_abbreviations(b->function_name); break;
            case 1: lt = a->sample_count < b->sample_count; break;
            case 2: lt = a->inclusive_count < b->inclusive_count; break;
            case 3: lt = a->file_name < b->file_name; break;
            case 4: lt = a->min_line < b->min_line; break;
            case 5: lt = a->module_name < b->module_name; break;
            default: lt = a->sample_count < b->sample_count; break;
        }
        return app.sort_asc ? lt : !lt;
    };
    std::stable_sort(app.table_rows.begin(), app.table_rows.end(), cmp);

    if (app.active_fs) {
        app.selected_row = -1;
        for (size_t i = 0; i < app.table_rows.size(); ++i) {
            if (app.table_rows[i] == app.active_fs) {
                app.selected_row = static_cast<int>(i);
                break;
            }
        }
    }
    if (app.selected_row < 0 && !app.table_rows.empty()) {
        app_select_row(app, 0);
    }
}

void draw_results_table(AppState& app, NuiUiRect r) {
    static NuiUiColumn cols[6] = {
        { "Function", 240, NUI_UI_ALIGN_LEFT },
        { "Samples",   92, NUI_UI_ALIGN_RIGHT },
        { "Inclusive", 84, NUI_UI_ALIGN_RIGHT },
        { "Src File", 180, NUI_UI_ALIGN_LEFT },
        { "Lines",     78, NUI_UI_ALIGN_CENTER },
        { "Module",   120, NUI_UI_ALIGN_LEFT },
    };

    const int nrows = static_cast<int>(app.table_rows.size());
    constexpr int kRowH = 24;

    // Keyboard Up/Down navigation when no modal or text field owns focus
    if (!nui_ui_text_focused(app.ui) && nrows > 0 &&
        !app.modal_wizard && !app.modal_process_picker && !app.modal_progress &&
        !app.modal_abbreviations && !app.modal_find && !app.modal_about) {
        int next = app.selected_row;
        if (nui_ui_key_pressed(app.ui, NUI_EVT_KEY_DOWN, 0)) next = std::min(nrows - 1, std::max(0, app.selected_row + 1));
        if (nui_ui_key_pressed(app.ui, NUI_EVT_KEY_UP, 0))   next = std::max(0, app.selected_row - 1);
        if (next != app.selected_row && next >= 0 && next < nrows) {
            app_select_row(app, next);
            nui_ui_scroll_into_view(app.ui, "results_table", next * kRowH, kRowH);
        }
    }

    int total_samples = 1;
    int max_samples = 1;
    if (app.profile.displayed) {
        total_samples = std::max(1, app.profile.displayed->total_samples - app.profile.displayed->ignored_samples());
        for (const auto* fs : app.table_rows) {
            if (!fs->ignored_from_display && fs->sample_count > max_samples) max_samples = fs->sample_count;
        }
    }

    int first = 0, end = 0;
    nui_ui_begin_table(app.ui, "results_table", r, cols, 6, nrows, kRowH, &first, &end);
    int hc = nui_ui_table_header_clicked(app.ui);
    if (hc >= 0) {
        if (app.sort_col == hc) app.sort_asc = !app.sort_asc;
        else { app.sort_col = hc; app.sort_asc = (hc == 0 || hc == 3 || hc == 5); }
        app_rebuild_table_rows(app);
    }

    const NuiUiTheme* th = nui_ui_get_theme(app.ui);
    for (int i = first; i < end; ++i) {
        FunctionSample* fs = app.table_rows[static_cast<size_t>(i)];
        nui_ui_push_id_int(app.ui, i);
        if (nui_ui_table_row(app.ui, i, i == app.selected_row)) {
            app_select_row(app, i);
        }

        std::string disp_name = app.settings.do_abbreviations(fs->function_name);
        nui_ui_table_text(app.ui, 0, disp_name.c_str(), fs->ignored_from_display ? th->text_dim : 0);

        // Column 1: Samples with linear heatbar gradient
        NuiUiRect sc = nui_ui_table_cell(app.ui, 1);
        char sbuf[64];
        if (fs->ignored_from_display) {
            std::snprintf(sbuf, sizeof(sbuf), "ignored");
            nui_ui_draw_text(app.ui, sc, sbuf, nullptr, th->text_dim, NUI_UI_ALIGN_RIGHT);
        } else {
            float frac = std::clamp(static_cast<float>(fs->sample_count) / static_cast<float>(max_samples), 0.0f, 1.0f);
            int bar_w = std::max(2, static_cast<int>(static_cast<float>(sc.w) * frac));
            uint32_t c_end = lerp_heat_color(frac);
            nui_gfx_fill_rect_gradient(app.win, sc.x, sc.y + 3, bar_w, std::max(1, sc.h - 6),
                                       0xC030A46Cu, (c_end & 0x00FFFFFFu) | 0xD8000000u, 1);
            if (app.show_sample_counts) {
                std::snprintf(sbuf, sizeof(sbuf), "%d", fs->sample_count);
            } else {
                double pct = 100.0 * static_cast<double>(fs->sample_count) / static_cast<double>(total_samples);
                std::snprintf(sbuf, sizeof(sbuf), "%.1f%%", pct);
            }
            nui_ui_draw_text(app.ui, sc, sbuf, nullptr, th->text, NUI_UI_ALIGN_RIGHT);
        }

        // Column 2: inclusive, samples with the function anywhere in the stack
        char ibuf[64];
        if (app.show_sample_counts) {
            std::snprintf(ibuf, sizeof(ibuf), "%d", fs->inclusive_count);
        } else {
            std::snprintf(ibuf, sizeof(ibuf), "%.1f%%", 100.0 * static_cast<double>(fs->inclusive_count) / static_cast<double>(total_samples));
        }
        nui_ui_table_text(app.ui, 2, ibuf, th->text_dim);

        nui_ui_table_text(app.ui, 3, fs->file_name.c_str(), th->text_dim);

        char lbuf[64] = "-";
        if (fs->max_line > 0 && fs->min_line <= fs->max_line) {
            std::snprintf(lbuf, sizeof(lbuf), "%d - %d", fs->min_line, fs->max_line);
        }
        nui_ui_table_text(app.ui, 4, lbuf, th->text_dim);
        nui_ui_table_text(app.ui, 5, fs->module_name.c_str(), th->text_dim);
        nui_ui_pop_id(app.ui);
    }
    nui_ui_end_table(app.ui);
}

void find_next_function(AppState& app) {
    int nrows = static_cast<int>(app.table_rows.size());
    if (nrows == 0 || !app.find_query[0]) return;
    int step = app.find_down ? 1 : -1;
    int start = (app.selected_row >= 0) ? (app.selected_row + step) : (app.find_down ? 0 : nrows - 1);
    for (int k = 0; k < nrows; ++k) {
        int idx = (start + k * step) % nrows;
        if (idx < 0) idx += nrows;
        std::string name = app.settings.do_abbreviations(app.table_rows[static_cast<size_t>(idx)]->function_name);
        if (contains_match(name, app.find_query, app.find_case_sensitive != 0)) {
            app_select_row(app, idx);
            nui_ui_scroll_into_view(app.ui, "results_table", idx * 24, 24);
            return;
        }
    }
    app.push_log(false, std::string("Find: '") + app.find_query + "' not found.");
}

} // namespace lukesw
