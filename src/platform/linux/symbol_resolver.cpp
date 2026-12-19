#include "platform/linux/symbol_resolver.hpp"
#include "platform/linux/procfs.hpp"
#include <algorithm>
#include <asm/perf_regs.h>
#include <cstdlib>
#include <cstring>
#include <cxxabi.h>
#include <dwarf.h>
#include <elfutils/libdw.h>
#include <filesystem>
#include <gelf.h>

namespace lukesw {

namespace {
// Map x86-64 perf_event_x86_regs -> System V AMD64 DWARF register numbers (0..16)
void unpack_x86_64_perf_regs(const uint64_t* perf_regs, uint64_t mask,
                             uint64_t dwarf_regs[17], uint64_t& out_rip, uint64_t& out_rsp) {
    std::memset(dwarf_regs, 0, sizeof(uint64_t) * 17);
    uint64_t raw[PERF_REG_X86_64_MAX]{};
    int idx = 0;
    for (int bit = 0; bit < PERF_REG_X86_64_MAX; ++bit) {
        if (mask & (1ULL << bit)) {
            raw[bit] = perf_regs[idx++];
        }
    }
    dwarf_regs[0]  = raw[PERF_REG_X86_AX];
    dwarf_regs[1]  = raw[PERF_REG_X86_DX];
    dwarf_regs[2]  = raw[PERF_REG_X86_CX];
    dwarf_regs[3]  = raw[PERF_REG_X86_BX];
    dwarf_regs[4]  = raw[PERF_REG_X86_SI];
    dwarf_regs[5]  = raw[PERF_REG_X86_DI];
    dwarf_regs[6]  = raw[PERF_REG_X86_BP];
    dwarf_regs[7]  = raw[PERF_REG_X86_SP];
    dwarf_regs[8]  = raw[PERF_REG_X86_R8];
    dwarf_regs[9]  = raw[PERF_REG_X86_R9];
    dwarf_regs[10] = raw[PERF_REG_X86_R10];
    dwarf_regs[11] = raw[PERF_REG_X86_R11];
    dwarf_regs[12] = raw[PERF_REG_X86_R12];
    dwarf_regs[13] = raw[PERF_REG_X86_R13];
    dwarf_regs[14] = raw[PERF_REG_X86_R14];
    dwarf_regs[15] = raw[PERF_REG_X86_R15];
    dwarf_regs[16] = raw[PERF_REG_X86_IP];
    out_rip = raw[PERF_REG_X86_IP];
    out_rsp = raw[PERF_REG_X86_SP];
}

pid_t snap_next_thread(Dwfl*, void* dwfl_arg, void** thread_argp) {
    auto* ctx = static_cast<SymbolResolver::SnapshotCtx*>(dwfl_arg);
    if (*thread_argp != nullptr) return 0;
    *thread_argp = ctx;
    return ctx->tid;
}

bool snap_get_thread(Dwfl*, pid_t, void* dwfl_arg, void** thread_argp) {
    *thread_argp = dwfl_arg;
    return true;
}

bool snap_memory_read(Dwfl*, Dwarf_Addr addr, Dwarf_Word* result, void* dwfl_arg) {
    auto* ctx = static_cast<SymbolResolver::SnapshotCtx*>(dwfl_arg);
    if (!ctx->stack_data || ctx->stack_size == 0) return false;
    if (addr < ctx->rsp) return false;
    uint64_t off = addr - ctx->rsp;
    if (off + sizeof(Dwarf_Word) > ctx->stack_size) return false;
    std::memcpy(result, ctx->stack_data + off, sizeof(Dwarf_Word));
    return true;
}

bool snap_set_initial_regs(Dwfl_Thread* thread, void* thread_arg) {
    auto* ctx = static_cast<SymbolResolver::SnapshotCtx*>(thread_arg);
    if (!dwfl_thread_state_registers(thread, 0, 17, ctx->dwarf_regs)) return false;
    dwfl_thread_state_register_pc(thread, ctx->rip);
    return true;
}

const Dwfl_Thread_Callbacks kSnapshotCallbacks = {
    snap_next_thread,
    snap_get_thread,
    snap_memory_read,
    snap_set_initial_regs,
    nullptr,
    nullptr,
};

struct FrameCollectCtx {
    std::vector<uint64_t>* pcs;
    int max_depth;
};

int collect_frame_cb(Dwfl_Frame* state, void* arg) {
    auto* fc = static_cast<FrameCollectCtx*>(arg);
    Dwarf_Addr pc = 0;
    bool is_activation = false;
    if (!dwfl_frame_pc(state, &pc, &is_activation)) return DWARF_CB_ABORT;
    if (pc == 0) return DWARF_CB_ABORT;
    if (!is_activation && pc > 0) pc -= 1; // caller return address -> call site
    fc->pcs->push_back(static_cast<uint64_t>(pc));
    if (fc->max_depth > 0 && static_cast<int>(fc->pcs->size()) >= fc->max_depth) {
        return DWARF_CB_ABORT;
    }
    return DWARF_CB_OK;
}

struct ModuleCountCtx {
    int count = 0;
};

int count_mod_cb(Dwfl_Module*, void**, const char*, Dwarf_Addr, void* arg) {
    static_cast<ModuleCountCtx*>(arg)->count++;
    return DWARF_CB_OK;
}

struct ModuleLogCtx {
    SamplingProgress* progress;
    const LogCallback* log;
    int total = 0;
    int current = 0;
};

int log_mod_cb(Dwfl_Module* mod, void**, const char* name, Dwarf_Addr start, void* arg) {
    auto* ctx = static_cast<ModuleLogCtx*>(arg);
    ctx->current++;
    ctx->progress->loaded_modules = ctx->current;
    const char* main_file = nullptr;
    const char* debug_file = nullptr;
    dwfl_module_info(mod, nullptr, nullptr, nullptr, nullptr, nullptr, &main_file, &debug_file);
    // Trigger DWARF/symtab lookup so debuginfod fetches happen up front with progress reporting
    Dwarf_Addr bias = 0;
    bool has_dwarf = (dwfl_module_getdwarf(mod, &bias) != nullptr);
    int nsyms = dwfl_module_getsymtab(mod);
    if (ctx->log && *ctx->log) {
        char buf[1024];
        std::snprintf(buf, sizeof(buf), "Module %s (0x%llx): %s, %d syms%s",
                      name ? name : "?",
                      static_cast<unsigned long long>(start),
                      has_dwarf ? "DWARF" : "no-DWARF",
                      nsyms > 0 ? nsyms : 0,
                      debug_file ? (std::string(" [") + debug_file + "]").c_str() : "");
        (*ctx->log)(!has_dwarf && nsyms <= 0, buf);
    }
    return ctx->progress->finished_sampling.load() ? DWARF_CB_ABORT : DWARF_CB_OK;
}
} // namespace

SymbolResolver::SymbolResolver() = default;

SymbolResolver::~SymbolResolver() {
    if (dwfl_) {
        dwfl_end(dwfl_);
        dwfl_ = nullptr;
    }
}

std::string SymbolResolver::demangle(const char* name) {
    if (!name || !*name) return {};
    int status = 0;
    char* dem = abi::__cxa_demangle(name, nullptr, nullptr, &status);
    if (status == 0 && dem) {
        std::string res(dem);
        std::free(dem);
        return res;
    }
    std::free(dem);
    return std::string(name);
}

void apply_sampler_environment(const ProfilerSettings& settings) {
    // libdwfl's debuginfod client reads these when it first looks a module up.
    if (settings.use_debuginfod && !settings.debuginfod_urls.empty()) {
        setenv("DEBUGINFOD_URLS", settings.debuginfod_urls.c_str(), 1);
    } else if (!settings.use_debuginfod) {
        unsetenv("DEBUGINFOD_URLS");
    }
    if (!settings.debuginfod_cache_path.empty()) {
        setenv("DEBUGINFOD_CACHE_PATH", settings.debuginfod_cache_path.c_str(), 1);
    }
}

bool SymbolResolver::init_for_process(pid_t pid,
                                      const ProfilerSettings& settings,
                                      SamplingProgress& progress,
                                      const LogCallback& log) {
    if (dwfl_) {
        dwfl_end(dwfl_);
        dwfl_ = nullptr;
    }
    snapshot_attached_ = false;
    addr_cache_.clear();
    stop_outside_modules_ = settings.stop_at_pc_outside_modules;

    // Build colon-separated debuginfo search path for libdwfl
    debuginfo_path_storage_ = "+:.debug:/usr/lib/debug";
    for (const auto& p : settings.debug_info_paths) {
        if (!p.empty()) {
            debuginfo_path_storage_ += ":";
            debuginfo_path_storage_ += p;
        }
    }
    debuginfo_path_ptr_ = debuginfo_path_storage_.data();

    std::memset(&callbacks_, 0, sizeof(callbacks_));
    callbacks_.find_elf = dwfl_linux_proc_find_elf;
    callbacks_.find_debuginfo = dwfl_standard_find_debuginfo;
    callbacks_.debuginfo_path = &debuginfo_path_ptr_;

    dwfl_ = dwfl_begin(&callbacks_);
    if (!dwfl_) {
        if (log) log(true, std::string("dwfl_begin failed: ") + dwfl_errmsg(-1));
        return false;
    }

    dwfl_report_begin(dwfl_);
    int rc = dwfl_linux_proc_report(dwfl_, pid);
    dwfl_report_end(dwfl_, nullptr, nullptr);
    if (rc != 0) {
        if (log) log(true, std::string("dwfl_linux_proc_report failed for pid ") + std::to_string(pid));
        return false;
    }

    ModuleCountCtx cnt;
    dwfl_getmodules(dwfl_, count_mod_cb, &cnt, 0);
    progress.total_modules = cnt.count;
    progress.loaded_modules = 0;

    ModuleLogCtx mlog{ &progress, &log, cnt.count, 0 };
    dwfl_getmodules(dwfl_, log_mod_cb, &mlog, 0);
    return true;
}

bool SymbolResolver::refresh_modules(pid_t pid) {
    if (!dwfl_) return false;
    dwfl_report_begin_add(dwfl_);
    int rc = dwfl_linux_proc_report(dwfl_, pid);
    dwfl_report_end(dwfl_, nullptr, nullptr);
    if (rc == 0) addr_cache_.clear();
    return rc == 0;
}

void SymbolResolver::report_mmap(const std::string& path, uint64_t start, uint64_t len, uint64_t pgoff) {
    if (!dwfl_ || path.empty() || path[0] != '/') return;
    (void)len;
    if (dwfl_addrmodule(dwfl_, start) != nullptr) return;
    dwfl_report_begin_add(dwfl_);
    dwfl_report_elf(dwfl_, std::filesystem::path(path).filename().c_str(),
                    path.c_str(), -1, start - pgoff, true);
    dwfl_report_end(dwfl_, nullptr, nullptr);
    addr_cache_.clear();
}

StackFrame SymbolResolver::resolve_address(uint64_t pc) {
    auto cit = addr_cache_.find(pc);
    if (cit != addr_cache_.end()) return cit->second;

    StackFrame fr;
    fr.pc = pc;
    if (!dwfl_ || pc == 0) return fr;

    Dwfl_Module* mod = dwfl_addrmodule(dwfl_, pc);
    if (!mod) {
        addr_cache_[pc] = fr;
        return fr;
    }

    const char* mod_name = dwfl_module_info(mod, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    if (mod_name) fr.module_name = std::filesystem::path(mod_name).filename().string();

    GElf_Sym sym{};
    GElf_Off offset = 0;
    const char* raw_name = dwfl_module_addrinfo(mod, pc, &offset, &sym, nullptr, nullptr, nullptr);
    if (raw_name && *raw_name) {
        auto dit = demangle_cache_.find(raw_name);
        if (dit == demangle_cache_.end()) {
            std::string dem = demangle(raw_name);
            dit = demangle_cache_.emplace(raw_name, std::move(dem)).first;
        }
        fr.function_name = dit->second;
        fr.sym_start = pc - static_cast<uint64_t>(offset);
        fr.sym_size = static_cast<uint64_t>(sym.st_size);
    }

    Dwfl_Line* line = dwfl_module_getsrc(mod, pc);
    if (line) {
        int lineno = 0;
        const char* src = dwfl_lineinfo(line, nullptr, &lineno, nullptr, nullptr, nullptr);
        if (src && *src) fr.file_name = src;
        if (lineno > 0) fr.line_number = lineno;
    }

    addr_cache_[pc] = fr;
    return fr;
}

bool SymbolResolver::read_function_bytes(pid_t pid, uint64_t func_start, uint64_t func_size, std::vector<uint8_t>& out) {
    out.clear();
    if (func_start == 0) return false;
    size_t want = (func_size > 0 && func_size <= 65536) ? static_cast<size_t>(func_size) : 4096;

    // 1. Prefer reading directly from the mapped ELF file on disk via libdwfl (works even after exit)
    if (dwfl_) {
        if (Dwfl_Module* mod = dwfl_addrmodule(dwfl_, func_start)) {
            Dwarf_Addr bias = 0;
            Elf* elf = dwfl_module_getelf(mod, &bias);
            if (elf) {
                uint64_t elf_vaddr = func_start - static_cast<uint64_t>(bias);
                Elf_Scn* scn = nullptr;
                while ((scn = elf_nextscn(elf, scn)) != nullptr) {
                    GElf_Shdr shdr{};
                    if (!gelf_getshdr(scn, &shdr)) continue;
                    if (shdr.sh_type == SHT_NOBITS || shdr.sh_size == 0) continue;
                    if (elf_vaddr >= shdr.sh_addr && elf_vaddr < shdr.sh_addr + shdr.sh_size) {
                        uint64_t off = elf_vaddr - shdr.sh_addr;
                        size_t avail = static_cast<size_t>(shdr.sh_size - off);
                        size_t n = std::min(want, avail);
                        Elf_Data* data = elf_rawdata(scn, nullptr);
                        if (data && data->d_buf && off + n <= data->d_size) {
                            const auto* p = static_cast<const uint8_t*>(data->d_buf) + off;
                            out.assign(p, p + n);
                            return true;
                        }
                    }
                }
            }
        }
    }

    // 2. Fallback to process_vm_readv (e.g. JIT / anonymous executable mappings)
    out.resize(want);
    size_t got = 0;
    if (read_remote_memory(pid, func_start, out.data(), want, &got) && got > 0) {
        out.resize(got);
        return true;
    }
    out.clear();
    return false;
}

std::vector<uint64_t> SymbolResolver::unwind_x86_64_snapshot(pid_t pid,
                                                             pid_t tid,
                                                             const uint64_t* perf_regs,
                                                             uint64_t regs_mask,
                                                             const uint8_t* stack_data,
                                                             size_t stack_size,
                                                             int max_depth) {
    if (!perf_regs) return {};
    uint64_t dwarf_regs[17];
    uint64_t rip = 0, rsp = 0;
    unpack_x86_64_perf_regs(perf_regs, regs_mask, dwarf_regs, rip, rsp);
    return unwind_x86_64_dwarf(pid, tid, dwarf_regs, stack_data, stack_size, max_depth);
}

std::vector<uint64_t> SymbolResolver::unwind_x86_64_dwarf(pid_t pid,
                                                          pid_t tid,
                                                          const uint64_t dwarf_regs[17],
                                                          const uint8_t* stack_data,
                                                          size_t stack_size,
                                                          int max_depth) {
    std::vector<uint64_t> pcs;
    if (!dwfl_ || !dwarf_regs) return pcs;

    snapshot_ctx_.tid = tid;
    std::memcpy(snapshot_ctx_.dwarf_regs, dwarf_regs, sizeof(snapshot_ctx_.dwarf_regs));
    snapshot_ctx_.rip = dwarf_regs[16];
    snapshot_ctx_.rsp = dwarf_regs[7];
    snapshot_ctx_.stack_data = stack_data;
    snapshot_ctx_.stack_size = stack_size;

    if (!snapshot_attached_) {
        if (!dwfl_attach_state(dwfl_, nullptr, pid, &kSnapshotCallbacks, &snapshot_ctx_)) {
            // Fallback: return at least top-of-stack RIP
            if (snapshot_ctx_.rip != 0) pcs.push_back(snapshot_ctx_.rip);
            return pcs;
        }
        snapshot_attached_ = true;
    }

    FrameCollectCtx fc{ &pcs, max_depth };
    dwfl_getthread_frames(dwfl_, tid, collect_frame_cb, &fc);
    if (pcs.empty() && snapshot_ctx_.rip != 0) {
        pcs.push_back(snapshot_ctx_.rip);
    }
    return pcs;
}

} // namespace lukesw
