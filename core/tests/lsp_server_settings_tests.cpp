// Unit tests for lsp/LSPServerSettings: the `lsp-server` / `lsp-args`
// settings that choose a language server's binary and extra flags,
// globally and per [path] section, and LSPClient::serverCommand, which
// turns them into the command a client starts. No server is run.
#include "GitReviewCore.h"
#include "lsp/LSPClient.hpp"
#include "lsp/LSPServerSettings.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
using namespace gitreview::lsp;
using Words = std::vector<std::string>;

namespace {
int g_failures = 0;
#define CHECK(cond, msg)                                                        \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++g_failures;                                                       \
            std::cerr << "FAIL " << __FUNCTION__ << ": " << msg << std::endl;   \
        }                                                                       \
    } while (0)

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() / ("lspset-" + std::to_string(::getpid()) + "-" +
                                            std::to_string(std::rand()));
        fs::create_directories(path);
        path = fs::canonical(path);
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

/// HOME pointed at a temp dir for the test's duration.
struct TempHome {
    TempDir dir;
    std::string old;
    TempHome() {
        if (const char* h = std::getenv("HOME")) old = h;
        ::setenv("HOME", dir.path.c_str(), 1);
    }
    ~TempHome() { ::setenv("HOME", old.c_str(), 1); }
};

void write(const fs::path& p, const std::string& body) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << body;
}

fs::path executable(const fs::path& p) {
    write(p, "#!/bin/sh\nexit 0\n");
    fs::permissions(p, fs::perms::owner_all);
    return p;
}

bool apply(ServerSettings& s, const std::string& section, const std::string& key,
           const std::string& value, std::string* errOut = nullptr) {
    std::string err;
    const bool ok = s.apply(section, key, value, "test.conf:1", err);
    if (errOut != nullptr) *errOut = err;
    return ok;
}

void testSplitWords() {
    Words w;
    std::string err;
    CHECK(splitWords("  --a  -j=8\t--b ", w, err) && w == Words({"--a", "-j=8", "--b"}),
          "whitespace separates and is trimmed");
    CHECK(splitWords("--query-driver='/usr/bin/g++ *' \"a b\" c\\ d", w, err) &&
              w == Words({"--query-driver=/usr/bin/g++ *", "a b", "c d"}),
          "quotes and backslash keep spaces; quotes join with the rest of the word");
    CHECK(splitWords("\"say \\\"hi\\\" \\$HOME \\n\"", w, err) &&
              w == Words({"say \"hi\" $HOME \\n"}),
          "double quotes take only the shell's escapes");
    CHECK(splitWords("'$HOME' ~/x", w, err) && w == Words({"$HOME", "~/x"}),
          "no expansion of any kind");
    CHECK(splitWords("''", w, err) && w == Words({""}), "an empty quoted word is a word");
    CHECK(splitWords("", w, err) && w.empty(), "nothing is no words");
    CHECK(!splitWords("'open", w, err) && err.find("'") != std::string::npos,
          "an unterminated single quote is an error");
    CHECK(!splitWords("\"open", w, err), "an unterminated double quote is an error");
    CHECK(!splitWords("x\\", w, err), "a trailing backslash is an error");
}

void testFamilies() {
    CHECK(serverFamilyFromName("c") == "cpp" && serverFamilyFromName("C++") == "cpp" &&
              serverFamilyFromName("cpp") == "cpp",
          "C and C++ are one server (clangd)");
    CHECK(serverFamilyFromName("js") == "typescript" &&
              serverFamilyFromName("JavaScript") == "typescript" &&
              serverFamilyFromName("ts") == "typescript",
          "JavaScript and TypeScript are one server");
    for (const char* n : {"rust", "python", "go", "swift", "java", "kotlin", "ruby", "haskell"})
        CHECK(serverFamilyFromName(n) == n, std::string(n) + " is its own");
    CHECK(serverFamilyFromName("kt") == "kotlin" && serverFamilyFromName("RB") == "ruby" &&
              serverFamilyFromName("hs") == "haskell",
          "the file extensions are accepted as names");
    CHECK(serverFamilyName(Language::Kotlin) == "kotlin" && serverFamilyName(Language::Ruby) == "ruby" &&
              serverFamilyName(Language::Haskell) == "haskell",
          "each of the three is its own family");
    CHECK(serverFamilyFromName("php").empty(), "no server, no name");
    CHECK(serverFamilyName(Language::C) == "cpp" && serverFamilyName(Language::JavaScript) ==
                                                         "typescript",
          "a language maps to its family");
    CHECK(serverFamilyName(Language::Unknown).empty(), "unknown has none");
}

