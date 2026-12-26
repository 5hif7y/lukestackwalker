#include "core/app_config.hpp"
#include <algorithm>
#include <cstdlib>
#include <fstream>

namespace lukesw {

void AppConfig::add_mru(const std::string& path) {
    if (path.empty()) return;
    mru_files.erase(std::remove(mru_files.begin(), mru_files.end(), path), mru_files.end());
    mru_files.insert(mru_files.begin(), path);
    if (mru_files.size() > MAX_MRU) mru_files.resize(MAX_MRU);
}

std::filesystem::path AppConfig::default_path() {
#ifdef _WIN32
    if (const char* roaming = std::getenv("APPDATA"); roaming && *roaming) {
        return std::filesystem::path(roaming) / "lukestackwalker" / "config.ini";
    }
    return std::filesystem::temp_directory_path() / "lukestackwalker-config.ini";
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return std::filesystem::path(xdg) / "lukestackwalker" / "config.ini";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".config" / "lukestackwalker" / "config.ini";
    }
    return std::filesystem::path("/tmp/lukestackwalker-config.ini");
#endif
}

bool AppConfig::load(const std::filesystem::path& path) {
    std::ifstream f(path);
    if (!f) return false;
    mru_files.clear();
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        try {
            if (k == "window_w") window_w = std::stoi(v);
            else if (k == "window_h") window_h = std::stoi(v);
            else if (k == "show_sample_counts") show_sample_counts = (std::stoi(v) != 0);
            else if (k == "dark_theme") dark_theme = (std::stoi(v) != 0);
            else if (k == "last_settings_file") last_settings_file = v;
            else if (k == "last_process_name") last_process_name = v;
            else if (k.rfind("mru_", 0) == 0 && !v.empty() && mru_files.size() < MAX_MRU) {
                mru_files.push_back(v);
            }
        } catch (...) {}
    }
    return true;
}

bool AppConfig::save(const std::filesystem::path& path) const {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream f(path, std::ios::out | std::ios::trunc);
    if (!f) return false;
    f << "window_w=" << window_w << "\n";
    f << "window_h=" << window_h << "\n";
    f << "show_sample_counts=" << (show_sample_counts ? 1 : 0) << "\n";
    f << "dark_theme=" << (dark_theme ? 1 : 0) << "\n";
    f << "last_settings_file=" << last_settings_file << "\n";
    f << "last_process_name=" << last_process_name << "\n";
    for (size_t i = 0; i < mru_files.size(); ++i) {
        f << "mru_" << i << "=" << mru_files[i] << "\n";
    }
    return f.good();
}

} // namespace lukesw
