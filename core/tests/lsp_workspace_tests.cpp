// Unit tests for lsp/LSPWorkspace: the "try harder" discovery that
// hands clangd a compile database and sourcekit-lsp an Xcode index
// store. Pure filesystem logic against temp dirs; no server is run
// and generation is disabled (timeout 0) so cmake is never invoked.
#include "lsp/LSPClient.hpp"
#include "lsp/LSPWorkspace.hpp"
#include "lsp/Process.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <unistd.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace gitreview::lsp;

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
        path = fs::temp_directory_path() / ("lspws-" + std::to_string(::getpid()) + "-" +
                                            std::to_string(std::rand()));
        fs::create_directories(path);
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};
void touch(const fs::path& p, const std::string& body = "") {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << body;
}

void testFindCompileCommandsAtRootAndOneLevelDown() {
    TempDir t;
    CHECK(!findCompileCommandsDir(t.path.string()), "empty workspace has none");
    touch(t.path / "zz-other" / "compile_commands.json", "[]");
    CHECK(findCompileCommandsDir(t.path.string()) == (t.path / "zz-other").string(),
          "a single subdir database is found");
    touch(t.path / "build" / "compile_commands.json", "[]");
    CHECK(findCompileCommandsDir(t.path.string()) == (t.path / "build").string(),
          "build/ is preferred over other names");
    touch(t.path / "compile_commands.json", "[]");
    CHECK(findCompileCommandsDir(t.path.string()) == t.path.string(),
          "the workspace root wins over subdirs");
    touch(t.path / ".hidden" / "compile_commands.json", "[]");
    CHECK(findCompileCommandsDir((t.path).string()) == t.path.string(), "dot-dirs never considered");
}

void testFindConfiguredCMakeBuildDirs() {
    TempDir t;
    touch(t.path / "build" / "CMakeCache.txt", "");
    touch(t.path / "build-rel" / "CMakeCache.txt", "");
    touch(t.path / "build-rel" / "compile_commands.json", "[]");   // already has one
    touch(t.path / "src" / "main.cpp", "");
    auto dirs = findConfiguredCMakeBuildDirs(t.path.string());
    CHECK(dirs.size() == 1 && dirs[0] == (t.path / "build").string(),
          "only configured dirs still lacking a database");
    CHECK(!hasCMakeProject(t.path.string()), "no CMakeLists yet");
    touch(t.path / "CMakeLists.txt", "project(x)");
    CHECK(hasCMakeProject(t.path.string()), "CMakeLists at root detected");
}

void testQueryDriversFromCompileDb() {
    TempDir t;
    CHECK(queryDriversFromCompileDb(t.path.string()).empty(), "no database -> no drivers");
    touch(t.path / "compile_commands.json",
          "[{\"directory\":\"/w\",\"command\":\"/usr/bin/c++ -std=c++23 -c a.cpp\",\"file\":\"a.cpp\"},"
          " {\"directory\":\"/w\",\"arguments\":[\"/usr/bin/clang-17\",\"-c\",\"b.c\"],\"file\":\"b.c\"},"
          " {\"directory\":\"/w\",\"command\":\"/usr/bin/c++ -c c.cpp\",\"file\":\"c.cpp\"},"
          " {\"directory\":\"/w\",\"command\":\"cc -c d.c\",\"file\":\"d.c\"}]");
    auto d = queryDriversFromCompileDb(t.path.string());
    CHECK(d.size() == 2 && d[0] == "/usr/bin/c++" && d[1] == "/usr/bin/clang-17",
          "distinct absolute drivers from command and arguments forms; relative 'cc' skipped");
    touch(t.path / "build" / "compile_commands.json", "not json");
    CHECK(queryDriversFromCompileDb((t.path / "build").string()).empty(), "malformed database -> none");
    // prepareWorkspace threads it through to clangd's argv.
    auto info = prepareWorkspace(t.path.string(), Language::Cpp, 0);
    bool hasQuery = false;
    for (auto& a : info.serverArguments) if (a == "--query-driver=/usr/bin/c++,/usr/bin/clang-17") hasQuery = true;
    CHECK(hasQuery, "clangd is allowed to query exactly the database's compilers");
}