void testApplyRejectsMalformedLines() {
    ServerSettings s;
    std::string err;
    CHECK(!apply(s, "", "lsp-server", "/x", &err) && err.find("<language>") != std::string::npos,
          "a missing language says how to write the line: " + err);
    CHECK(!apply(s, "", "lsp-server cobol", "/x", &err) &&
              err.find("cobol") != std::string::npos && err.find("cpp") != std::string::npos,
          "an unknown language is named, with the accepted ones: " + err);
    CHECK(!apply(s, "", "lsp-server cpp extra", "/x", &err), "two languages is malformed");
    CHECK(!apply(s, "", "lsp-flags cpp", "/x", &err), "only the three settings");
    CHECK(!apply(s, "", "lsp-args cpp", "'open", &err) && err.find("lsp-args cpp") == 0,
          "an unsplittable value names the setting: " + err);
    CHECK(s.empty(), "nothing malformed was kept");
    CHECK(ServerSettings::isSettingKey("LSP-Server cpp") &&
              ServerSettings::isSettingKey("lsp-args") && !ServerSettings::isSettingKey("log"),
          "isSettingKey looks at the first word, any case");
}

void testResolveGlobalAndSections() {
    TempHome home;
    const fs::path src = home.dir.path / "src";
    fs::create_directories(src / "llvm" / "sub");
    fs::create_directories(src / "llvm-old");
    fs::create_directories(src / "other");
    ServerSettings s;
    CHECK(apply(s, "", "lsp-server cpp", "/opt/clangd-18 --log=error"), "global server");
    CHECK(apply(s, "", "lsp-args c", "-j=8"), "global args via the c alias");
    CHECK(apply(s, "~/src/llvm", "lsp-server cpp", "/opt/clangd-19"), "section server");
    CHECK(apply(s, "src/llvm/sub", "lsp-args cpp", ""), "a deeper section clears the flags");

    auto r = s.resolve(Language::Cpp, (src / "other").string());
    CHECK(r.command == Words({"/opt/clangd-18", "--log=error"}) && r.extraArgs == Words({"-j=8"}),
          "outside every section: the global settings");
    CHECK(r.commandOrigin == "test.conf:1" && r.argsOrigin == "test.conf:1",
          "origins are kept");

    r = s.resolve(Language::C, (src / "llvm").string());
    CHECK(r.command == Words({"/opt/clangd-19"}) && r.extraArgs == Words({"-j=8"}),
          "a section overrides only what it sets; C shares C++'s settings");

    r = s.resolve(Language::Cpp, (src / "llvm" / "sub").string());
    CHECK(r.command == Words({"/opt/clangd-19"}) && r.extraArgs.empty() && !r.argsOrigin.empty(),
          "the deepest section wins per setting, and an empty value clears");

    r = s.resolve(Language::Cpp, (src / "llvm-old").string());
    CHECK(r.command == Words({"/opt/clangd-18", "--log=error"}),
          "a sibling sharing a name prefix does not match");

    r = s.resolve(Language::Go, (src / "llvm").string());
    CHECK(r.command.empty() && r.extraArgs.empty() && r.commandOrigin.empty(),
          "other languages are untouched");

    // A clone reached through a symlink matches the section of its target.
    fs::create_directory_symlink(src / "llvm", home.dir.path / "link");
    r = s.resolve(Language::Cpp, (home.dir.path / "link").string());
    CHECK(r.command == Words({"/opt/clangd-19"}), "symlinks are resolved before matching");

    ServerSettings undo;
    apply(undo, "", "lsp-server go", "/opt/gopls");
    apply(undo, "/", "lsp-server go", "");
    CHECK(undo.resolve(Language::Go, (src / "other").string()).command.empty(),
          "an empty lsp-server in a section means the built-in server again");

    ServerSettings later;
    apply(later, "", "lsp-server rust", "/a");
    apply(later, "", "lsp-server rust", "/b");
    CHECK(later.resolve(Language::Rust, src.string()).command == Words({"/b"}),
          "a later line for the same scope replaces an earlier one");
}

