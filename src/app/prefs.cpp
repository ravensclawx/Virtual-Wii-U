#include "app/prefs.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <system_error>

namespace fs = std::filesystem;

namespace app::prefs {

namespace {
std::mutex g_mu;
std::map<std::string, std::string> g_values;
bool g_loaded = false;

std::string Env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : "";
}

#if !defined(_WIN32)
fs::path Home() { return Env("HOME"); }
#endif

fs::path FilePath() {
    const std::string dir = SettingsFolder();
    return dir.empty() ? fs::path() : fs::path(dir) / "settings.ini";
}

// Backslash escapes for the characters a line cannot hold as they are.
std::string Escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '\\') o += "\\\\"; else if (c == '\n') o += "\\n"; else if (c == '\r') o += "\\r"; else o += c;
    }
    return o;
}
std::string Unescape(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '\\' || i + 1 == s.size()) { o += s[i]; continue; }
        const char c = s[++i];
        o += c == 'n' ? '\n' : c == 'r' ? '\r' : c;
    }
    return o;
}

void LoadLocked() {
    if (g_loaded) return;
    g_loaded = true;
    std::ifstream in(FilePath());
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        g_values[Unescape(line.substr(0, eq))] = Unescape(line.substr(eq + 1));
    }
}

void SaveLocked() {
    const fs::path path = FilePath();
    if (path.empty()) return;
    fs::path tmp = path; tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return;
        out << "# Virtual Wii U settings\n";
        for (const auto& [k, v] : g_values) out << Escape(k) << '=' << Escape(v) << '\n';
        if (!out.flush()) return;
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
}
} // namespace

std::string SettingsFolder() {
    fs::path dir;
#if defined(_WIN32)
    const std::string appData = Env("APPDATA");
    if (!appData.empty()) dir = fs::path(appData) / "Virtual Wii U";
#else
    const std::string xdg = Env("XDG_CONFIG_HOME");
    if (!xdg.empty()) dir = fs::path(xdg) / "virtual-wii-u";
#ifdef __APPLE__
    else if (!Home().empty()) dir = Home() / "Library/Application Support/Virtual Wii U";
#else
    else if (!Home().empty()) dir = Home() / ".config" / "virtual-wii-u";
#endif
#endif
    if (dir.empty()) return {};
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir.string();
}

std::string DataFolder() {
#if defined(_WIN32)
    const std::string local = Env("LOCALAPPDATA");
    return local.empty() ? std::string() : (fs::path(local) / "Virtual Wii U").string();
#elif defined(__APPLE__)
    if (Home().empty()) return {};
    return (Home() / "Library/Application Support/Virtual Wii U").string();
#else
    const std::string xdg = Env("XDG_DATA_HOME");
    if (!xdg.empty()) return (fs::path(xdg) / "virtual-wii-u").string();
    if (Home().empty()) return {};
    return (Home() / ".local" / "share" / "virtual-wii-u").string();
#endif
}

std::optional<std::string> Get(const std::string& key) {
    std::lock_guard<std::mutex> lk(g_mu);
    LoadLocked();
    auto it = g_values.find(key);
    if (it == g_values.end()) return std::nullopt;
    return it->second;
}

void Set(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lk(g_mu);
    LoadLocked();
    auto it = g_values.find(key);
    if (it != g_values.end() && it->second == value) return;
    g_values[key] = value;
    SaveLocked();
}

void Remove(const std::string& key) {
    std::lock_guard<std::mutex> lk(g_mu);
    LoadLocked();
    if (g_values.erase(key)) SaveLocked();
}

std::map<std::string, std::string> WithPrefix(const std::string& prefix) {
    std::lock_guard<std::mutex> lk(g_mu);
    LoadLocked();
    std::map<std::string, std::string> out;
    for (auto it = g_values.lower_bound(prefix); it != g_values.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it)
        out.insert(*it);
    return out;
}

int GetInt(const std::string& key, int fallback) {
    const auto v = Get(key);
    if (!v) return fallback;
    char* end = nullptr;
    const long n = std::strtol(v->c_str(), &end, 0);
    return end && *end == 0 && !v->empty() ? int(n) : fallback;
}

float GetFloat(const std::string& key, float fallback) {
    const auto v = Get(key);
    if (!v) return fallback;
    char* end = nullptr;
    const float f = std::strtof(v->c_str(), &end);
    return end && *end == 0 && !v->empty() ? f : fallback;
}

bool GetBool(const std::string& key, bool fallback) {
    const auto v = Get(key);
    if (!v) return fallback;
    if (*v == "1" || *v == "true" || *v == "yes") return true;
    if (*v == "0" || *v == "false" || *v == "no") return false;
    return fallback;
}

} // namespace app::prefs