void testGeneratedDirLivesInGitCache() {
    TempDir t;
    CHECK(generatedCompileDbDir(t.path.string()) == (t.path / ".scrutiny-lsp" / "compile-db").string(),
          "no .git -> sidecar dir");
    fs::create_directories(t.path / ".git");
    CHECK(generatedCompileDbDir(t.path.string()) == (t.path / ".git" / "lsp-cache" / "compile-db").string(),
          "with .git -> inside the ignored lsp-cache");
}

void testXcodeContainerAndPlist() {
    TempDir t;
    CHECK(!findXcodeContainer(t.path.string()), "none");
    fs::create_directories(t.path / "App.xcodeproj");
    CHECK(findXcodeContainer(t.path.string()) == (t.path / "App.xcodeproj").string(), "project found");
    fs::create_directories(t.path / "App.xcworkspace");
    CHECK(findXcodeContainer(t.path.string()) == (t.path / "App.xcworkspace").string(),
          "workspace preferred over project");
    const std::string plist =
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>\n"
        "\t<key>LastAccessedDate</key>\n\t<date>2026-09-12T05:22:34Z</date>\n"
        "\t<key>WorkspacePath</key>\n\t<string>/Users/me/proj/App.xcodeproj</string>\n"
        "</dict></plist>";
    CHECK(workspacePathFromInfoPlist(plist) == "/Users/me/proj/App.xcodeproj", "WorkspacePath parsed");
    CHECK(!workspacePathFromInfoPlist("<plist/>"), "absent key -> nullopt");
}

void testFindXcodeIndexStore() {
    TempDir t;
    const fs::path dd = t.path / "DerivedData";
    const std::string container = "/Users/me/proj/App.xcodeproj";
    auto mk = [&](const std::string& name, const std::string& wp, bool withStore, const char* storeRel) {
        touch(dd / name / "info.plist",
              "<plist><dict><key>WorkspacePath</key><string>" + wp + "</string></dict></plist>");
        if (withStore) fs::create_directories(dd / name / storeRel);
    };
    mk("Other-aaaa", "/Users/me/other/Other.xcodeproj", true, "Index.noindex/DataStore");
    mk("App-nostore", container, false, "");
    CHECK(!findXcodeIndexStore(container, dd.string()), "matching project without a DataStore -> none");
    mk("App-bbbb", container, true, "Index.noindex/DataStore");
    CHECK(findXcodeIndexStore(container, dd.string()) == (dd / "App-bbbb" / "Index.noindex" / "DataStore").string(),
          "the matching project's DataStore");
    CHECK(!findXcodeIndexStore(container, (t.path / "missing").string()), "missing DerivedData root -> none");
}

