#include "core/sample_data.hpp"
#include "core/base64.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace lukesw {

namespace {
void sort_thread(ThreadSampleInfo& tsi) {
    tsi.sorted_function_samples.clear();
    tsi.sorted_function_samples.reserve(tsi.function_samples.size());
    for (auto& [_, fs] : tsi.function_samples) {
        if (fs.sample_count > 0 || fs.inclusive_count > 0) tsi.sorted_function_samples.push_back(&fs);
    }
    std::sort(tsi.sorted_function_samples.begin(), tsi.sorted_function_samples.end(),
              [](const FunctionSample* a, const FunctionSample* b) {
                  if (a->sample_count != b->sample_count) return a->sample_count > b->sample_count;
                  return a->function_name < b->function_name;
              });
}

void copy_callees(Caller* src, Caller* dst, FunctionSample* dst_fs) {
    for (const auto& sc : src->calls_from_here) {
        if (!sc.target || !sc.target->function_sample) continue;
        bool found = false;
        for (auto& dc : dst->calls_from_here) {
            if (dc.target && dc.target->function_sample &&
                dc.target->function_sample->function_name == sc.target->function_sample->function_name &&
                dc.target->function_sample->file_name == sc.target->function_sample->file_name &&
                dc.target->function_sample->module_name == sc.target->function_sample->module_name &&
                dc.target->line_number == sc.target->line_number) {
                dc.count += sc.count;
                found = true;
                break;
            }
        }
        if (!found) {
            for (auto& c : dst_fs->callgraph) {
                if (c.function_sample &&
                    c.function_sample->function_name == sc.target->function_sample->function_name &&
                    c.function_sample->file_name == sc.target->function_sample->file_name &&
                    c.function_sample->module_name == sc.target->function_sample->module_name &&
                    c.line_number == sc.target->line_number) {
                    dst->calls_from_here.push_back(Call{ &c, sc.count });
                    break;
                }
            }
        }
    }
}

std::string strip_eol(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

bool read_line_trimmed(std::istream& in, std::string& out) {
    if (!std::getline(in, out)) return false;
    out = strip_eol(std::move(out));
    return true;
}

bool expect_word(std::istream& in, const char* expected) {
    std::string w;
    if (!(in >> w)) return false;
    return w == expected;
}

void skip_rest_of_line(std::istream& in) {
    std::string dummy;
    std::getline(in, dummy);
}
} // namespace

int ThreadSampleInfo::ignored_samples() const noexcept {
    int ignored = 0;
    for (const FunctionSample* fs : sorted_function_samples) {
        if (fs->ignored_from_display) ignored += fs->sample_count;
    }
    return ignored;
}

void ProfileData::clear() {
    thread_samples.clear();
    target_process_memory.clear();
    summed_display = ThreadSampleInfo{};
    displayed = nullptr;
    dirty_unsaved = false;
}

bool ProfileData::has_memory_block(uint64_t func_start) const {
    return target_process_memory.find(func_start) != target_process_memory.end();
}

void ProfileData::add_memory_block(uint64_t func_start, std::string symbol, std::string module, std::vector<uint8_t> bytes) {
    auto& blk = target_process_memory[func_start];
    blk.start = func_start;
    blk.symbol = std::move(symbol);
    blk.module = std::move(module);
    blk.mem = std::move(bytes);
}

namespace {
// ';' separates the frames of a folded path and a line ends it: a name keeps neither.
void append_folded_name(std::string& out, const std::string& name) {
    for (char ch : name) out += (ch == ';' || ch == '\n' || ch == '\r') ? '_' : ch;
}
} // namespace

std::string function_key(const std::string& module_name, const std::string& function_name) {
    std::string key;
    key.reserve(module_name.size() + 1 + function_name.size());
    key += module_name;
    key += '\x1f'; // in neither a path nor a symbol
    key += function_name;
    return key;
}

void ProfileData::record_callstack(uint32_t tid, const std::vector<StackFrame>& frames) {
    if (frames.empty()) return;
    ThreadSampleInfo& tsi = thread_samples[tid];
    tsi.total_samples++;

    FunctionSample* first_entry = nullptr;
    Caller* prev_caller = nullptr;
    std::vector<const std::string*> path; // innermost first
    std::vector<FunctionSample*> in_stack;  // each function of the sample once, for inclusive_count

    for (size_t idx = 0; idx < frames.size(); ++idx) {
        const StackFrame& fr = frames[idx];
        if (fr.pc == 0) continue;

        std::string name = fr.function_name;
        if (name.empty()) {
            char buf[256];
            if (!fr.module_name.empty()) {
                std::snprintf(buf, sizeof(buf), "%s : 0x%llx",
                              fr.module_name.c_str(), static_cast<unsigned long long>(fr.pc));
            } else {
                std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(fr.pc));
            }
            name = buf;
        }

        if (idx == 0) {
            tsi.top_of_stack_ip_samples[fr.pc]++;
        }

        const std::string key = function_key(fr.module_name, name);
        auto it = tsi.function_samples.find(key);
        if (it == tsi.function_samples.end()) {
            FunctionSample fs;
            fs.function_name = name;
            fs.module_name = fr.module_name;
            if (fr.line_number > 0) {
                fs.min_line = fr.line_number;
                fs.max_line = fr.line_number;
            }
            auto [ins, _] = tsi.function_samples.emplace(key, std::move(fs));
            it = ins;
            Caller self_caller;
            self_caller.function_sample = &it->second;
            it->second.callgraph.push_back(std::move(self_caller));
            tsi.caller_index.emplace(CallerKey{&it->second, &it->second, -1}, &it->second.callgraph.front());
        }

        FunctionSample& fs = it->second;
        path.push_back(&fs.function_name);
        if (std::find(in_stack.begin(), in_stack.end(), &fs) == in_stack.end()) {
            in_stack.push_back(&fs);
            fs.inclusive_count++;
        }
        if (fs.file_name.empty() && !fr.file_name.empty()) fs.file_name = fr.file_name;
        if (fr.line_number > 0) {
            if (fr.line_number < fs.min_line) fs.min_line = fr.line_number;
            if (fr.line_number > fs.max_line) fs.max_line = fr.line_number;
        }

        if (idx == 0) {
            fs.sample_count++;
            fs.callgraph.front().sample_count++;
            first_entry = &fs;
            prev_caller = &fs.callgraph.front();
        } else if (first_entry) {
            Caller*& pc = tsi.caller_index[CallerKey{first_entry, &fs, fr.line_number}];
            if (!pc) {
                Caller c;
                c.function_sample = &fs;
                c.line_number = fr.line_number;
                first_entry->callgraph.push_back(std::move(c));
                pc = &first_entry->callgraph.back();
            }
            pc->sample_count++;

            Call*& edge = tsi.call_index[CallKey{pc, prev_caller}];
            if (!edge) {
                pc->calls_from_here.push_back(Call{ prev_caller, 0 });
                edge = &pc->calls_from_here.back();
            }
            edge->count++;
            prev_caller = pc;
        }

        if (idx == 0 && !fr.file_name.empty() && fr.line_number > 0) {
            auto& fli = tsi.line_samples[fr.file_name];
            if (fli.file_name.empty()) fli.file_name = fr.file_name;
            if (fli.line_samples.size() <= static_cast<size_t>(fr.line_number)) {
                fli.line_samples.resize(static_cast<size_t>(fr.line_number) + 1);
            }
            fli.line_samples[static_cast<size_t>(fr.line_number)].sample_count++;
        }
    }

