#include "lsp/LSPServerSettings.hpp"

#include "lsp/LSPClient.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace fs = std::filesystem;

namespace gitreview {
namespace lsp {

namespace {

const char* const kServerKey = "lsp-server";
const char* const kArgsKey = "lsp-args";

const TimeSettingInfo* timeSettingForKey(const std::string& setting) {
    for (const auto& t : timeSettings()) {
        if (setting == t.key) return &t;
    }
    return nullptr;
}

std::string settingNamesForMessage() {
    std::string names = std::string(kServerKey) + ", " + kArgsKey;
    for (const auto& t : timeSettings()) names += std::string(", ") + t.key;
    return names;
}

const char* valueShape(const std::string& setting) {
    if (setting == kServerKey) return "<command>";
    if (setting == kArgsKey) return "<flags>";
    return "<seconds>";
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

void trim(std::string& s) {
    const char* ws = " \t\r\n";
    const auto b = s.find_first_not_of(ws);
    if (b == std::string::npos) { s.clear(); return; }
    s = s.substr(b, s.find_last_not_of(ws) - b + 1);
}

std::string home() {
    const char* h = std::getenv("HOME");
    return h != nullptr ? h : "";
}

/// Symlink-resolved form of an absolute path, as far as it exists.
std::string canonical(const std::string& p) {
    if (p.empty()) return p;
    std::error_code ec;
    auto c = fs::weakly_canonical(fs::path(p), ec);
    std::string s = ec ? fs::path(p).lexically_normal().string() : c.string();
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

/// True when PATH is DIR or lies under it (whole components only).
bool isAtOrUnder(const std::string& path, const std::string& dir) {
    if (dir == "/") return !path.empty() && path[0] == '/';
    if (path.size() < dir.size() || path.compare(0, dir.size(), dir) != 0) return false;
    return path.size() == dir.size() || path[dir.size()] == '/';
}

std::mutex g_mu;
ServerSettings g_settings;

}  // namespace

const std::array<TimeSettingInfo, kTimeSettingCount>& timeSettings() {
    static const std::array<TimeSettingInfo, kTimeSettingCount> all = {{
        {TimeSetting::BusyRetry, "lsp-busy-retry", 180},
        {TimeSetting::QuietRetry, "lsp-quiet-retry", 5},
        {TimeSetting::StartTimeout, "lsp-start-timeout", 120},
        {TimeSetting::RequestTimeout, "lsp-request-timeout", 30},
        {TimeSetting::PrepareTimeout, "lsp-prepare-timeout", 60},
    }};
    return all;
}

int ResolvedServerSettings::seconds(TimeSetting which) const {
    const int set = times[static_cast<size_t>(which)].seconds;
    return set > 0 ? set : timeSettingInfo(which).defaultSeconds;
}

std::string serverFamilyName(Language lang) {
    switch (lang) {
        case Language::Rust:       return "rust";
        case Language::Python:     return "python";
        case Language::Go:         return "go";
        case Language::JavaScript:
        case Language::TypeScript: return "typescript";
        case Language::Cpp:
        case Language::C:          return "cpp";
        case Language::Swift:      return "swift";
        case Language::Java:       return "java";
        case Language::Kotlin:     return "kotlin";
        case Language::Ruby:       return "ruby";
        case Language::Haskell:    return "haskell";
        default:                   return "";
    }
}

std::string serverFamilyFromName(const std::string& name) {
    const std::string n = lower(name);
    if (n == "c" || n == "cpp" || n == "c++") return "cpp";
    if (n == "javascript" || n == "js" || n == "typescript" || n == "ts") return "typescript";
    if (n == "rust" || n == "python" || n == "go" || n == "swift" || n == "java" ||
        n == "kotlin" || n == "ruby" || n == "haskell") return n;
    if (n == "kt") return "kotlin";
    if (n == "rb") return "ruby";
    if (n == "hs") return "haskell";
    return "";
}

std::string serverFamilyNamesForMessage() {
    return "c, cpp, go, haskell, java, javascript, kotlin, python, ruby, rust, swift, typescript";
}

bool splitWords(const std::string& text, std::vector<std::string>& out, std::string& err) {
    out.clear();
    std::string word;
    bool inWord = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\'') {
            const auto close = text.find('\'', i + 1);
            if (close == std::string::npos) { err = "unterminated ' quote"; return false; }
            word += text.substr(i + 1, close - i - 1);
            inWord = true;
            i = close;
        } else if (c == '"') {
            size_t j = i + 1;
            for (; j < text.size() && text[j] != '"'; ++j) {
                if (text[j] == '\\' && j + 1 < text.size() &&
                    (text[j + 1] == '"' || text[j + 1] == '\\' || text[j + 1] == '$' ||
                     text[j + 1] == '`')) {
                    ++j;
                }
                word += text[j];
            }
            if (j >= text.size()) { err = "unterminated \" quote"; return false; }
            inWord = true;
            i = j;
        } else if (c == '\\') {
            if (i + 1 >= text.size()) { err = "trailing backslash"; return false; }
            word += text[++i];
            inWord = true;
        } else if (c == ' ' || c == '\t') {
            if (inWord) { out.push_back(word); word.clear(); inWord = false; }
        } else {
            word += c;
            inWord = true;
        }
    }
    if (inWord) out.push_back(word);
    return true;
}

std::string expandSettingPath(const std::string& raw) {
    std::string p = raw;
    trim(p);
    const std::string h = home();
    if (p == "~" || p == "$HOME") {
        p = h;
    } else if (p.rfind("~/", 0) == 0) {
        p = h + p.substr(1);
    } else if (p.rfind("$HOME/", 0) == 0) {
        p = h + p.substr(5);
    } else if (!p.empty() && p[0] != '/') {
        p = h + "/" + p;
    }
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

nlohmann::json ResolvedServerSettings::toJson() const {
    // Only the limits that are set: {"lsp-busy-retry": {seconds, origin}}.
    nlohmann::json set = nlohmann::json::object();
    for (const auto& t : timeSettings()) {
        const Time& v = times[static_cast<size_t>(t.id)];
        if (v.seconds > 0) set[t.key] = {{"seconds", v.seconds}, {"origin", v.origin}};
    }
    return nlohmann::json{
        {"command", command},
        {"commandOrigin", commandOrigin.empty() ? nlohmann::json(nullptr) : nlohmann::json(commandOrigin)},
        {"extraArgs", extraArgs},
        {"argsOrigin", argsOrigin.empty() ? nlohmann::json(nullptr) : nlohmann::json(argsOrigin)},
        {"times", set},
    };
}

bool ServerSettings::isSettingKey(const std::string& key) {
    std::string k = lower(key);
    trim(k);
    const auto sp = k.find_first_of(" \t");
    const std::string first = k.substr(0, sp);
    return first == kServerKey || first == kArgsKey || timeSettingForKey(first) != nullptr;
}

ServerSettings::Scope& ServerSettings::scopeFor(const std::string& section) {
    for (auto& s : scopes_) {
        if (s.section == section) return s;
    }
    Scope s;
    s.section = section;
    s.path = section.empty() ? "" : expandSettingPath(section);
    scopes_.push_back(std::move(s));
    return scopes_.back();
}

bool ServerSettings::apply(const std::string& section, const std::string& key,
                           const std::string& value, const std::string& origin,
                           std::string& err) {
    std::vector<std::string> keyWords;
    if (!splitWords(lower(key), keyWords, err) || keyWords.empty()) {
        err = "malformed key '" + key + "'";
        return false;
    }
    const std::string& setting = keyWords[0];
    const TimeSettingInfo* time = timeSettingForKey(setting);
    if (setting != kServerKey && setting != kArgsKey && time == nullptr) {
        err = "'" + key + "' is not one of " + settingNamesForMessage();
        return false;
    }
    if (keyWords.size() != 2) {
        err = setting + " needs one language: " + setting + " <language> = " +
              valueShape(setting) + " (languages: " +
              serverFamilyNamesForMessage() + ")";
        return false;
    }
    const std::string family = serverFamilyFromName(keyWords[1]);
    if (family.empty()) {
        err = "unknown language '" + keyWords[1] + "' (languages: " +
              serverFamilyNamesForMessage() + ")";
        return false;
    }
    std::string trimmedSection = section;
    trim(trimmedSection);
    if (!section.empty() && trimmedSection.empty()) {
        err = "empty [path] section";
        return false;
    }
    ServerSetting s;
    s.origin = origin;
    if (!splitWords(value, s.words, err)) {
        err = setting + " " + keyWords[1] + ": " + err;
        return false;
    }
    if (time != nullptr && !s.words.empty()) {
        // Whole seconds, digits only: "3m", "1.5" and "-1" are refused
        // by name, never read as some other number.
        const std::string& w = s.words[0];
        const bool digits = s.words.size() == 1 && !w.empty() && w.size() <= 6 &&
                            std::all_of(w.begin(), w.end(),
                                        [](unsigned char c) { return std::isdigit(c) != 0; });
        const int seconds = digits ? std::atoi(w.c_str()) : 0;
        if (!digits || seconds < kMinSettingSeconds || seconds > kMaxSettingSeconds) {
            err = setting + " " + keyWords[1] + ": '" + value + "' is not a number of seconds from " +
                  std::to_string(kMinSettingSeconds) + " to " + std::to_string(kMaxSettingSeconds);
            return false;
        }
        s.words[0] = std::to_string(seconds);
    }
    Scope& scope = scopeFor(trimmedSection);
    auto& slot = time != nullptr ? scope.times[static_cast<size_t>(time->id)]
                                 : setting == kServerKey ? scope.servers : scope.args;
    slot[family] = std::move(s);
    return true;
}

void ServerSettings::loadFile(const std::string& path, bool& found,
                              std::vector<std::string>& errors) {
    scopes_.clear();
    std::ifstream in(path);
    found = static_cast<bool>(in);
    if (!found) return;
    std::string line, section;
    bool badSection = false;
    int lineNo = 0;
    while (std::getline(in, line)) {
        ++lineNo;
        if (auto hash = line.find('#'); hash != std::string::npos) line.erase(hash);
        trim(line);
        if (line.empty()) continue;
        const std::string where = path + ":" + std::to_string(lineNo);
        // A malformed or empty section names no path: the lines under
        // it apply nowhere (as in the agent's own parser), never to the
        // section before it.
        if (line.front() == '[') {
            badSection = false;
            if (line.back() != ']') {
                errors.push_back(where + ": a section is [<path>]; ignoring the lines under it");
                badSection = true;
                continue;
            }
            section = line.substr(1, line.size() - 2);
            trim(section);
            if (section.empty()) {
                errors.push_back(where + ": empty [path] section; ignoring the lines under it");
                badSection = true;
            }
            continue;
        }
        if (badSection) {
            errors.push_back(where + ": under a malformed section; ignoring");
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            errors.push_back(where + ": expected <setting> <language> = <value>");
            continue;
        }
        std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        trim(key);
        trim(value);
        std::string err;
        if (!apply(section, key, value, where, err)) errors.push_back(where + ": " + err);
    }
}

ResolvedServerSettings ServerSettings::resolve(Language lang,
                                               const std::string& workspacePath) const {
    ResolvedServerSettings r;
    const std::string family = serverFamilyName(lang);
    if (family.empty()) return r;
    const std::string ws = canonical(workspacePath);
    // Global first, then matching sections from shallowest to deepest,
    // each overriding what came before for the settings it sets.
    std::vector<std::pair<size_t, const Scope*>> matching;
    for (const auto& s : scopes_) {
        if (s.path.empty()) {
            matching.emplace_back(0, &s);
            continue;
        }
        const std::string dir = canonical(s.path);
        if (!ws.empty() && isAtOrUnder(ws, dir)) matching.emplace_back(dir.size() + 1, &s);
    }
    std::stable_sort(matching.begin(), matching.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [depth, s] : matching) {
        (void)depth;
        if (auto it = s->servers.find(family); it != s->servers.end()) {
            r.command = it->second.words;
            r.commandOrigin = it->second.origin;
        }
        if (auto it = s->args.find(family); it != s->args.end()) {
            r.extraArgs = it->second.words;
            r.argsOrigin = it->second.origin;
        }
        for (size_t i = 0; i < s->times.size(); ++i) {
            auto it = s->times[i].find(family);
            if (it == s->times[i].end()) continue;
            // An empty value puts the built-in limit back for this scope.
            const bool unset = it->second.words.empty();
            r.times[i].seconds = unset ? 0 : std::atoi(it->second.words[0].c_str());
            r.times[i].origin = unset ? "" : it->second.origin;
        }
    }
    return r;
}

nlohmann::json ServerSettings::toJson() const {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& s : scopes_) {
        auto add = [&](const char* setting, const std::map<std::string, ServerSetting>& m) {
            for (const auto& [family, v] : m) {
                out.push_back(nlohmann::json{
                    {"section", s.section.empty() ? nlohmann::json(nullptr) : nlohmann::json(s.section)},
                    {"setting", setting},
                    {"language", family},
                    {"words", v.words},
                    {"origin", v.origin},
                });
            }
        };
        add(kServerKey, s.servers);
        add(kArgsKey, s.args);
        for (const auto& t : timeSettings()) add(t.key, s.times[static_cast<size_t>(t.id)]);
    }
    return out;
}

void setGlobalServerSettings(ServerSettings settings) {
    std::lock_guard<std::mutex> g(g_mu);
    g_settings = std::move(settings);
}

ServerSettings globalServerSettings() {
    std::lock_guard<std::mutex> g(g_mu);
    return g_settings;
}

bool applyGlobalServerSetting(const std::string& section, const std::string& key,
                              const std::string& value, const std::string& origin,
                              std::string& err) {
    std::lock_guard<std::mutex> g(g_mu);
    return g_settings.apply(section, key, value, origin, err);
}

}  // namespace lsp
}  // namespace gitreview
