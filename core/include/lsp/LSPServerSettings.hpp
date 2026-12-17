#pragma once

// Which language-server binary to run, and with what extra flags:
// the `lsp-server <language> = <command>` and `lsp-args <language> =
// <flags>` settings, globally and in `[<path>]` sections that apply to
// workspaces at or under that path. The agent reads them from its
// config file; the Mac app from ~/.scrutiny/lsp.conf for local clones.
//
// The command's words come first (a binary, or a wrapper such as
// `nix develop -c clangd`), then the flags the core always passes
// (--stdio, jdtls's -data, clangd's compile database), then the
// `lsp-args` words, so a repeated flag there overrides a built-in one
// in servers where the last occurrence wins.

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

    nlohmann::json toJson() const;
};

class ServerSettings {
public:
    /// True when KEY (as written, any case) is one of these settings,
    /// i.e. its first word is `lsp-server` or `lsp-args`.
    static bool isSettingKey(const std::string& key);

    /// Apply one `KEY = VALUE` line. SECTION is the enclosing `[path]`
    /// as written ("" outside any section). ORIGIN says where the line
    /// came from. False with ERR (and nothing changed) for a malformed
    /// key, an unknown language or an unsplittable value. An empty
    /// `lsp-server` value means the built-in server, so a section can
    /// undo a global override; an empty `lsp-args` value means none.
    /// A later line for the same scope, setting and language replaces
    /// an earlier one.
    bool apply(const std::string& section, const std::string& key, const std::string& value,
               const std::string& origin, std::string& err);

    /// Replace these settings with the file at PATH (the same grammar
    /// as the agent's config, `# comments`, `[path]` sections, but only
    /// these two settings). A missing file is not an error: FOUND is
    /// false and the settings are empty. ERRORS gets one
    /// "<path>:<line>: <reason>" per line that was not applied.
    void loadFile(const std::string& path, bool& found, std::vector<std::string>& errors);

    /// The settings that apply to WORKSPACEPATH for LANG: for the
    /// command and the flags separately, the deepest matching section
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
