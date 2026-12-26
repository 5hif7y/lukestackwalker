#include "core/app_config.hpp"
#include "core/base64.hpp"
#include "core/callgraph_layout.hpp"
#include "core/disassembler.hpp"
#include "core/profiler_settings.hpp"
#include "core/sample_data.hpp"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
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
    ps.stack_copy_bytes = 24576;
    CHECK(ps.save_as(lsp_path), "save .lsp");

    lukesw::ProfilerSettings ps2;
    CHECK(ps2.load(lsp_path), "load .lsp");
    CHECK(ps == ps2, "loaded ProfilerSettings equals saved");
    // A damaged number in a .lsp fails the load without an exception and keeps the settings.
    {
        std::ifstream whole(lsp_path);
        std::string text((std::istreambuf_iterator<char>(whole)), std::istreambuf_iterator<char>());
        const size_t at = text.find("sampledepth");
        const size_t eol = text.find('\n', at);
        const auto bad_path = std::filesystem::temp_directory_path() / "lukesw_test_bad.lsp";
        std::ofstream(bad_path) << text.substr(0, at) << "sampledepth=many" << text.substr(eol);
        lukesw::ProfilerSettings kept = ps2;
        bool loaded = true;
        try {
            loaded = kept.load(bad_path);
        } catch (...) {
            CHECK(false, "a damaged .lsp throws");
        }
        CHECK(at != std::string::npos && !loaded && kept == ps2, "a damaged .lsp fails and keeps the settings");
        std::filesystem::remove(bad_path);
    }
    CHECK(ps2.stack_copy_bytes == 24576 && ps2.stack_copy_or(8192) == 24576 && lukesw::ProfilerSettings{}.stack_copy_or(8192) == 8192, "stack copy bytes saved and defaulted");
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

    // Inclusive: every sample has main and caller_a in its stack, once each,
    // recursion included.
    {
        auto& fns = pd.displayed->function_samples;
        CHECK(fns[lukesw::function_key("app", "main")].inclusive_count == 3 &&
              fns[lukesw::function_key("app", "main")].sample_count == 0, "main: 3 inclusive, 0 own");
        lukesw::ProfileData rec;
        std::vector<lukesw::StackFrame> recursive = {{0x10, 0x10, 4, "fib", "", "app", 0}, {0x10, 0x10, 4, "fib", "", "app", 0}, {0x20, 0x20, 4, "main", "", "app", 0}};
        rec.record_callstack(1, recursive);
        CHECK(rec.thread_samples[1].function_samples[lukesw::function_key("app", "fib")].inclusive_count == 1, "fib twice in one stack counts once");
    }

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
    CHECK(pd.save_lsd(lsd_path), "save .lsd");
    lukesw::ProfileData pd2;
    CHECK(pd2.load_lsd(lsd_path), "load .lsd");
    CHECK(pd2.thread_samples.size() == 2, "2 threads reloaded from .lsd");
    CHECK(pd2.target_process_memory.size() == 1, "memory dump reloaded from .lsd");

    // A damaged .lsd fails to load and leaves the profile loaded before it as it was.
    {
        std::ifstream whole(lsd_path);
        std::string text((std::istreambuf_iterator<char>(whole)), std::istreambuf_iterator<char>());
        const auto cut_path = std::filesystem::temp_directory_path() / "lukesw_test_cut.lsd";
        std::ofstream(cut_path) << text.substr(0, text.size() / 2);
        CHECK(!pd2.load_lsd(cut_path), "half a .lsd does not load");
        CHECK(pd2.thread_samples.size() == 2 && pd2.displayed != nullptr, "the profile before it is kept");
        std::string negative = text;
        const size_t lines_at = negative.find("Lines ");
        if (lines_at != std::string::npos) negative.replace(lines_at, 6, "Lines -");
        std::ofstream(cut_path) << negative;
        CHECK(lines_at != std::string::npos && !pd2.load_lsd(cut_path), "a negative count does not load");
        std::ofstream(cut_path) << "Luke_Stackwalker_Data_(LSD)_file_version 99\n";
        CHECK(!pd2.load_lsd(cut_path), "a version from the future does not load");
        // A function whose max_line is past any source: refused, not looped over for billions.
        {
            std::istringstream lines(text);
            std::string out, line;
            int at = -1, n = 0;
            while (std::getline(lines, line)) {
                // A value a line: the three times, the name, file and module, the count, then max_line.
                if (line.rfind("Function_samples", 0) == 0 && at < 0) at = n + 8;
                if (n == at) line = "2147483647";
                out += line + "\n";
                ++n;
            }
            std::ofstream(cut_path) << out;
            CHECK(at > 0 && !pd2.load_lsd(cut_path), "a max_line past any source does not load");
        }
        // A count of lines larger than the file: refused once the values run out.
        {
            const size_t lines_at = text.find("Lines ");
            std::ofstream(cut_path) << text.substr(0, lines_at) << "Lines 99999999\n1 2 3\n";
            CHECK(lines_at != std::string::npos && !pd2.load_lsd(cut_path), "a count past the values does not load");
        }
        std::filesystem::remove(cut_path);
    }
    std::filesystem::remove(lsd_path);

    // 3b. Two functions of one name in two modules stay two, through .lsd v4,
    // and a file of version 3 still loads.
    {
        lukesw::ProfileData twins;
        std::vector<lukesw::StackFrame> in_a = {{0x1004, 0x1000, 16, "helper", "", "liba.so", 0}, {0x2004, 0x2000, 16, "main", "", "app", 0}};
        std::vector<lukesw::StackFrame> in_b = {{0x3004, 0x3000, 16, "helper", "", "libb.so", 0}, {0x2004, 0x2000, 16, "main", "", "app", 0}};
        twins.record_callstack(7, in_a);
        twins.record_callstack(7, in_b);
        twins.record_callstack(7, in_b);
        auto& fns = twins.thread_samples[7].function_samples;
        CHECK(fns.size() == 3, "helper of liba, helper of libb and main");
        CHECK(fns[lukesw::function_key("liba.so", "helper")].sample_count == 1 &&
              fns[lukesw::function_key("libb.so", "helper")].sample_count == 2, "each helper keeps its own samples");
        const auto twins_path = std::filesystem::temp_directory_path() / "lukesw_test_twins.lsd";
        CHECK(twins.save_lsd(twins_path), "save .lsd");
        lukesw::ProfileData back;
        CHECK(back.load_lsd(twins_path), "load .lsd");
        auto& loaded = back.thread_samples[7].function_samples;
        const auto& helper_b = loaded[lukesw::function_key("libb.so", "helper")];
        CHECK(loaded.size() == 3 && helper_b.sample_count == 2, "both helpers come back");
        CHECK(loaded[lukesw::function_key("app", "main")].inclusive_count == 3, "inclusive comes back from .lsd");
        CHECK(helper_b.callgraph.size() == 2 && helper_b.callgraph.back().function_sample &&
              helper_b.callgraph.back().function_sample->function_name == "main" &&
              helper_b.callgraph.back().function_sample->module_name == "app" &&
              helper_b.callgraph.back().calls_from_here.size() == 1 &&
              helper_b.callgraph.back().calls_from_here.front().target == &helper_b.callgraph.front(),
              "the caller of libb's helper is main, calling into it");
        std::filesystem::remove(twins_path);

        const auto v3_path = std::filesystem::temp_directory_path() / "lukesw_test_v3.lsd";
        {
            std::ofstream v3(v3_path);
            v3 << "Luke_Stackwalker_Data_(LSD)_file_version 3\nSamples_are_from_X86 0\nThreads 1\nThread_ID 9\n"
                  "Total_Samples 2\nFunction_samples 2\nKernelTime 0\nUserTime 0\nRunningTime 0\n"
                  "zeta\n\nm\n2\n-1\n2147483647\nalpha\n\nm\n0\n-1\n2147483647\n"
                  "Callers 2\nzeta\n2\n-1\nalpha\n2\n-1\nCallers 1\nalpha\n0\n-1\n"
                  "Callees 0\nCallees 1\n2\n0\nCallees 0\n"
                  "Files 0\nTop-of-stack-IP-samples 0\nMemory_dumps 0\n";
        }
        lukesw::ProfileData old;
        CHECK(old.load_lsd(v3_path), "load .lsd v3");
        auto& zeta = old.thread_samples[9].function_samples[lukesw::function_key("m", "zeta")];
        CHECK(zeta.sample_count == 2 && zeta.callgraph.size() == 2 &&
              zeta.callgraph.back().function_sample->function_name == "alpha" &&
              zeta.callgraph.back().calls_from_here.size() == 1 &&
              zeta.callgraph.back().calls_from_here.front().target == &zeta.callgraph.front(),
              "v3 callers and callees keep the order of the file");
        std::filesystem::remove(v3_path);
    }

    // 4. Zydis x86-64 disassembly
    lukesw::DisasmResult dis;
    CHECK(lukesw::disassemble_function(pd, "hot_func", "app", dis), "disassemble_function succeeds");
    CHECK(dis.lines.size() == 5, "5 x86-64 instructions decoded (push/mov/mov/pop/ret)");
    CHECK(dis.max_samples == 3, "IP sample at 0x401004 matched disassembled instruction");

    // 5. Graphviz call graph layout
#ifdef LUKESW_HAS_GRAPHVIZ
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
#endif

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