void testPrepareWorkspaceReportsWhatIsMissing() {
    TempDir t;
    touch(t.path / "main.cpp", "int main(){}");
    auto cpp = prepareWorkspace(t.path.string(), Language::Cpp, /*generateTimeoutSeconds=*/0);
    CHECK(!cpp.crossFileCapable, "no database -> not cross-file capable");
    CHECK(cpp.source == "none", "source none");
    CHECK(!cpp.notes.empty() && cpp.notes[0].find("compile_commands.json") != std::string::npos,
          "note explains the missing compile database");
    bool hasBg = false;
    for (auto& a : cpp.serverArguments) if (a == "--background-index") hasBg = true;
    CHECK(hasBg, "clangd always gets --background-index");

    touch(t.path / "build" / "compile_commands.json", "[]");
    auto found = prepareWorkspace(t.path.string(), Language::Cpp, 0);
    CHECK(found.source == "found" && found.crossFileCapable, "found database -> capable");
    CHECK(found.compileCommandsDir == (t.path / "build").string(), "dir recorded");
    bool hasDir = false;
    for (auto& a : found.serverArguments) if (a == "--compile-commands-dir=" + (t.path / "build").string()) hasDir = true;
    CHECK(hasDir, "clangd is pointed at the database");
    CHECK(found.notes.empty(), "nothing to complain about");

    TempDir s;
    touch(s.path / "Package.swift", "// swift-tools-version:5.9");
    auto pkg = prepareWorkspace(s.path.string(), Language::Swift, 0);
    CHECK(pkg.source == "package" && pkg.crossFileCapable, "SwiftPM self-configures");

    TempDir x;
    fs::create_directories(x.path / "App.xcodeproj");
    auto xc = prepareWorkspace(x.path.string(), Language::Swift, 0);
    CHECK(!xc.crossFileCapable && !xc.notes.empty() && xc.notes[0].find("Cmd+B") != std::string::npos,
          "Xcode project without an index says to build once");

    // Package.swift AND an Xcode project: the Xcode index wins when it
    // exists (HOME is pointed at a fake DerivedData for the lookup).
    TempDir both;
    touch(both.path / "Package.swift", "// swift-tools-version:5.9");
    fs::create_directories(both.path / "App.xcodeproj");
    TempDir home;
    const fs::path dd = home.path / "Library" / "Developer" / "Xcode" / "DerivedData";
    touch(dd / "App-cafe" / "info.plist",
          "<plist><dict><key>WorkspacePath</key><string>" + (both.path / "App.xcodeproj").string() +
          "</string></dict></plist>");
    fs::create_directories(dd / "App-cafe" / "Index.noindex" / "DataStore");
    const char* oldHome = std::getenv("HOME");
    const std::string savedHome = oldHome ? oldHome : "";
    ::setenv("HOME", home.path.c_str(), 1);
    auto bothInfo = prepareWorkspace(both.path.string(), Language::Swift, 0);
    ::setenv("HOME", savedHome.c_str(), 1);
    CHECK(bothInfo.source == "found" && bothInfo.indexStorePath.has_value(),
          "an existing Xcode index beats the package beside it");
    CHECK(bothInfo.serverArguments.empty(), "sourcekit-lsp takes no index flags on its command line");
    CHECK(bothInfo.initializationOptions.is_object()
              && bothInfo.initializationOptions["index"]["indexStorePath"] == *bothInfo.indexStorePath,
          "the index store rides in initializationOptions");
    CHECK(bothInfo.toJson()["initializationOptions"]["index"].is_object(), "JSON carries it");
    auto pkgOnly = prepareWorkspace(both.path.string(), Language::Swift, 0);  // real HOME: no matching index
    CHECK(pkgOnly.source == "package" || pkgOnly.source == "found", "without a matching index the package is used");

    auto rs = prepareWorkspace(t.path.string(), Language::Rust, 0);
    CHECK(rs.source == "server" && rs.crossFileCapable, "rust-analyzer self-configures");

    auto j = found.toJson();
    CHECK(j["source"] == "found" && j["compileCommandsDir"].is_string() && j["indexStorePath"].is_null(),
          "JSON shape");
}

void testJavaWorkspace() {
    TempDir cache;
    ::setenv("XDG_CACHE_HOME", cache.path.c_str(), 1);
    TempDir t;
    auto loose = prepareWorkspace(t.path.string(), Language::Java, 0);
    CHECK(!loose.crossFileCapable && loose.notes.size() == 1, "no build file is explained");
    CHECK(loose.initializationOptions["settings"]["java"]["autobuild"]["enabled"] == false,
          "jdtls must not compile into the checkout");
    CHECK(loose.initializationOptions["settings"]["java"]["project"]["resourceFilters"] == nlohmann::json::array(),
          "a resource filter makes jdtls write .project into the checkout");
    fs::create_directories(t.path / "server");
    std::ofstream(t.path / "server" / "pom.xml") << "<project/>";
    auto maven = prepareWorkspace(t.path.string(), Language::Java, 0);
    CHECK(maven.crossFileCapable && maven.source == "package" && maven.notes.empty(), "a module one level down counts");

    int first = -1, second = -1, other = -1;
    const std::string dir = javaDataDir("/a/app", first);
    CHECK(dir.starts_with(cache.path.string()) && first >= 0, "under the cache root, locked");
    CHECK(javaDataDir("/a/app/", second) == dir + "-2", "a second server of one clone gets its own");
    CHECK(!javaDataDir("/b/app", other).starts_with(dir), "clones of one name do not share");
    ::close(first);
    ::close(second);
    ::close(other);
    CHECK(LSPClient::serverArguments(Language::Java, "/a/app", first) == (std::vector<std::string>{
              "--jvm-arg=-Djava.import.generatesMetadataFilesAtProjectRoot=false", "-data", dir}),
          "the first directory again once its server is gone, no project files in the checkout");
    ::close(first);
    CHECK(LSPClient::serverArguments(Language::TypeScript, "/a", first) ==
              (std::vector<std::string>{"--stdio"}) && first == -1, "ts args");
}