    if (!path.empty()) {
        std::string key;
        for (auto it = path.rbegin(); it != path.rend(); ++it) {
            if (!key.empty()) key += ';';
            append_folded_name(key, **it);
        }
        tsi.folded_stacks[key]++;
    }
}

int ProfileData::save_folded(const std::filesystem::path& path) const {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return -1;
    int lines = 0;
    for (const auto& [tid, tsi] : thread_samples) {
        for (const auto& [stack, count] : tsi.folded_stacks) {
            std::fprintf(f, "tid %u;%s %d\n", tid, stack.c_str(), count);
            ++lines;
        }
    }
    return std::fclose(f) == 0 ? lines : -1;
}

void ProfileData::select_thread(uint32_t tid, bool selected) {
    auto it = thread_samples.find(tid);
    if (it != thread_samples.end()) it->second.selected_for_display = selected;
}

void ProfileData::sort_all_threads() {
    for (auto& [_, tsi] : thread_samples) sort_thread(tsi);
}

void ProfileData::produce_display_data() {
    ThreadSampleInfo* only = nullptr;
    int n_sel = 0;
    for (auto& [_, tsi] : thread_samples) {
        if (tsi.selected_for_display) {
            n_sel++;
            only = &tsi;
        }
    }
    if (n_sel == 0) {
        displayed = nullptr;
        return;
    }
    if (n_sel == 1) {
        displayed = only;
        sort_thread(*displayed);
        return;
    }

    summed_display = ThreadSampleInfo{};
    for (auto& [_, tsi] : thread_samples) {
        if (!tsi.selected_for_display) continue;
        summed_display.total_samples += tsi.total_samples;
        summed_display.kernel_time_ms += tsi.kernel_time_ms;
        summed_display.user_time_ms += tsi.user_time_ms;
        summed_display.running_time_ms = std::max(summed_display.running_time_ms, tsi.running_time_ms);

        for (const auto& [ip, cnt] : tsi.top_of_stack_ip_samples) {
            summed_display.top_of_stack_ip_samples[ip] += cnt;
        }
        for (const auto& [name, fs] : tsi.function_samples) {
            auto& dst = summed_display.function_samples[name];
            dst.function_name = fs.function_name;
            if (dst.file_name.empty()) dst.file_name = fs.file_name;
            if (dst.module_name.empty()) dst.module_name = fs.module_name;
            dst.sample_count += fs.sample_count;
            dst.inclusive_count += fs.inclusive_count;
            if (fs.max_line > dst.max_line) dst.max_line = fs.max_line;
            if (fs.min_line < dst.min_line) dst.min_line = fs.min_line;
        }
        for (const auto& [fname, fli] : tsi.line_samples) {
            auto& dst = summed_display.line_samples[fname];
            dst.file_name = fli.file_name;
            if (dst.line_samples.size() < fli.line_samples.size()) {
                dst.line_samples.resize(fli.line_samples.size());
            }
            for (size_t i = 0; i < fli.line_samples.size(); ++i) {
                dst.line_samples[i].sample_count += fli.line_samples[i].sample_count;
            }
        }
    }

    // Pass 2: sum callgraph Caller nodes
    for (auto& [_, tsi] : thread_samples) {
        if (!tsi.selected_for_display) continue;
        for (auto& [name, src_fs] : tsi.function_samples) {
            FunctionSample& dst_fs = summed_display.function_samples[name];
            for (const auto& sc : src_fs.callgraph) {
                if (!sc.function_sample) continue;
                bool found = false;
                for (auto& dc : dst_fs.callgraph) {
                    if (dc.function_sample &&
                        dc.function_sample->function_name == sc.function_sample->function_name &&
                        dc.function_sample->module_name == sc.function_sample->module_name &&
                        dc.line_number == sc.line_number) {
                        dc.sample_count += sc.sample_count;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    Caller c;
                    c.line_number = sc.line_number;
                    c.sample_count = sc.sample_count;
                    c.function_sample = &summed_display.function_samples[function_key(*sc.function_sample)];
                    dst_fs.callgraph.push_back(std::move(c));
                }
            }
        }
    }

    // Pass 3: sum Call edges
    for (auto& [_, tsi] : thread_samples) {
        if (!tsi.selected_for_display) continue;
        for (auto& [name, src_fs] : tsi.function_samples) {
            FunctionSample& dst_fs = summed_display.function_samples[name];
            for (auto& sc : src_fs.callgraph) {
                if (!sc.function_sample) continue;
                for (auto& dc : dst_fs.callgraph) {
                    if (dc.function_sample &&
                        dc.function_sample->function_name == sc.function_sample->function_name &&
                        dc.function_sample->module_name == sc.function_sample->module_name &&
                        dc.line_number == sc.line_number) {
                        copy_callees(&sc, &dc, &dst_fs);
                        break;
                    }
                }
            }
        }
    }

    displayed = &summed_display;
    sort_thread(*displayed);
}

bool ProfileData::save_lsd(const std::filesystem::path& path) {
    std::ofstream out(path, std::ios::out | std::ios::trunc);
    if (!out) return false;

    out << "Luke_Stackwalker_Data_(LSD)_file_version " << LSD_FILEVERSION << "\n";
    out << "Samples_are_from_X86 " << (samples_are_from_x86 ? 1 : 0) << "\n";
    out << "Threads " << thread_samples.size() << "\n";

    for (auto& [tid, tsi] : thread_samples) {
        out << "Thread_ID " << tid << "\n";
        out << "Total_Samples " << tsi.total_samples << "\n";
        out << "Function_samples " << tsi.function_samples.size() << "\n";
        out << "KernelTime " << tsi.kernel_time_ms << "\n";
        out << "UserTime " << tsi.user_time_ms << "\n";
        out << "RunningTime " << tsi.running_time_ms << "\n";

        for (const auto& [_, fs] : tsi.function_samples) {
            out << fs.function_name << "\n";
            out << fs.file_name << "\n";
            out << fs.module_name << "\n";
            out << fs.sample_count << "\n";
            out << fs.max_line << "\n";
            out << fs.min_line << "\n";
            out << fs.inclusive_count << "\n";
        }
        std::map<const FunctionSample*, int> place;
        for (const auto& [_, fs] : tsi.function_samples) place.emplace(&fs, static_cast<int>(place.size()));
        for (auto& [_, fs] : tsi.function_samples) {
            out << "Callers " << fs.callgraph.size() << "\n";
            int ord = 0;
            for (auto& c : fs.callgraph) {
                auto at = place.find(c.function_sample);
                out << (at != place.end() ? at->second : -1) << "\n";
                out << c.sample_count << "\n";
                out << c.line_number << "\n";
                c.ordinal_for_saving = ord++;
            }
        }
        for (auto& [_, fs] : tsi.function_samples) {
            for (auto& c : fs.callgraph) {
                out << "Callees " << c.calls_from_here.size() << "\n";
                for (const auto& cl : c.calls_from_here) {
                    out << cl.count << "\n";
                    out << (cl.target ? cl.target->ordinal_for_saving : 0) << "\n";
                }
            }
        }
        out << "Files " << tsi.line_samples.size() << "\n";
        for (const auto& [fname, fli] : tsi.line_samples) {
            out << fname << "\n";
            out << "Lines " << fli.line_samples.size() << "\n";
            for (const auto& li : fli.line_samples) out << li.sample_count << " ";
            out << "\n";
        }
        out << "Top-of-stack-IP-samples " << tsi.top_of_stack_ip_samples.size() << "\n";
        for (const auto& [ip, cnt] : tsi.top_of_stack_ip_samples) {
            out << ip << " " << cnt << "\n";
        }
    }

    out << "Memory_dumps " << target_process_memory.size() << "\n";
    for (const auto& [_, dump] : target_process_memory) {
        out << "Name " << dump.symbol << "\n";
        out << "Module " << dump.module << "\n";
        out << "Address " << dump.start << "\n";
        out << "Size " << dump.mem.size() << "\n";
        out << base64_encode(dump.mem.data(), dump.mem.size()) << "\n";
    }

    dirty_unsaved = false;
    return out.good();
}

bool ProfileData::load_lsd(const std::filesystem::path& path) {
    // Into a profile of its own: the views point into this one, and a file
    // that fails half way must not leave them pointing at freed data.
    ProfileData loaded;
    try {
        if (!loaded.read_lsd(path)) return false;
    } catch (const std::exception&) {
        return false; // bad_alloc of a file that asks for more than there is, among others
    }
    *this = std::move(loaded);
    produce_display_data();
    return true;
}

// The largest count a file may give: a damaged count fails the load instead
// of asking for memory it cannot have.
static bool count_ok(int n) { return n >= 0 && n <= 100000000; }

// The lines of a function as a file gives them: none (no line known), or
// 1 <= min <= max within a source file of reasonable size. A damaged max_line
// would make every loop over the lines of the function run for billions.
static constexpr int kMaxSourceLine = 10000000;
static bool lines_ok(int min_line, int max_line) {
    if (max_line == -1 && min_line == std::numeric_limits<int>::max()) return true;
    return min_line >= 1 && min_line <= max_line && max_line <= kMaxSourceLine;
}

bool ProfileData::read_lsd(const std::filesystem::path& path) {
    clear();
    std::ifstream in(path);
    if (!in) return false;

    if (!expect_word(in, "Luke_Stackwalker_Data_(LSD)_file_version")) return false;
    int file_ver = 0;
    if (!(in >> file_ver)) return false;
    if (file_ver < 1 || file_ver > LSD_FILEVERSION) return false;

    if (file_ver > 2) {
        if (!expect_word(in, "Samples_are_from_X86")) return false;
        int x86 = 0;
        if (!(in >> x86)) return false;
        samples_are_from_x86 = (x86 != 0);
    }

    if (!expect_word(in, "Threads")) return false;
    int n_threads = 0;
    if (!(in >> n_threads) || !count_ok(n_threads)) return false;

    for (int t = 0; t < n_threads; ++t) {
        if (!expect_word(in, "Thread_ID")) return false;
        uint32_t tid = 0;
        if (!(in >> tid)) return false;
        ThreadSampleInfo& tsi = thread_samples[tid];

        if (!expect_word(in, "Total_Samples")) return false;
        if (!(in >> tsi.total_samples)) return false;

        if (!expect_word(in, "Function_samples")) return false;
        int n_fs = 0;
        if (!(in >> n_fs) || !count_ok(n_fs)) return false;

        if (file_ver > 1) {
            if (!expect_word(in, "KernelTime")) return false;
            if (!(in >> tsi.kernel_time_ms)) return false;
            if (!expect_word(in, "UserTime")) return false;
            if (!(in >> tsi.user_time_ms)) return false;
            if (!expect_word(in, "RunningTime")) return false;
            if (!(in >> tsi.running_time_ms)) return false;
        }
        skip_rest_of_line(in);

        // Up to version 3 a caller names its function, after 3 gives its place.
        std::vector<FunctionSample*> in_order;
        std::map<std::string, FunctionSample*> by_name;
        for (int i = 0; i < n_fs; ++i) {
            std::string fname, srcfile, mod;
            if (!read_line_trimmed(in, fname)) return false;
            if (!read_line_trimmed(in, srcfile)) return false;
            if (!read_line_trimmed(in, mod)) return false;
            FunctionSample& fs = tsi.function_samples[function_key(mod, fname)];
            in_order.push_back(&fs);
            by_name.emplace(fname, &fs);
            fs.function_name = fname;
            fs.file_name = srcfile;
            fs.module_name = mod;
            if (!(in >> fs.sample_count >> fs.max_line >> fs.min_line)) return false;
            if (!lines_ok(fs.min_line, fs.max_line)) return false;
            if (file_ver > 4 && !(in >> fs.inclusive_count)) return false;
            skip_rest_of_line(in);
        }

        for (FunctionSample* order : in_order) {
            FunctionSample& fs = *order;
            if (!expect_word(in, "Callers")) return false;
            int n_callers = 0;
            if (!(in >> n_callers) || !count_ok(n_callers)) return false;
            skip_rest_of_line(in);
            for (int nc = 0; nc < n_callers; ++nc) {
                std::string cname;
                if (!read_line_trimmed(in, cname)) return false;
                Caller c;
                if (file_ver > 3) {
                    char* end = nullptr;
                    const long at = std::strtol(cname.c_str(), &end, 10);
                    if (end == cname.c_str() || at < 0 || at >= static_cast<long>(in_order.size())) return false;
                    c.function_sample = in_order[static_cast<size_t>(at)];
                } else {
                    auto named = by_name.find(cname);
                    if (named == by_name.end()) return false;
                    c.function_sample = named->second;
                }
                if (!(in >> c.sample_count >> c.line_number)) return false;
                skip_rest_of_line(in);
                c.ordinal_for_saving = nc;
                fs.callgraph.push_back(std::move(c));
            }
        }

        for (FunctionSample* order : in_order) {
            FunctionSample& fs = *order;
            for (auto& c : fs.callgraph) {
                if (!expect_word(in, "Callees")) return false;
                int n_callees = 0;
                if (!(in >> n_callees) || !count_ok(n_callees)) return false;
                for (int k = 0; k < n_callees; ++k) {
                    int cnt = 0, ord = 0;
                    if (!(in >> cnt >> ord)) return false;
                    Caller* tgt = nullptr;
                    for (auto& cand : fs.callgraph) {
                        if (cand.ordinal_for_saving == ord) { tgt = &cand; break; }
                    }
                    if (!tgt) return false;
                    c.calls_from_here.push_back(Call{ tgt, cnt });
                }
            }
        }

        if (!expect_word(in, "Files")) return false;
        int n_files = 0;
        if (!(in >> n_files) || !count_ok(n_files)) return false;
        skip_rest_of_line(in);
        for (int nf = 0; nf < n_files; ++nf) {
            std::string file_name;
            if (!read_line_trimmed(in, file_name)) return false;
            auto& fli = tsi.line_samples[file_name];
            fli.file_name = file_name;
            if (!expect_word(in, "Lines")) return false;
            int n_lines = 0;
            if (!(in >> n_lines) || !count_ok(n_lines)) return false;
            // Grown as the values are read: a count alone does not reserve memory.
            for (int l = 0; l < n_lines; ++l) {
                int count = 0;
                if (!(in >> count)) return false;
                fli.line_samples.emplace_back().sample_count = count;
            }
            skip_rest_of_line(in);
        }

        if (file_ver > 2) {
            if (!expect_word(in, "Top-of-stack-IP-samples")) return false;
            int n_ip = 0;
            if (!(in >> n_ip) || !count_ok(n_ip)) return false;
            for (int j = 0; j < n_ip; ++j) {
                uint64_t addr = 0;
                int samples = 0;
                if (!(in >> addr >> samples)) return false;
                tsi.top_of_stack_ip_samples[addr] = samples;
            }
        }
    }

    if (file_ver > 2) {
        if (!expect_word(in, "Memory_dumps")) return false;
        int n_dumps = 0;
        if (!(in >> n_dumps) || !count_ok(n_dumps)) return false;
        for (int i = 0; i < n_dumps; ++i) {
            if (!expect_word(in, "Name")) return false;
            if (in.peek() == ' ') in.get();
            std::string name, mod;
            if (!read_line_trimmed(in, name)) return false;
            if (!expect_word(in, "Module")) return false;
            if (in.peek() == ' ') in.get();
            if (!read_line_trimmed(in, mod)) return false;
            if (!expect_word(in, "Address")) return false;
            uint64_t addr = 0;
            if (!(in >> addr)) return false;
            if (!expect_word(in, "Size")) return false;
            size_t sz = 0;
            if (!(in >> sz)) return false;
            skip_rest_of_line(in);
            std::string encoded;
            if (!read_line_trimmed(in, encoded)) return false;

            auto& dump = target_process_memory[addr];
            dump.symbol = std::move(name);
            dump.module = std::move(mod);
            dump.start = addr;
            if (sz > 0) {
                if (!base64_decode(encoded, dump.mem) || dump.mem.size() != sz) return false;
            }
        }
    }

    if (!thread_samples.empty()) {
        thread_samples.begin()->second.selected_for_display = true;
    }
    sort_all_threads();
    produce_display_data();
    dirty_unsaved = false;
    return true;
}

} // namespace lukesw
