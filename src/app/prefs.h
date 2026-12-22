// The program's settings: one text file of
// `key=value` lines, `settings.ini` in the user's settings folder (Linux: $XDG_CONFIG_HOME or ~/.config, then
// "virtual-wii-u"; Windows: %APPDATA%\\Virtual Wii U). Keys are dotted names; values are text.
#pragma once
#include <map>
#include <optional>
#include <string>

namespace app::prefs {

std::string SettingsFolder();         // the folder above, made if missing; empty if there is no home
std::string DataFolder();             // where the console's files go by default (Linux: $XDG_DATA_HOME or ~/.local/share)

// The whole file, read once and kept; Set and Remove write it back at once (to a temporary file, then renamed).
std::optional<std::string> Get(const std::string& key);
void Set(const std::string& key, const std::string& value);
void Remove(const std::string& key);
std::map<std::string, std::string> WithPrefix(const std::string& prefix);   // keys returned whole

int GetInt(const std::string& key, int fallback);
float GetFloat(const std::string& key, float fallback);
bool GetBool(const std::string& key, bool fallback);

} // namespace app::prefs
