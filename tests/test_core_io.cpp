#include "core/app_config.hpp"
#include "core/base64.hpp"
#include "core/callgraph_layout.hpp"
#include "core/disassembler.hpp"
#include "core/profiler_settings.hpp"
#include "core/sample_data.hpp"
#include <cstdio>
#include <fstream>
#include <filesystem>

static int checks = 0, failures = 0;
#define CHECK(cond, msg) do { checks++; if (!(cond)) { failures++; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg)); } } while (0)

int main() {
    // 1. Base64 roundtrip
    const uint8_t raw[] = { 0x55, 0x48, 0x89, 0xE5, 0xB8, 0x2A, 0x00, 0x00, 0x00, 0x5D, 0xC3 }; // push rbp; mov rbp,rsp; mov eax,42; pop rbp; ret
    std::string enc = lukesw::base64_encode(raw, sizeof(raw));
    std::vector<uint8_t> dec;
    CHECK(lukesw::base64_decode(enc, dec), "base64 decode succeeds");
    CHECK(dec.size() == sizeof(raw), "base64 decoded size matches");
    CHECK(std::equal(dec.begin(), dec.end(), raw), "base64 bytes match");

    // 2. ProfilerSettings .lsp roundtrip
    const auto lsp_path = std::filesystem::temp_directory_path() / "lukesw_test_settings.lsp";
    lukesw::ProfilerSettings ps;
    ps.attach_to_process = false;
    ps.executable = "/usr/bin/dummy";
    ps.command_line_args = "--fast --threads 4";
    ps.current_directory = "/tmp";
    ps.sample_depth = 16;
    ps.sampling_start_delay = 2;
    ps.sampling_time = 10;
    ps.sample_freq_hz = 1999;
    ps.backend = lukesw::SamplingBackend::PerfEvent;
    ps.debug_info_paths.push_back("/usr/lib/debug");
    ps.symbol_abbreviations["std::__cxx11::basic_string<char>"] = "std::string";
    ps.environment_variables["FOO_BAR"] = "baz=1";
    CHECK(ps.save_as(lsp_path), "save .lsp");

    lukesw::ProfilerSettings ps2;
    CHECK(ps2.load(lsp_path), "load .lsp");
    CHECK(ps == ps2, "loaded ProfilerSettings equals saved");
    CHECK(ps2.do_abbreviations("void foo(std::__cxx11::basic_string<char>)") == "void foo(std::string)",
          "symbol abbreviations applied");
    std::filesystem::remove(lsp_path);

    // 3. ProfileData callstacks + multi-thread aggregation + .lsd roundtrip
    lukesw::ProfileData pd;
    std::vector<lukesw::StackFrame> s1 = {
        { 0x401004, 0x401000, sizeof(raw), "hot_func", "/src/hot.cpp", "app", 42 },
        { 0x401100, 0x401080, 128, "caller_a", "/src/main.cpp", "app", 18 },
        { 0x401200, 0x401180, 128, "main", "/src/main.cpp", "app", 5 },
    };
    pd.record_callstack(1001, s1);
    pd.record_callstack(1001, s1);
    pd.record_callstack(1002, s1);
    pd.thread_samples[1001].user_time_ms = 250;
    pd.thread_samples[1002].user_time_ms = 100;
    pd.add_memory_block(0x401000, "hot_func", "app", std::vector<uint8_t>(raw, raw + sizeof(raw)));
    pd.select_thread(1001, true);
    pd.select_thread(1002, true);
    pd.sort_all_threads();
    pd.produce_display_data();
    CHECK(pd.displayed != nullptr, "displayed sample info exists");
    CHECK(pd.displayed->total_samples == 3, "summed samples across 2 threads == 3");
    CHECK(!pd.displayed->sorted_function_samples.empty() &&
          pd.displayed->sorted_function_samples[0]->function_name == "hot_func",
          "hot_func ranked #1");

    // Whole call paths, outermost first, per thread.
    CHECK(pd.thread_samples[1001].folded_stacks.size() == 1 &&
          pd.thread_samples[1001].folded_stacks["main;caller_a;hot_func"] == 2, "folded path of tid 1001 counts 2 samples");
    const auto folded_path = std::filesystem::temp_directory_path() / "lukesw_test.folded";
    CHECK(pd.save_folded(folded_path) == 2, "2 folded lines, one per thread");
    {
        std::ifstream in(folded_path);
        std::string first, second;
        std::getline(in, first);
        std::getline(in, second);
        CHECK(first == "tid 1001;main;caller_a;hot_func 2" && second == "tid 1002;main;caller_a;hot_func 1", "folded lines");
    }
    std::filesystem::remove(folded_path);

    const auto lsd_path = std::filesystem::temp_directory_path() / "lukesw_test_profile.lsd";
    CHECK(pd.save_lsd(lsd_path), "save .lsd v3");
    lukesw::ProfileData pd2;
    CHECK(pd2.load_lsd(lsd_path), "load .lsd v3");
    CHECK(pd2.thread_samples.size() == 2, "2 threads reloaded from .lsd");
    CHECK(pd2.target_process_memory.size() == 1, "memory dump reloaded from .lsd");
    std::filesystem::remove(lsd_path);

    // 4. Zydis x86-64 disassembly
    lukesw::DisasmResult dis;
    CHECK(lukesw::disassemble_function(pd, "hot_func", "app", dis), "disassemble_function succeeds");
    CHECK(dis.lines.size() == 5, "5 x86-64 instructions decoded (push/mov/mov/pop/ret)");
    CHECK(dis.max_samples == 3, "IP sample at 0x401004 matched disassembled instruction");

    // 5. Graphviz call graph layout
    lukesw::CallGraphLayout gl;
    auto* hot = pd.displayed->sorted_function_samples[0];
    CHECK(lukesw::build_callgraph_layout(hot, pd.displayed, ps, false, gl), "Graphviz dot layout succeeds");
    CHECK(gl.nodes.size() == 3, "3 nodes in call graph (hot_func, caller_a, main)");
    CHECK(gl.edges.size() == 2, "2 edges in call graph");
    CHECK(gl.width > 50.0f && gl.height > 50.0f, "Graphviz bounding box valid");
    bool nodes_sized = true;
    for (const auto& nd : gl.nodes) {
        if (nd.w < 20.0f || nd.h < 10.0f) nodes_sized = false;
    }
    CHECK(nodes_sized, "Graphviz nodes have non-zero width and height");

    // 6. AppConfig roundtrip
    const auto cfg_path = std::filesystem::temp_directory_path() / "lukesw_test_cfg.ini";
    lukesw::AppConfig cfg;
    cfg.window_w = 1400;
    cfg.show_sample_counts = true;
    cfg.add_mru("/tmp/a.lsd");
    cfg.add_mru("/tmp/b.lsp");
    CHECK(cfg.save(cfg_path), "save AppConfig");
    lukesw::AppConfig cfg2;
    CHECK(cfg2.load(cfg_path), "load AppConfig");
    CHECK(cfg2.window_w == 1400 && cfg2.show_sample_counts && cfg2.mru_files.size() == 2,
          "reloaded AppConfig matches");
    std::filesystem::remove(cfg_path);

    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
