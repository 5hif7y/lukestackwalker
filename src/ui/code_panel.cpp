#include "ui/code_panel.hpp"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace lukesw {

namespace {
struct LineGutterCtx {
    AppState* app;
    const FileLineInfo* fli;
    int max_samples;
};

void draw_sample_gutter(NuiUiContext* ui, int line_index, NuiUiRect gr, void* user) {
    auto* ctx = static_cast<LineGutterCtx*>(user);
    if (!ctx || !ctx->fli || !ctx->app || !ctx->app->profile.displayed) return;
    // FileLineInfo is 1-based: line_index 0 corresponds to line 1
    size_t idx = static_cast<size_t>(line_index + 1);
    if (idx >= ctx->fli->line_samples.size()) return;
    int sc = ctx->fli->line_samples[idx].sample_count;
    if (sc <= 0) return;

    int total = std::max(1, ctx->app->profile.displayed->total_samples - ctx->app->profile.displayed->ignored_samples());
    float frac = std::clamp(static_cast<float>(sc) / static_cast<float>(std::max(1, ctx->max_samples)), 0.0f, 1.0f);
    int bar_w = std::max(3, static_cast<int>(static_cast<float>(gr.w - 4) * frac));
    uint8_t r = static_cast<uint8_t>(48 + frac * (229 - 48));
    uint8_t g = static_cast<uint8_t>(164 + frac * (72 - 164));
    uint8_t b = static_cast<uint8_t>(108 + frac * (77 - 108));
    uint32_t end_c = 0xD8000000u | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
    nui_gfx_fill_rect_gradient(ctx->app->win, gr.x + 2, gr.y + 1, bar_w, std::max(1, gr.h - 2),
                               0xC030A46Cu, end_c, 1);

    char buf[32];
    if (ctx->app->show_sample_counts) {
        std::snprintf(buf, sizeof(buf), "%d", sc);
    } else {
        double pct = 100.0 * static_cast<double>(sc) / static_cast<double>(total);
        std::snprintf(buf, sizeof(buf), "%.2f%%", pct);
    }
    const NuiUiTheme* th = nui_ui_get_theme(ui);
    nui_ui_draw_text(ui, NuiUiRect{ gr.x + 3, gr.y, std::max(0, gr.w - 6), gr.h },
                     buf, ctx->app->small_font, th->text, NUI_UI_ALIGN_RIGHT);
}

int get_source_line(int line_idx, NuiUiCodeLine* out, void* user) {
    auto* doc = static_cast<SourceDocument*>(user);
    if (line_idx < 0 || line_idx >= static_cast<int>(doc->lines.size())) return 0;
    out->text = doc->lines[static_cast<size_t>(line_idx)].c_str();
    if (static_cast<size_t>(line_idx) < doc->spans.size() && !doc->spans[static_cast<size_t>(line_idx)].empty()) {
        out->spans = doc->spans[static_cast<size_t>(line_idx)].data();
        out->span_count = static_cast<int>(doc->spans[static_cast<size_t>(line_idx)].size());
    } else {
        out->spans = nullptr;
        out->span_count = 0;
    }
    return 1;
}

int get_disasm_line(int line_idx, NuiUiCodeLine* out, void* user) {
    auto* app = static_cast<AppState*>(user);
    if (line_idx < 0 || line_idx >= static_cast<int>(app->disasm.lines.size())) return 0;
    out->text = app->disasm.lines[static_cast<size_t>(line_idx)].text.c_str();
    if (static_cast<size_t>(line_idx) < app->disasm_spans.size() && !app->disasm_spans[static_cast<size_t>(line_idx)].empty()) {
        out->spans = app->disasm_spans[static_cast<size_t>(line_idx)].data();
        out->span_count = static_cast<int>(app->disasm_spans[static_cast<size_t>(line_idx)].size());
    } else {
        out->spans = nullptr;
        out->span_count = 0;
    }
    return 1;
}
} // namespace

bool load_source_document(AppState& app, const std::string& orig_path, const std::string& open_from) {
    auto& doc = app.src_doc;
    doc = SourceDocument{};
    doc.original_path = orig_path;
    doc.loaded_path = open_from.empty() ? orig_path : open_from;

    if (app.profile.displayed && !orig_path.empty()) {
        auto it = app.profile.displayed->line_samples.find(orig_path);
        if (it != app.profile.displayed->line_samples.end()) {
            doc.line_info = &it->second;
            for (const auto& li : it->second.line_samples) {
                if (li.sample_count > doc.max_line_samples) doc.max_line_samples = li.sample_count;
            }
        }
    }

    if (doc.loaded_path.empty()) return false;
    std::ifstream f(doc.loaded_path, std::ios::binary);
    if (!f) {
        doc.lines.push_back("File '" + orig_path + "' could not be opened.");
        doc.lines.push_back("Use File -> Load Source File... to locate it manually.");
        doc.loaded_ok = false;
        return false;
    }

    std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    size_t pos = 0;
    // Strip UTF-8 BOM if present
    if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF) {
        pos = 3;
    }
    while (pos <= raw.size()) {
        size_t eol = raw.find_first_of("\r\n", pos);
        if (eol == std::string::npos) {
            doc.lines.push_back(raw.substr(pos));
            break;
        }
        doc.lines.push_back(raw.substr(pos, eol - pos));
        if (raw[eol] == '\r' && eol + 1 < raw.size() && raw[eol + 1] == '\n') pos = eol + 2;
        else pos = eol + 1;
        if (pos == raw.size()) break;
    }

    doc.lang = detect_syntax_lang(doc.loaded_path);
    doc.spans.resize(doc.lines.size());
    for (size_t i = 0; i < doc.lines.size(); ++i) {
        tokenize_line(doc.lines[i], doc.lang, app.config.dark_theme, doc.spans[i]);
    }
    doc.loaded_ok = true;
    app.src_sl = app.src_el = -1;
    app.src_sx = 0;
    return true;
}