void testTimeSettings() {
    TempHome home;
    const fs::path src = home.dir.path / "src";
    fs::create_directories(src / "big" / "sub");
    fs::create_directories(src / "other");
    const auto busy = static_cast<size_t>(TimeSetting::BusyRetry);
    std::string err;

    // The five names and what each is without a setting.
    const std::vector<std::pair<std::string, int>> expected = {
        {"lsp-busy-retry", 180}, {"lsp-quiet-retry", 5}, {"lsp-start-timeout", 120},
        {"lsp-request-timeout", 30}, {"lsp-prepare-timeout", 60}};
    CHECK(timeSettings().size() == expected.size(), "five time settings");
    const ResolvedServerSettings unset = ServerSettings().resolve(Language::Haskell, src.string());
    for (size_t i = 0; i < expected.size(); ++i) {
        const auto& t = timeSettings()[i];
        CHECK(static_cast<size_t>(t.id) == i && expected[i].first == t.key &&
                  expected[i].second == t.defaultSeconds,
              "name and built-in value of " + expected[i].first);
        CHECK(ServerSettings::isSettingKey(expected[i].first + " haskell"), expected[i].first + " is a setting");
        CHECK(unset.times[i].seconds == 0 && unset.times[i].origin.empty() &&
                  unset.seconds(t.id) == expected[i].second,
              expected[i].first + " unset: nothing recorded, the built-in value in force");
        // Each is its own setting: setting one leaves the other four alone.
        ServerSettings one;
        CHECK(apply(one, "", expected[i].first + " go", "77"), "set " + expected[i].first);
        const auto r = one.resolve(Language::Go, src.string());
        for (size_t j = 0; j < expected.size(); ++j) {
            CHECK(r.seconds(timeSettings()[j].id) == (i == j ? 77 : expected[j].second),
                  expected[i].first + " changes only itself (" + expected[j].first + ")");
        }
        CHECK(r.command.empty() && r.extraArgs.empty(), "and neither the command nor the flags");
        const auto j = r.toJson();
        CHECK(j["times"].size() == 1 && j["times"][expected[i].first]["seconds"] == 77 &&
                  j["times"][expected[i].first]["origin"] == "test.conf:1",
              "the JSON lists the one that is set, with its origin");
        for (const char* bad : {"0", "-5", "3m", "1.5", "ten", "90 90", "86401", "9999999999"}) {
            ServerSettings t2;
            CHECK(!apply(t2, "", expected[i].first + " go", bad, &err) &&
                      err.find(expected[i].first + " go") == 0 &&
                      err.find("86400") != std::string::npos && t2.empty(),
                  std::string("'") + bad + "' is refused, naming the setting and the range: " + err);
        }
    }
    CHECK(unset.toJson()["times"].is_object() && unset.toJson()["times"].empty(), "no setting: an empty object");

    // The name this replaced is not a setting, and the error lists the real ones.
    ServerSettings old;
    CHECK(!ServerSettings::isSettingKey("lsp-wait haskell"), "lsp-wait is not a setting");
    CHECK(!apply(old, "", "lsp-wait haskell", "600", &err) && err.find("lsp-busy-retry") != std::string::npos &&
              err.find("lsp-prepare-timeout") != std::string::npos,
          "and the refusal names the settings there are: " + err);

    // Scoping, as for the command and the flags.
    ServerSettings s;
    CHECK(apply(s, "", "lsp-busy-retry hs", "600"), "global, by alias");
    CHECK(apply(s, "~/src/big", "LSP-Busy-Retry haskell", " 01800 "), "section; case, zeros and spaces are fine");
    CHECK(apply(s, "~/src/big/sub", "lsp-busy-retry haskell", ""), "an empty value is accepted");
    CHECK(apply(s, "~/src/big", "lsp-request-timeout haskell", "90"), "a second limit in the section");
    auto r = s.resolve(Language::Haskell, (src / "other").string());
    CHECK(r.times[busy].seconds == 600 && r.times[busy].origin == "test.conf:1", "the global value, with its origin");
    CHECK(r.seconds(TimeSetting::RequestTimeout) == 30, "the section's other limit does not apply outside it");
    r = s.resolve(Language::Haskell, (src / "big").string());
    CHECK(r.seconds(TimeSetting::BusyRetry) == 1800 && r.seconds(TimeSetting::RequestTimeout) == 90,
          "the section's values under it");
    r = s.resolve(Language::Haskell, (src / "big" / "sub").string());
    CHECK(r.times[busy].seconds == 0 && r.times[busy].origin.empty() && r.seconds(TimeSetting::BusyRetry) == 180,
          "an empty value means the built-in one again");
    CHECK(r.seconds(TimeSetting::RequestTimeout) == 90, "and leaves the section above's other limit");
    CHECK(s.resolve(Language::Go, (src / "big").string()).seconds(TimeSetting::BusyRetry) == 180,
          "other languages are untouched");

    ServerSettings edge;
    CHECK(apply(edge, "", "lsp-start-timeout go", "1") && apply(edge, "/", "lsp-start-timeout go", "86400"),
          "both ends of the range");
    CHECK(edge.resolve(Language::Go, src.string()).seconds(TimeSetting::StartTimeout) == 86400, "the top of the range");

    int listed = 0;
    for (const auto& e : s.toJson())
        listed += (e["setting"] == "lsp-busy-retry" || e["setting"] == "lsp-request-timeout") ? 1 : 0;
    CHECK(listed == 4, "the settings list names every time line");
}

