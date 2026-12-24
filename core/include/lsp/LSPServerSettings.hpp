#pragma once

// Which language-server binary to run, and with what extra flags:
// the `lsp-server <language> = <command>` and `lsp-args <language> =
// <flags>` settings, globally and in `[<path>]` sections that apply to
// workspaces at or under that path. The agent reads them from its
// config file; the Mac app from ~/.scrutiny/lsp.conf for local clones.
// Five more settings, each `<name> <language> = <seconds>`, are the
// time limits (TimeSetting below): the two retry limits end in the text
// search answering, the three timeouts in a failure.
//
// The command's words come first (a binary, or a wrapper such as
// `nix develop -c clangd`), then the flags the core always passes
// (--stdio, jdtls's -data, clangd's compile database), then the
// `lsp-args` words, so a repeated flag there overrides a built-in one
// in servers where the last occurrence wins.

#include <array>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace gitreview {
namespace lsp {

enum class Language;  // lsp/LSPClient.hpp

/// The settings name of the server `lang` runs under ("cpp" for C and
/// C++, "typescript" for JavaScript and TypeScript, else the
/// language's own name), or "" for a language without a server.
std::string serverFamilyName(Language lang);

/// The family a settings name means: "c", "cpp" and "c++" are "cpp";
/// "javascript", "js", "typescript" and "ts" are "typescript"; the
/// other supported names are themselves. "" when unknown.
std::string serverFamilyFromName(const std::string& name);

/// The names accepted after `lsp-server` / `lsp-args`, for messages.
std::string serverFamilyNamesForMessage();

/// Split TEXT into words the way a POSIX shell would, without running
/// one: whitespace separates; '...' is literal; "..." keeps spaces and
/// takes \" \\ \$ \` as escapes; a backslash outside quotes escapes the
/// next character. No variable, glob or tilde expansion. False with
/// ERR on an unterminated quote or a trailing backslash.
bool splitWords(const std::string& text, std::vector<std::string>& out, std::string& err);

/// A settings path as a filesystem path: `~`, `~/x`, `$HOME` and
/// `$HOME/x` expand to the home directory; a relative path anchors
/// under it (the agent's convention for every configured path);
/// trailing slashes are dropped.
std::string expandSettingPath(const std::string& path);

/// The time limits a language's server runs under. Each is one
/// setting, in whole seconds from kMinSettingSeconds to
/// kMaxSettingSeconds, scoped like lsp-server.
enum class TimeSetting {
    /// lsp-busy-retry: how long one lookup keeps re-asking a server
    /// that says it is still loading (a progress item open, build
    /// output, jdtls importing) before the empty answer stands.
    BusyRetry = 0,
    /// lsp-quiet-retry: for how long after its start a server that
    /// reports nothing still has its empty answers re-asked.
    QuietRetry,
    /// lsp-start-timeout: the server's answer to `initialize`.
    StartTimeout,
    /// lsp-request-timeout: any single request after that.
    RequestTimeout,
    /// lsp-prepare-timeout: generating a compile database (cmake)
    /// before a C or C++ server starts.
    PrepareTimeout,
};
constexpr int kTimeSettingCount = 5;
constexpr int kMinSettingSeconds = 1;
constexpr int kMaxSettingSeconds = 86400;

struct TimeSettingInfo {
    TimeSetting id;
    const char* key;      // "lsp-busy-retry"
    int defaultSeconds;
};
/// All five, in TimeSetting order.
const std::array<TimeSettingInfo, kTimeSettingCount>& timeSettings();
inline const TimeSettingInfo& timeSettingInfo(TimeSetting which) {
    return timeSettings()[static_cast<size_t>(which)];
}

/// One setting's words and where they came from ("<file>:<line>").
struct ServerSetting {
    std::vector<std::string> words;
    std::string origin;
};

/// What the settings say for one workspace and language. An empty
/// `command` means the built-in server; empty `extraArgs` means none.
struct ResolvedServerSettings {
    std::vector<std::string> command;
    std::string commandOrigin;
    std::vector<std::string> extraArgs;
    std::string argsOrigin;
    /// The time settings that are set, indexed by TimeSetting;
    /// seconds 0 (and no origin) means the built-in value.
    struct Time {
        int seconds = 0;
        std::string origin;
    };
    std::array<Time, kTimeSettingCount> times;

    /// The limit in force: the configured one, else the built-in.
    int seconds(TimeSetting which) const;

    nlohmann::json toJson() const;
};

class ServerSettings {
public:
    /// True when KEY (as written, any case) is one of these settings,
    /// i.e. its first word is `lsp-server`, `lsp-args` or a time setting.
    static bool isSettingKey(const std::string& key);

    /// Apply one `KEY = VALUE` line. SECTION is the enclosing `[path]`
    /// as written ("" outside any section). ORIGIN says where the line
    /// came from. False with ERR (and nothing changed) for a malformed
    /// key, an unknown language or an unsplittable value. An empty
    /// `lsp-server` value means the built-in server, so a section can
    /// undo a global override; an empty `lsp-args` value means none; an
    /// empty time value means the built-in one. A time setting takes
    /// whole seconds from kMinSettingSeconds to kMaxSettingSeconds.
    /// A later line for the same scope, setting and language replaces
    /// an earlier one.
    bool apply(const std::string& section, const std::string& key, const std::string& value,
               const std::string& origin, std::string& err);

    /// Replace these settings with the file at PATH (the same grammar
    /// as the agent's config, `# comments`, `[path]` sections, but only
    /// these settings). A missing file is not an error: FOUND is
    /// false and the settings are empty. ERRORS gets one
    /// "<path>:<line>: <reason>" per line that was not applied.
    void loadFile(const std::string& path, bool& found, std::vector<std::string>& errors);

    /// The settings that apply to WORKSPACEPATH for LANG: for the
    /// command, the flags and each time limit separately, the deepest matching section
    /// that sets it, else the global setting. Paths are compared after
    /// resolving symlinks, so a clone reached through a link matches.
    ResolvedServerSettings resolve(Language lang, const std::string& workspacePath) const;

    bool empty() const { return scopes_.empty(); }

    /// Every setting with its scope and origin, for diagnostics.
    nlohmann::json toJson() const;

private:
    struct Scope {
        std::string section;   // as written; "" = global
        std::string path;      // expanded; "" = global
        std::map<std::string, ServerSetting> servers;  // family -> command
        std::map<std::string, ServerSetting> args;     // family -> flags
        // per TimeSetting: family -> one word, seconds (none = built-in)
        std::array<std::map<std::string, ServerSetting>, kTimeSettingCount> times;
    };
    Scope& scopeFor(const std::string& section);
    std::vector<Scope> scopes_;
};

/// The process-wide settings every LSPClient and the C API use.
/// Replaced as a whole; readers take a copy.
void setGlobalServerSettings(ServerSettings settings);
ServerSettings globalServerSettings();

/// Apply one line to the process-wide settings (the agent's config
/// parser); see ServerSettings::apply.
bool applyGlobalServerSetting(const std::string& section, const std::string& key,
                              const std::string& value, const std::string& origin,
                              std::string& err);

}  // namespace lsp
}  // namespace gitreview
