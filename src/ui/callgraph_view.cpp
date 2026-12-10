#include "ui/callgraph_view.hpp"
#include <algorithm>
#include <cmath>

namespace lukesw {

namespace {
uint32_t node_heat_fill(float heat, bool dark) {
    heat = std::clamp(heat, 0.0f, 1.0f);
    if (dark) {
        // Warm amber -> crimson tinted dark cards for readability
        uint8_t r = static_cast<uint8_t>(64 + heat * (195 - 64));
        uint8_t g = static_cast<uint8_t>(110 + heat * (46 - 110));
        uint8_t b = static_cast<uint8_t>(52 + heat * (46 - 52));
        return 0xFF000000u | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
    }
    // Original Luke Stackwalker yellow (250,239,50) -> red (250,0,0)
    uint8_t r = 250;
    uint8_t g = static_cast<uint8_t>(239.0f * (1.0f - heat));
    uint8_t b = static_cast<uint8_t>(50.0f * (1.0f - heat));
    return 0xFF000000u | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
}

void render_callgraph_to_surface(NuiWindow* surf, NuiFont* font, const CallGraphLayout& gl,
                                 float ox, float oy, float zoom, bool dark, uint32_t border_col, uint32_t text_col) {
    const float dotted[2] = { 3.0f, 4.0f };
    const uint32_t edge_col = dark ? 0xFFC8CDD4u : 0xFF202020u;

    // 1. Edges (cubic Bezier segments + arrowheads)
    for (const auto& e : gl.edges) {
        float thick = std::max(1.0f, (1.0f + e.heat * 2.0f) * zoom);
        const size_t n = e.bezier_pts.size();
        for (size_t i = 0; i + 3 < n; i += 3) {
            const auto& p0 = e.bezier_pts[i];
            const auto& p1 = e.bezier_pts[i + 1];
            const auto& p2 = e.bezier_pts[i + 2];
            const auto& p3 = e.bezier_pts[i + 3];
            nui_gfx_draw_cubic_bezier_aa(surf,
                                         ox + p0.x * zoom, oy + p0.y * zoom,
                                         ox + p1.x * zoom, oy + p1.y * zoom,
                                         ox + p2.x * zoom, oy + p2.y * zoom,
                                         ox + p3.x * zoom, oy + p3.y * zoom,
                                         thick, edge_col,
                                         e.dotted ? dotted : nullptr, e.dotted ? 2 : 0, 0.0f);
        }
        if (e.has_arrow) {
            float tx = ox + e.arrow_tip.x * zoom, ty = oy + e.arrow_tip.y * zoom;
            float bx = ox + e.arrow_base.x * zoom, by = oy + e.arrow_base.y * zoom;
            float dx = bx - tx, dy = by - ty;
            float len = std::hypot(dx, dy);
            if (len < 1e-3f) { dx = 0; dy = -8.0f * zoom; len = 8.0f * zoom; }
            float ux = dx / len, uy = dy / len;
            float px = -uy * 4.5f * zoom, py = ux * 4.5f * zoom;
            float alen = 9.0f * zoom;
            float ax = tx + ux * alen, ay = ty + uy * alen;
            float tri[6] = { tx, ty, ax + px, ay + py, ax - px, ay - py };
            nui_gfx_fill_polygon(surf, tri, 3, edge_col);
        }
    }

    // 2. Nodes
    int a = 0, d = 0, lh = 14;
    if (font) nui_gfx_get_font_metrics(font, &a, &d, &lh);
    for (const auto& nd : gl.nodes) {
        int nx = static_cast<int>(ox + nd.x * zoom);
        int ny = static_cast<int>(oy + nd.y * zoom);
        int nw = std::max(4, static_cast<int>(nd.w * zoom));
        int nh = std::max(4, static_cast<int>(nd.h * zoom));
        uint32_t fill = node_heat_fill(nd.heat, dark);
        nui_gfx_fill_round_rect(surf, nx, ny, nw, nh, 4, fill);
        nui_gfx_draw_round_rect(surf, nx, ny, nw, nh, 4, 1, border_col);

        if (font && !nd.label_lines.empty() && nh >= lh) {
            int total_th = static_cast<int>(nd.label_lines.size()) * lh;
            int ty = ny + (nh - total_th) / 2;
            int saved[4];
            nui_gfx_get_clip_rect(surf, &saved[0], &saved[1], &saved[2], &saved[3]);
            int cx1 = std::max(saved[0], nx + 2), cy1 = std::max(saved[1], ny + 2);
            int cx2 = std::min(saved[0] + saved[2], nx + nw - 2);
            int cy2 = std::min(saved[1] + saved[3], ny + nh - 2);
            if (cx2 > cx1 && cy2 > cy1) {
                nui_gfx_set_clip_rect(surf, cx1, cy1, cx2 - cx1, cy2 - cy1);
                for (const auto& line : nd.label_lines) {
                    int tw = 0, th = 0;
                    nui_gfx_measure_text_utf8(font, line.c_str(), &tw, &th);
                    nui_gfx_draw_text_utf8(surf, font, nx + (nw - tw) / 2, ty, line.c_str(), text_col);
                    ty += lh;
                }
            }
            nui_gfx_set_clip_rect(surf, saved[0], saved[1], saved[2], saved[3]);
        }
    }
}
} // namespace

void rebuild_callgraph_for_active(AppState& app) {
    app.callgraph = CallGraphLayout{};
    app.cg_sx = 0;
    app.cg_sy = 0;
    app.cg_needs_center = true;
    if (!app.active_fs || !app.profile.displayed) return;
    build_callgraph_layout(app.active_fs, app.profile.displayed, app.settings, app.show_sample_counts, app.callgraph);
}

void draw_callgraph_view(AppState& app, NuiUiRect r) {
    const NuiUiTheme* th = nui_ui_get_theme(app.ui);
    nui_gfx_fill_round_rect(app.win, r.x, r.y, r.w, r.h, th->radius, th->panel);

    if (app.callgraph.nodes.empty()) {
        nui_ui_draw_text(app.ui, r, "Select a function in the table to view its Graphviz call graph.",
                         nullptr, th->text_dim, NUI_UI_ALIGN_CENTER);
        nui_gfx_draw_round_rect(app.win, r.x, r.y, r.w, r.h, th->radius, 1, th->border);
        return;
    }

    int cw = static_cast<int>(app.callgraph.width * app.cg_zoom);
    int ch = static_cast<int>(app.callgraph.height * app.cg_zoom);
    if (app.cg_needs_center) {
        int est_vp_w = std::max(0, r.w - 2 - (ch > (r.h - 2) ? (th->scrollbar_width + 4) : 0));
        app.cg_sx = (cw > est_vp_w) ? (cw - est_vp_w) / 2 : 0;
        app.cg_sy = 0;
        app.cg_needs_center = false;
    }
    NuiUiRect vp{};
    nui_ui_begin_scroll_2d(app.ui, "callgraph_2d", NuiUiRect{ r.x + 1, r.y + 1, std::max(0, r.w - 2), std::max(0, r.h - 2) },
                           cw, ch, &app.cg_sx, &app.cg_sy, &vp);

    float pad_x = (cw < vp.w) ? static_cast<float>(vp.w - cw) * 0.5f : 0.0f;
    float pad_y = (ch < vp.h) ? static_cast<float>(vp.h - ch) * 0.5f : 0.0f;
    float ox = static_cast<float>(vp.x - app.cg_sx) + pad_x;
    float oy = static_cast<float>(vp.y - app.cg_sy) + pad_y;
    render_callgraph_to_surface(app.win, app.small_font ? app.small_font : app.ui_font,
                                app.callgraph, ox, oy, app.cg_zoom, app.config.dark_theme,
                                th->border, app.config.dark_theme ? 0xFFFFFFFFu : 0xFF101010u);

    // Hit-test clicks on nodes -> jump to caller's source & disassembly
    Caller* clicked_caller = nullptr;
    for (size_t i = 0; i < app.callgraph.nodes.size(); ++i) {
        const auto& nd = app.callgraph.nodes[i];
        NuiUiRect nr = {
            static_cast<int>(ox + nd.x * app.cg_zoom),
            static_cast<int>(oy + nd.y * app.cg_zoom),
            std::max(4, static_cast<int>(nd.w * app.cg_zoom)),
            std::max(4, static_cast<int>(nd.h * app.cg_zoom))
        };
        nui_ui_push_id_int(app.ui, static_cast<int>(i));
        int hov = 0, held = 0;
        if (nui_ui_interact(app.ui, nui_ui_get_id(app.ui, "cgnode"), nr, &hov, &held)) {
            clicked_caller = nd.caller;
        }
        if (hov) {
            nui_gfx_draw_round_rect(app.win, nr.x, nr.y, nr.w, nr.h, 4, 2, th->accent);
        }
        nui_ui_pop_id(app.ui);
    }

    nui_ui_end_scroll_2d(app.ui);
    nui_gfx_draw_round_rect(app.win, r.x, r.y, r.w, r.h, th->radius, 1, th->border);

    if (clicked_caller) {
        app_select_caller(app, clicked_caller);
    }
}

bool save_callgraph_as_png(AppState& app, const std::string& filepath) {
    if (app.callgraph.nodes.empty() || filepath.empty()) return false;
    int w = std::max(64, static_cast<int>(std::ceil(app.callgraph.width)));
    int h = std::max(64, static_cast<int>(std::ceil(app.callgraph.height)));
    NuiWindow* canvas = nui_gfx_create_canvas(w, h);
    if (!canvas) return false;
    nui_gfx_clear(canvas, app.config.dark_theme ? 0xFF1B1E23u : 0xFFFFFFFFu);
    render_callgraph_to_surface(canvas, app.small_font ? app.small_font : app.ui_font,
                                app.callgraph, 0.0f, 0.0f, 1.0f, app.config.dark_theme,
                                app.config.dark_theme ? 0xFF2F343Cu : 0xFF202020u,
                                app.config.dark_theme ? 0xFFFFFFFFu : 0xFF101010u);
    int ok = nui_gfx_save_png(canvas, filepath.c_str());
    nui_gfx_free_canvas(canvas);
    return ok != 0;
}

} // namespace lukesw