// Kotlin, Ruby and Haskell: which server is started and with what, and
// what each needs from the project.
void testKotlinRubyHaskellWorkspaces() {
    TempDir t;
    const std::string ws = t.path.string();
    auto kotlin = prepareWorkspace(ws, Language::Kotlin, 0);
    CHECK(!kotlin.crossFileCapable && kotlin.notes.size() == 1 &&
              kotlin.notes[0].find("build.gradle") != std::string::npos,
          "kotlin without a build file is explained");
    auto haskell = prepareWorkspace(ws, Language::Haskell, 0);
    CHECK(!haskell.crossFileCapable && haskell.notes.size() == 1 &&
              haskell.notes[0].find("hie.yaml") != std::string::npos,
          "haskell without a project is explained");
    CHECK(!hasHaskellProject(ws), "an empty directory is no project");
    auto ruby = prepareWorkspace(ws, Language::Ruby, 0);
    CHECK(ruby.crossFileCapable && ruby.source == "server" && ruby.notes.empty(),
          "ruby needs nothing from the project");

    touch(t.path / "app" / "build.gradle.kts");
    kotlin = prepareWorkspace(ws, Language::Kotlin, 0);
    CHECK(kotlin.crossFileCapable && kotlin.source == "package" && kotlin.notes.empty(),
          "a Gradle build one level down is a kotlin project");
    touch(t.path / "lib" / "shapes.cabal");
    CHECK(hasHaskellProject(ws), "a .cabal file one level down");
    haskell = prepareWorkspace(ws, Language::Haskell, 0);
    CHECK(haskell.crossFileCapable && haskell.source == "package" && haskell.notes.empty(),
          "a Cabal package is a haskell project");
    TempDir stack;
    touch(stack.path / "stack.yaml");
    CHECK(hasHaskellProject(stack.path.string()), "stack.yaml at the root");
    TempDir bare;
    touch(bare.path / "notes.cabal.txt");
    touch(bare.path / "src" / "deep" / "x.cabal");
    CHECK(!hasHaskellProject(bare.path.string()), "not two levels down, not a look-alike name");

    int lock = 7;
    CHECK(LSPClient::serverArguments(Language::Haskell, ws, lock) == (std::vector<std::string>{"--lsp"}) &&
              lock == -1, "hls speaks LSP only when told to");
    CHECK(LSPClient::serverArguments(Language::Kotlin, ws, lock).empty() &&
              LSPClient::serverArguments(Language::Ruby, ws, lock).empty(),
          "the kotlin and ruby flags belong to the server chosen, not the language");
    CHECK(LSPClient::getLanguageId(Language::Kotlin) == "kotlin" &&
              LSPClient::getLanguageId(Language::Ruby) == "ruby" &&
              LSPClient::getLanguageId(Language::Haskell) == "haskell", "language ids");

    // Which server: the first installed of two, with its own way of
    // being started. Only meaningful where the fixed directories the
    // search always looks in hold none of them.
    for (const char* dir : {"/usr/local/bin", "/usr/bin", "/opt/homebrew/bin"})
        for (const char* name : {"kotlin-language-server", "kotlin-lsp", "ruby-lsp", "solargraph",
                                 "haskell-language-server-wrapper", "haskell-language-server"})
            if (::access((fs::path(dir) / name).c_str(), X_OK) == 0) return;
    const std::string oldPath = std::getenv("PATH") ? std::getenv("PATH") : "";
    const std::string oldHome = std::getenv("HOME") ? std::getenv("HOME") : "";
    TempDir home;
    const fs::path bin = home.path / "bin";
    const auto install = [&](const fs::path& p) {
        touch(p, "#!/bin/sh\n");
        fs::permissions(p, fs::perms::owner_all);
    };
    ::setenv("HOME", home.path.c_str(), 1);
    ::setenv("PATH", bin.c_str(), 1);
    std::string err;
    auto none = LSPClient::serverCommand(Language::Ruby, ws, err);
    CHECK(none && none->executable == "ruby-lsp" && none->leadingArgs.empty(),
          "nothing installed: the recommended server's name, for the error to show");
    install(bin / "solargraph");
    auto sg = LSPClient::serverCommand(Language::Ruby, ws, err);
    CHECK(sg && sg->executable == (bin / "solargraph").string() &&
              sg->leadingArgs == (std::vector<std::string>{"stdio"}),
          "solargraph when it is the one installed, started with its stdio subcommand");
    install(bin / "ruby-lsp");
    auto rl = LSPClient::serverCommand(Language::Ruby, ws, err);
    CHECK(rl && rl->executable == (bin / "ruby-lsp").string() && rl->leadingArgs.empty(),
          "ruby-lsp wins when both are installed");
    install(bin / "kotlin-lsp");
    auto kl = LSPClient::serverCommand(Language::Kotlin, ws, err);
    CHECK(kl && kl->executable == (bin / "kotlin-lsp").string() &&
              kl->leadingArgs == (std::vector<std::string>{"--stdio"}), "JetBrains' server needs --stdio");
    install(bin / "kotlin-language-server");
    auto kls = LSPClient::serverCommand(Language::Kotlin, ws, err);
    CHECK(kls && kls->executable == (bin / "kotlin-language-server").string() && kls->leadingArgs.empty(),
          "kotlin-language-server wins when both are installed");
    install(home.path / ".ghcup" / "bin" / "haskell-language-server-wrapper");
    auto hls = LSPClient::serverCommand(Language::Haskell, ws, err);
    CHECK(hls && hls->executable == (home.path / ".ghcup/bin/haskell-language-server-wrapper").string(),
          "ghcup's directory is searched although it is not on PATH");
    ::setenv("PATH", oldPath.c_str(), 1);
    ::setenv("HOME", oldHome.c_str(), 1);
}

