#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace lukesw {

struct AppConfig {
    int window_w = 1280;
    int window_h = 820;
    bool show_sample_counts = false;
    bool dark_theme = true;
    std::string last_settings_file;
    std::string last_process_name;
    std::vector<std::string> mru_files; // up to 9

    static constexpr size_t MAX_MRU = 9;

    void add_mru(const std::string& path);
    static std::filesystem::path default_path();
    bool load(const std::filesystem::path& path = default_path());
    bool save(const std::filesystem::path& path = default_path()) const;
};

} // namespace lukesw