void testExpandSettingPath() {
    TempHome home;
    const std::string h = home.dir.path.string();
    CHECK(expandSettingPath("~") == h && expandSettingPath("$HOME") == h, "home");
    CHECK(expandSettingPath("~/src/") == h + "/src", "tilde, trailing slash dropped");
    CHECK(expandSettingPath("$HOME/src") == h + "/src", "$HOME");
    CHECK(expandSettingPath("src") == h + "/src", "relative anchors under home");
    CHECK(expandSettingPath("/srv/x") == "/srv/x", "absolute is unchanged");
}

void testLoadFile() {
    TempHome home;
    const fs::path conf = home.dir.path / "lsp.conf";
    ServerSettings s;
    bool found = true;
    std::vector<std::string> errors;
    s.loadFile(conf.string(), found, errors);
    CHECK(!found && errors.empty() && s.empty(), "a missing file is no settings, not an error");

    write(conf,
          "# my servers\n"
          "lsp-server cpp = /opt/clangd   # trailing comment\n"
          "lsp-args   cpp = --header-insertion=never\n"
          "\n"
          "[~/src/llvm]\n"
          "lsp-server cpp = /opt/clangd-19\n"
          "log = /tmp/x\n"
          "lsp-server cobol = /x\n"
          "[]\n"
          "[unclosed\n"
          "lsp-args go\n");
    s.loadFile(conf.string(), found, errors);
    CHECK(found, "found");
    CHECK(errors.size() == 5, "five bad lines reported, got " + std::to_string(errors.size()));
    if (errors.size() == 5) {
        CHECK(errors[0].find(conf.string() + ":7:") == 0, "line numbers: " + errors[0]);
        CHECK(errors[1].find(":8:") != std::string::npos && errors[1].find("cobol") != std::string::npos,
              errors[1]);
        CHECK(errors[2].find(":9:") != std::string::npos, errors[2]);
        CHECK(errors[3].find(":10:") != std::string::npos, errors[3]);
        CHECK(errors[4].find(":11:") != std::string::npos, errors[4]);
    }
    fs::create_directories(home.dir.path / "src" / "llvm");
    auto r = s.resolve(Language::Cpp, (home.dir.path / "src" / "llvm").string());
    CHECK(r.command == Words({"/opt/clangd-19"}) && r.extraArgs == Words({"--header-insertion=never"}),
          "the good lines apply");
    CHECK(r.commandOrigin == conf.string() + ":6", "origin is file:line: " + r.commandOrigin);
    CHECK(s.toJson().size() == 3, "toJson lists every setting");

    errors.clear();
    s.loadFile((home.dir.path / "gone.conf").string(), found, errors);
    CHECK(!found && s.empty(), "loading a missing file replaces what was there with nothing");
}

