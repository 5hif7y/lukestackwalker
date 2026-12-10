#include "ui/syntax_lexer.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <unordered_set>

namespace lukesw {

namespace {
struct Palette {
    uint32_t keyword;
    uint32_t type;
    uint32_t string;
    uint32_t comment;
    uint32_t number;
    uint32_t preproc;
    uint32_t reg;
    uint32_t addr;
};

Palette palette_for(bool dark) {
    if (dark) {
        return {
            0xFF569CD6u, // keyword (blue)
            0xFF4EC9B0u, // type (teal)
            0xFFCE9178u, // string (orange)
            0xFF6A9955u, // comment (green)
            0xFFB5CEA8u, // number (light green)
            0xFFC586C0u, // preproc / mnemonic (purple)
            0xFF9CDCFEu, // register (cyan)
            0xFF8B929Cu, // address (dim)
        };
    }
    return {
        0xFF0000FFu,
        0xFF267F99u,
        0xFFA31515u,
        0xFF008000u,
        0xFF098658u,
        0xFFAF00DBu,
        0xFF001080u,
        0xFF68707Bu,
    };
}

bool is_ident_start(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
bool is_ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

const std::unordered_set<std::string>& cpp_keywords() {
    static const std::unordered_set<std::string> kw = {
        "alignas","alignof","and","asm","auto","break","case","catch","class","concept",
        "const","consteval","constexpr","constinit","const_cast","continue","co_await",
        "co_return","co_yield","decltype","default","delete","do","dynamic_cast","else",
        "enum","explicit","export","extern","false","for","friend","goto","if","inline",
        "mutable","namespace","new","noexcept","not","nullptr","operator","or","private",
        "protected","public","register","reinterpret_cast","requires","return","sizeof",
        "static","static_assert","static_cast","struct","switch","template","this",
        "thread_local","throw","true","try","typedef","typeid","typename","union","using",
        "virtual","volatile","while"
    };
    return kw;
}

const std::unordered_set<std::string>& cpp_types() {
    static const std::unordered_set<std::string> tp = {
        "bool","char","char8_t","char16_t","char32_t","double","float","int","long","short",
        "signed","unsigned","void","wchar_t","size_t","ssize_t","ptrdiff_t","int8_t","int16_t",
        "int32_t","int64_t","uint8_t","uint16_t","uint32_t","uint64_t","uintptr_t","intptr_t",
        "std","string","vector","map","unordered_map","list","array","unique_ptr","shared_ptr"
    };
    return tp;
}

const std::unordered_set<std::string>& asm_regs() {
    static const std::unordered_set<std::string> regs = {
        "rax","rbx","rcx","rdx","rsi","rdi","rbp","rsp","rip","r8","r9","r10","r11","r12","r13","r14","r15",
        "eax","ebx","ecx","edx","esi","edi","ebp","esp","eip","r8d","r9d","r10d","r11d","r12d","r13d","r14d","r15d",
        "ax","bx","cx","dx","si","di","bp","sp","al","bl","cl","dl","ah","bh","ch","dh","sil","dil","bpl","spl",
        "xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7","xmm8","xmm9","xmm10","xmm11","xmm12","xmm13","xmm14","xmm15",
        "ymm0","ymm1","ymm2","ymm3","ymm4","ymm5","ymm6","ymm7","zmm0","zmm1","zmm2","zmm3",
        "cs","ds","es","fs","gs","ss","byte","word","dword","qword","xmmword","ymmword","ptr"
    };
    return regs;
}
} // namespace

SyntaxLang detect_syntax_lang(const std::string& filename) {
    std::string ext = std::filesystem::path(filename).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".c" || ext == ".h" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".hpp" || ext == ".hh" || ext == ".inl")
        return SyntaxLang::Cpp;
    if (ext == ".s" || ext == ".asm" || ext == ".nasm") return SyntaxLang::Assembly;
    if (ext == ".py") return SyntaxLang::Python;
    if (ext == ".rs") return SyntaxLang::Rust;
    return SyntaxLang::Plain;
}

void tokenize_line(const std::string& line, SyntaxLang lang, bool dark_theme,
                   std::vector<NuiUiCodeSpan>& out) {
    out.clear();
    if (line.empty() || lang == SyntaxLang::Plain) return;
    const Palette pal = palette_for(dark_theme);
    const int n = static_cast<int>(line.size());

    if (lang == SyntaxLang::Assembly) {
        // Format: "0000000000401000  mnemonic operands..."
        int i = 0;
        while (i < n && std::isxdigit(static_cast<unsigned char>(line[i]))) ++i;
        if (i >= 8 && i < n && line[i] == ' ') {
            out.push_back({ 0, i, pal.addr });
            while (i < n && line[i] == ' ') ++i;
            int m0 = i;
            while (i < n && !std::isspace(static_cast<unsigned char>(line[i]))) ++i;
            if (i > m0) out.push_back({ m0, i - m0, pal.preproc });
        } else {
            i = 0;
        }
        while (i < n) {
            if (line[i] == ';') {
                out.push_back({ i, n - i, pal.comment });
                break;
            }
            if (line[i] == '0' && i + 1 < n && (line[i + 1] == 'x' || line[i + 1] == 'X')) {
                int s = i; i += 2;
                while (i < n && std::isxdigit(static_cast<unsigned char>(line[i]))) ++i;
                out.push_back({ s, i - s, pal.number });
            } else if (std::isdigit(static_cast<unsigned char>(line[i]))) {
                int s = i;
                while (i < n && std::isxdigit(static_cast<unsigned char>(line[i]))) ++i;
                if (i < n && (line[i] == 'h' || line[i] == 'H')) ++i;
                out.push_back({ s, i - s, pal.number });
            } else if (is_ident_start(line[i])) {
                int s = i;
                while (i < n && is_ident_char(line[i])) ++i;
                std::string tok = line.substr(s, i - s);
                std::transform(tok.begin(), tok.end(), tok.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (asm_regs().count(tok)) out.push_back({ s, i - s, pal.reg });
            } else {
                ++i;
            }
        }
        return;
    }

    int i = 0;
    while (i < n && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
    if (lang == SyntaxLang::Cpp && i < n && line[i] == '#') {
        out.push_back({ i, n - i, pal.preproc });
        return;
    }

    while (i < n) {
        if (lang == SyntaxLang::Python && line[i] == '#') {
            out.push_back({ i, n - i, pal.comment });
            break;
        }
        if (lang != SyntaxLang::Python && i + 1 < n && line[i] == '/' && line[i + 1] == '/') {
            out.push_back({ i, n - i, pal.comment });
            break;
        }
        if (lang != SyntaxLang::Python && i + 1 < n && line[i] == '/' && line[i + 1] == '*') {
            int s = i; i += 2;
            while (i + 1 < n && !(line[i] == '*' && line[i + 1] == '/')) ++i;
            i = (i + 1 < n) ? (i + 2) : n;
            out.push_back({ s, i - s, pal.comment });
            continue;
        }
        if (line[i] == '"' || line[i] == '\'') {
            char q = line[i];
            int s = i++;
            while (i < n) {
                if (line[i] == '\\' && i + 1 < n) { i += 2; continue; }
                if (line[i] == q) { ++i; break; }
                ++i;
            }
            out.push_back({ s, i - s, pal.string });
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(line[i]))) {
            int s = i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(line[i])) || line[i] == '.' || line[i] == '_')) ++i;
            out.push_back({ s, i - s, pal.number });
            continue;
        }
        if (is_ident_start(line[i])) {
            int s = i;
            while (i < n && is_ident_char(line[i])) ++i;
            std::string tok = line.substr(s, i - s);
            if (cpp_keywords().count(tok)) out.push_back({ s, i - s, pal.keyword });
            else if (cpp_types().count(tok)) out.push_back({ s, i - s, pal.type });
            continue;
        }
        ++i;
    }
}

} // namespace lukesw