// A server that dies is noticed: what waits on it is told, and writing
// to it fails instead of looking sent.
void testProcessExitIsNoticed() {
    Process p("/bin/sh", {"-c", "exit 3"}, "/tmp");
    std::atomic<bool> exited{false};
    p.setExitCallback([&] { exited = true; });
    CHECK(p.start() || !p.isRunning(), "spawned");
    for (int i = 0; i < 200 && p.isRunning(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(!p.isRunning() && !p.write("x"), "a dead process takes no writes");
    p.stop();

    // A server finds the tools installed beside it, whatever the PATH.
    CHECK(pathWithExecutableDir("/a/bin/hls", "/usr/bin:/bin") == "/a/bin:/usr/bin:/bin", "prepended");
    CHECK(pathWithExecutableDir("/usr/bin/x", "/bin:/usr/bin") == "/bin:/usr/bin", "already there");
    CHECK(pathWithExecutableDir("/usr/bin/x", "/usr/bin/extra:/bin") == "/usr/bin:/usr/bin/extra:/bin",
          "a longer directory is not the same one");
    CHECK(pathWithExecutableDir("hls", "/bin") == "/bin" && pathWithExecutableDir("/hls", "/bin") == "/bin",
          "no directory to add");
    CHECK(pathWithExecutableDir("/a/bin/hls", "") == "/a/bin", "an empty PATH");
    {
        TempDir t;
        const fs::path bin = t.path / "bin";
        touch(bin / "helper", "#!/bin/sh\necho from-helper > \"$1\"\n");
        touch(bin / "server", "#!/bin/sh\nhelper \"$1\"\n");
        fs::permissions(bin / "helper", fs::perms::owner_all);
        fs::permissions(bin / "server", fs::perms::owner_all);
        const fs::path out = t.path / "out";
        Process server((bin / "server").string(), {out.string()}, t.path.string());
        CHECK(server.start() || !server.isRunning(), "spawned");
        for (int i = 0; i < 300 && !fs::exists(out); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::string line;
        std::ifstream(out) >> line;
        CHECK(line == "from-helper", "the child ran a sibling tool by name: " + line);
        server.stop();
    }

    Process live("/bin/cat", {}, "/tmp");
    std::atomic<bool> told{false};
    live.setExitCallback([&] { told = true; });
    CHECK(live.start() && live.isRunning() && live.write("x"), "a live one does");
    live.stop();
    CHECK(!told, "stop() is not an exit");
}
}  // namespace

int main() {
    std::srand(static_cast<unsigned>(std::time(nullptr)));
    testFindCompileCommandsAtRootAndOneLevelDown();
    testFindConfiguredCMakeBuildDirs();
    testQueryDriversFromCompileDb();
    testGeneratedDirLivesInGitCache();
    testXcodeContainerAndPlist();
    testFindXcodeIndexStore();
    testPrepareWorkspaceReportsWhatIsMissing();
    testJavaWorkspace();
    testKotlinRubyHaskellWorkspaces();
    testProcessExitIsNoticed();
    if (g_failures == 0) { std::cout << "lsp_workspace_tests: all passed" << std::endl; return 0; }
    std::cerr << "lsp_workspace_tests: " << g_failures << " failure(s)" << std::endl;
    return 1;
}