// A line under a malformed or empty section belongs to no path; it
// must not fall through to the section before it -- here the host-wide
// one, which would apply a setting meant for one checkout everywhere.
void testLoadFileSkipsLinesUnderABadSection() {
    TempHome home;
    const fs::path conf = home.dir.path / "lsp.conf";
    write(conf,
          "lsp-args cpp = --global\n"
          "[]\n"
          "lsp-server cpp = /from-empty-section\n"
          "[unclosed\n"
          "lsp-args cpp = --from-unclosed\n"
          "[~/src/ok]\n"
          "lsp-args go = --ok\n");
    ServerSettings s;
    bool found = false;
    std::vector<std::string> errors;
    s.loadFile(conf.string(), found, errors);
    auto r = s.resolve(Language::Cpp, home.dir.path.string());
    CHECK(r.command.empty(), "a line under [] applies nowhere");
    CHECK(r.extraArgs == Words({"--global"}), "a line under [unclosed applies nowhere");
    CHECK(errors.size() == 4, "both sections and both lines under them reported, got " +
                                  std::to_string(errors.size()));
    if (errors.size() == 4) {
        CHECK(errors[1].find(":3:") != std::string::npos &&
                  errors[1].find("ignor") != std::string::npos, errors[1]);
        CHECK(errors[3].find(":5:") != std::string::npos, errors[3]);
    }
    fs::create_directories(home.dir.path / "src" / "ok");
    CHECK(s.resolve(Language::Go, (home.dir.path / "src" / "ok").string()).extraArgs ==
              Words({"--ok"}),
          "a good section after a bad one applies");
}

void testServerCommand() {
    TempHome home;
    const fs::path ws = home.dir.path / "ws";
    fs::create_directories(ws);
    const fs::path clangd = executable(home.dir.path / "bin" / "my-clangd");
    std::string err;

    setGlobalServerSettings(ServerSettings{});
    auto builtin = LSPClient::serverCommand(Language::Go, ws.string(), err);
    CHECK(builtin && err.empty() && builtin->leadingArgs.empty() && builtin->extraArgs.empty() &&
              builtin->settings.commandOrigin.empty(),
          "no settings: the built-in server");
    CHECK(!LSPClient::serverCommand(Language::Unknown, ws.string(), err) && err.empty(),
          "no server known: nullopt without an error");

    ServerSettings s;
    apply(s, "", "lsp-server cpp", "~/bin/my-clangd --log=verbose");
    apply(s, "", "lsp-args cpp", "-j=4");
    setGlobalServerSettings(s);
    auto cmd = LSPClient::serverCommand(Language::C, ws.string(), err);
    CHECK(cmd && cmd->executable == clangd.string() && cmd->leadingArgs == Words({"--log=verbose"}) &&
              cmd->extraArgs == Words({"-j=4"}),
          "a configured command: its words lead, lsp-args trail; ~ expands: " + err);

    ServerSettings missing;
    apply(missing, "", "lsp-server cpp", "/nonexistent/clangd");
    setGlobalServerSettings(missing);
    cmd = LSPClient::serverCommand(Language::Cpp, ws.string(), err);
    CHECK(!cmd && err.find("lsp-server cpp (test.conf:1)") == 0 &&
              err.find("/nonexistent/clangd") != std::string::npos,
          "a missing binary fails, naming the setting and its origin: " + err);

    ServerSettings bare;
    apply(bare, "", "lsp-server python", "no-such-server-anywhere");
    setGlobalServerSettings(bare);
    cmd = LSPClient::serverCommand(Language::Python, ws.string(), err);
    CHECK(!cmd && err.find("not on PATH") != std::string::npos,
          "a bare name not on PATH fails instead of falling back: " + err);

    ServerSettings onPath;
    apply(onPath, "", "lsp-server python", "sh -c true");
    setGlobalServerSettings(onPath);
    cmd = LSPClient::serverCommand(Language::Python, ws.string(), err);
    CHECK(cmd && cmd->executable.find('/') != std::string::npos &&
              cmd->leadingArgs == Words({"-c", "true"}),
          "a bare name is looked up on PATH: " + err);

    setGlobalServerSettings(ServerSettings{});
}

