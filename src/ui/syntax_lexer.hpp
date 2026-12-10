#pragma once
#include "nui.h"
#include <string>
#include <vector>

namespace lukesw {

enum class SyntaxLang {
    Plain = 0,
    Cpp,
    Assembly,
    Python,
    Rust
};

SyntaxLang detect_syntax_lang(const std::string& filename);

// Tokenizes a single line into sorted non-overlapping NuiUiCodeSpan color runs.
void tokenize_line(const std::string& line, SyntaxLang lang, bool dark_theme,
                   std::vector<NuiUiCodeSpan>& out);

} // namespace lukesw