bool load_disassembly_for(AppState& app, const std::string& function, const std::string& module) {
    bool ok = disassemble_function(app.profile, function, module, app.disasm);
    app.disasm_spans.clear();
    app.disasm_spans.resize(app.disasm.lines.size());
    for (size_t i = 0; i < app.disasm.lines.size(); ++i) {
        tokenize_line(app.disasm.lines[i].text, SyntaxLang::Assembly, app.config.dark_theme, app.disasm_spans[i]);
    }
    app.asm_highlight_line = ok ? app.disasm.hottest_line : -1;
    app.asm_scroll_to_line = ok ? app.disasm.hottest_line : -1;
    app.asm_sl = app.asm_el = -1;
    app.asm_sx = 0;
    return ok;
}

void retokenize_code_views(AppState& app) {
    for (size_t i = 0; i < app.src_doc.lines.size(); ++i) {
        tokenize_line(app.src_doc.lines[i], app.src_doc.lang, app.config.dark_theme, app.src_doc.spans[i]);
    }
    for (size_t i = 0; i < app.disasm.lines.size(); ++i) {
        tokenize_line(app.disasm.lines[i].text, SyntaxLang::Assembly, app.config.dark_theme, app.disasm_spans[i]);
    }
}

void draw_code_panel(AppState& app, NuiUiRect r) {
    const NuiUiTheme* th = nui_ui_get_theme(app.ui);
    const int tab_h = 30;
    const int hdr_h = 22;

    nui_ui_begin_panel(app.ui, NuiUiRect{ r.x, r.y, r.w, tab_h }, 0);
    static const char* kTabs[2] = { "Source", "Disassembly" };
    nui_ui_row(app.ui, 1, nullptr, tab_h - 4);
    nui_ui_tabs(app.ui, kTabs, 2, &app.code_tab);
    nui_ui_end_panel(app.ui);

    // Sub-header: Samples | filename or function
    NuiUiRect hr = { r.x, r.y + tab_h, r.w, hdr_h };
    nui_gfx_fill_rect_blend(app.win, hr.x, hr.y, hr.w, hr.h, th->panel_alt | 0xFF000000u);
    nui_gfx_fill_rect_blend(app.win, hr.x, hr.y + hr.h - 1, hr.w, 1, th->border);
    constexpr int kGutterW = 68;
    nui_ui_draw_text(app.ui, NuiUiRect{ hr.x + 2, hr.y, kGutterW - 4, hr.h }, "Samples", app.small_font, th->text_dim, NUI_UI_ALIGN_CENTER);
    nui_gfx_fill_rect_blend(app.win, hr.x + kGutterW, hr.y + 2, 1, hr.h - 4, th->border);
    std::string hdr_title = (app.code_tab == 0)
        ? (app.src_doc.loaded_path.empty() ? "(no source file)" : app.src_doc.loaded_path)
        : (app.current_function.empty() ? "(no disassembly)" : app.settings.do_abbreviations(app.current_function));
    nui_ui_draw_text(app.ui, NuiUiRect{ hr.x + kGutterW + 8, hr.y, std::max(0, hr.w - kGutterW - 12), hr.h },
                     hdr_title.c_str(), app.small_font, th->text, NUI_UI_ALIGN_LEFT);

    NuiUiRect body = { r.x, r.y + tab_h + hdr_h, r.w, std::max(0, r.h - tab_h - hdr_h) };
    if (body.h <= 4) return;

    if (app.code_tab == 0) {
        LineGutterCtx gctx{ &app, app.src_doc.line_info, app.src_doc.max_line_samples };
        NuiUiCodeViewOpts opts{};
        opts.font = app.mono_font;
        opts.show_line_numbers = 1;
        opts.gutter_width = kGutterW;
        opts.gutter_fn = draw_sample_gutter;
        opts.gutter_user = &gctx;
        opts.highlight_line = app.src_highlight_line;
        opts.scroll_to_line = app.src_scroll_to_line;
        opts.scroll_x = &app.src_sx;
        opts.scroll_y = &app.src_sy;
        opts.sel_start_line = &app.src_sl;
        opts.sel_start_col = &app.src_sc;
        opts.sel_end_line = &app.src_el;
        opts.sel_end_col = &app.src_ec;
        nui_ui_code_view(app.ui, "source_code", body, static_cast<int>(app.src_doc.lines.size()),
                         get_source_line, &app.src_doc, &opts);
        app.src_scroll_to_line = -1;
    } else {
        LineGutterCtx gctx{ &app, &app.disasm.line_info, app.disasm.max_samples };
        NuiUiCodeViewOpts opts{};
        opts.font = app.mono_font;
        opts.show_line_numbers = 0;
        opts.gutter_width = kGutterW;
        opts.gutter_fn = draw_sample_gutter;
        opts.gutter_user = &gctx;
        opts.highlight_line = app.asm_highlight_line;
        opts.scroll_to_line = app.asm_scroll_to_line;
        opts.scroll_x = &app.asm_sx;
        opts.scroll_y = &app.asm_sy;
        opts.sel_start_line = &app.asm_sl;
        opts.sel_start_col = &app.asm_sc;
        opts.sel_end_line = &app.asm_el;
        opts.sel_end_col = &app.asm_ec;
        nui_ui_code_view(app.ui, "disasm_code", body, static_cast<int>(app.disasm.lines.size()),
                         get_disasm_line, &app, &opts);
        app.asm_scroll_to_line = -1;
    }
}

} // namespace lukesw