void testCApi() {
    TempHome home;
    const fs::path clangd = executable(home.dir.path / "clangd-x");
    grc_lsp_settings_clear();
    char* err = nullptr;
    CHECK(grc_lsp_settings_is_key("lsp-args cpp") && !grc_lsp_settings_is_key("allow-root"),
          "is_key");
    CHECK(!grc_lsp_settings_apply(nullptr, "lsp-server", "/x", "a.conf:3", &err) && err != nullptr,
          "apply reports a malformed line");
    grc_free_string(err);
    CHECK(grc_lsp_settings_apply("", "lsp-server cpp", clangd.c_str(), "a.conf:4", &err) &&
              err == nullptr,
          "apply");
    char* raw = grc_language_server_command_json(GRC_LANG_CPP, home.dir.path.c_str());
    auto j = nlohmann::json::parse(raw);
    grc_free_string(raw);
    CHECK(j["command"] == nlohmann::json::array({clangd.string()}) &&
              j["settings"]["commandOrigin"] == "a.conf:4",
          "command_json: " + j.dump());
    raw = grc_lsp_settings_json();
    CHECK(nlohmann::json::parse(raw).size() == 1, "settings_json");
    grc_free_string(raw);
    CHECK(grc_language_server_command_json(GRC_LANG_UNKNOWN, "/") == nullptr,
          "NULL for a language without a server");

    write(home.dir.path / "lsp.conf", "lsp-server go = /nope/gopls\nbogus\n");
    raw = grc_lsp_settings_load_file((home.dir.path / "lsp.conf").c_str());
    j = nlohmann::json::parse(raw);
    grc_free_string(raw);
    CHECK(j["found"] == true && j["errors"].size() == 1, "load_file: " + j.dump());
    raw = grc_language_server_command_json(GRC_LANG_CPP, home.dir.path.c_str());
    j = nlohmann::json::parse(raw);
    grc_free_string(raw);
    CHECK(j["command"].size() == 1 && j["command"][0] != clangd.string(),
          "load_file replaced the earlier settings");
    raw = grc_language_server_command_json(GRC_LANG_GO, home.dir.path.c_str());
    j = nlohmann::json::parse(raw);
    grc_free_string(raw);
    CHECK(j.contains("error") && j["error"].get<std::string>().find("lsp.conf:1") != std::string::npos,
          "command_json reports an unusable command: " + j.dump());
    grc_lsp_settings_clear();
}
}  // namespace

int main() {
    testSplitWords();
    testFamilies();
    testApplyRejectsMalformedLines();
    testResolveGlobalAndSections();
    testTimeSettings();
    testExpandSettingPath();
    testLoadFile();
    testLoadFileSkipsLinesUnderABadSection();
    testServerCommand();
    testCApi();
    if (g_failures == 0) std::cout << "lsp_server_settings_tests: all passed" << std::endl;
    return g_failures == 0 ? 0 : 1;
}
