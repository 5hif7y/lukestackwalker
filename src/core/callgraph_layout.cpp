#include "core/callgraph_layout.hpp"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <graphviz/gvc.h>
#include <unordered_map>

namespace lukesw {

namespace {
std::vector<std::string> split_lines(const std::string& s) {
    std::vector<std::string> res;
    size_t start = 0;
    while (start <= s.size()) {
        auto nl = s.find('\n', start);
        if (nl == std::string::npos) {
            res.push_back(s.substr(start));
            break;
        }
        res.push_back(s.substr(start, nl - start));
        start = nl + 1;
    }
    return res;
}
} // namespace

bool build_callgraph_layout(FunctionSample* fs,
                            const ThreadSampleInfo* displayed,
                            const ProfilerSettings& settings,
                            bool show_sample_counts,
                            CallGraphLayout& out) {
    out = CallGraphLayout{};
    if (!fs || !displayed || fs->callgraph.empty()) return false;

    GVC_t* gvc = gvContext();
    if (!gvc) return false;

    char gname[] = "callgraph";
    Agraph_t* g = agopen(gname, Agdirected, nullptr);
    if (!g) {
        gvFreeContext(gvc);
        return false;
    }

    int total_samples = std::max(1, displayed->total_samples - displayed->ignored_samples());
    int denom_fs = std::max(1, fs->sample_count);

    std::unordered_map<Caller*, Agnode_t*> node_map;
    std::unordered_map<Caller*, std::vector<std::string>> label_map;

    int idx = 0;
    for (auto it = fs->callgraph.begin(); it != fs->callgraph.end(); ++it, ++idx) {
        Caller* c = &(*it);
        if (!c->function_sample) continue;
        if (settings.stop_at_pc_outside_modules && c->function_sample->module_name.empty()) continue;

        char samples_buf[64];
        int sc = (it == fs->callgraph.begin()) ? fs->sample_count : c->sample_count;
        if (show_sample_counts) {
            std::snprintf(samples_buf, sizeof(samples_buf), "%d", sc);
        } else {
            double pct = 100.0 * static_cast<double>(sc) / static_cast<double>(total_samples);
            std::snprintf(samples_buf, sizeof(samples_buf), "%.1f%%", pct);
        }

        std::string short_fn = settings.do_abbreviations(c->function_sample->function_name);
        if (short_fn.size() > 72) short_fn = short_fn.substr(0, 69) + "...";

        std::string label;
        if (it == fs->callgraph.begin()) {
            label = short_fn + "\nsamples: " + samples_buf;
        } else {
            std::string loc;
            if (!c->function_sample->file_name.empty()) {
                loc = std::filesystem::path(c->function_sample->file_name).filename().string();
            } else {
                loc = c->function_sample->module_name;
            }
            char line_buf[128];
            std::snprintf(line_buf, sizeof(line_buf), "line: %d  samples: %s", c->line_number, samples_buf);
            label = short_fn + "\n" + loc + "\n" + line_buf;
        }

        char id_buf[32];
        std::snprintf(id_buf, sizeof(id_buf), "n%d", idx);
        Agnode_t* agn = agnode(g, id_buf, 1);
        agsafeset(agn, const_cast<char*>("label"), const_cast<char*>(label.c_str()), const_cast<char*>(""));
        agsafeset(agn, const_cast<char*>("shape"), const_cast<char*>("box"), const_cast<char*>(""));
        agsafeset(agn, const_cast<char*>("fontsize"), const_cast<char*>("12"), const_cast<char*>(""));
        agsafeset(agn, const_cast<char*>("fontname"), const_cast<char*>("Sans"), const_cast<char*>(""));

        node_map[c] = agn;
        label_map[c] = split_lines(label);
    }

    struct EdgeRec {
        Agedge_t* age;
        int count;
    };
    std::vector<EdgeRec> edges;
    for (auto& c : fs->callgraph) {
        auto nit = node_map.find(&c);
        if (nit == node_map.end()) continue;
        for (const auto& call : c.calls_from_here) {
            auto tit = node_map.find(call.target);
            if (tit == node_map.end()) continue;
            Agedge_t* age = agedge(g, nit->second, tit->second, nullptr, 1);
            if (age) edges.push_back(EdgeRec{ age, call.count });
        }
    }

    if (gvLayout(gvc, g, "dot") != 0) {
        agclose(g);
        gvFreeContext(gvc);
        return false;
    }

    const boxf gbb = GD_bb(g);
    constexpr float kPad = 24.0f;
    const float gw = static_cast<float>(gbb.UR.x - gbb.LL.x);
    const float gh = static_cast<float>(gbb.UR.y - gbb.LL.y);
    out.width = gw + 2.0f * kPad;
    out.height = gh + 2.0f * kPad;

    auto to_x = [&](double gx) -> float { return static_cast<float>(gx - gbb.LL.x) + kPad; };
    auto to_y = [&](double gy) -> float { return static_cast<float>(gbb.UR.y - gy) + kPad; };

    for (const auto& er : edges) {
        splines* sp = ED_spl(er.age);
        if (!sp) continue;
        float heat = std::clamp(static_cast<float>(er.count) / static_cast<float>(denom_fs), 0.0f, 1.0f);
        for (size_t s = 0; s < static_cast<size_t>(sp->size); ++s) {
            const bezier& bz = sp->list[s];
            GraphEdgeLayout el;
            el.heat = heat;
            el.dotted = (heat < 0.08f);
            el.bezier_pts.reserve(static_cast<size_t>(bz.size));
            for (size_t p = 0; p < static_cast<size_t>(bz.size); ++p) {
                el.bezier_pts.push_back(GraphPoint{ to_x(bz.list[p].x), to_y(bz.list[p].y) });
            }
            if (bz.eflag && bz.size > 0) {
                el.has_arrow = true;
                el.arrow_tip = GraphPoint{ to_x(bz.ep.x), to_y(bz.ep.y) };
                el.arrow_base = el.bezier_pts.back();
            }
            out.edges.push_back(std::move(el));
        }
    }

    for (auto& c : fs->callgraph) {
        auto nit = node_map.find(&c);
        if (nit == node_map.end()) continue;
        Agnode_t* agn = nit->second;
        const pointf pos = ND_coord(agn);
        double nw_pts = ND_lw(agn) + ND_rw(agn);
        if (nw_pts <= 0.0) nw_pts = ND_width(agn) * 72.0;
        double nh_pts = ND_ht(agn);
        if (nh_pts <= 0.0) nh_pts = ND_height(agn) * 72.0;
        GraphNodeLayout nl;
        nl.caller = &c;
        nl.w = static_cast<float>(nw_pts);
        nl.h = static_cast<float>(nh_pts);
        nl.x = to_x(pos.x - nw_pts * 0.5);
        nl.y = to_y(pos.y + nh_pts * 0.5);
        nl.heat = std::clamp(static_cast<float>(c.sample_count) / static_cast<float>(denom_fs), 0.0f, 1.0f);
        nl.label_lines = label_map[&c];
        out.nodes.push_back(std::move(nl));
    }

    gvFreeLayout(gvc, g);
    agclose(g);
    gvFreeContext(gvc);
    return !out.nodes.empty();
}

} // namespace lukesw
