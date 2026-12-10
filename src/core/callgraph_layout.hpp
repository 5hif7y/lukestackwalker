#pragma once
#include "core/profiler_settings.hpp"
#include "core/sample_data.hpp"
#include <string>
#include <vector>

namespace lukesw {

struct GraphPoint {
    float x = 0.0f;
    float y = 0.0f;
};

struct GraphNodeLayout {
    Caller* caller = nullptr;
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    std::vector<std::string> label_lines;
    float heat = 0.0f; // 0..1 proportion of top-of-stack samples
};

struct GraphEdgeLayout {
    // Cubic Bezier control points (3*k + 1 points: P0, C1, C2, P3, C4, C5, P6, ...)
    std::vector<GraphPoint> bezier_pts;
    bool has_arrow = false;
    GraphPoint arrow_tip;
    GraphPoint arrow_base;
    float heat = 0.0f; // 0..1
    bool dotted = false;
};

struct CallGraphLayout {
    float width = 0.0f;
    float height = 0.0f;
    std::vector<GraphNodeLayout> nodes;
    std::vector<GraphEdgeLayout> edges;
};

// Computes a directed call-graph layout for `fs` using Graphviz (`dot` via libgvc/libcgraph).
bool build_callgraph_layout(FunctionSample* fs,
                            const ThreadSampleInfo* displayed,
                            const ProfilerSettings& settings,
                            bool show_sample_counts,
                            CallGraphLayout& out);

} // namespace lukesw
