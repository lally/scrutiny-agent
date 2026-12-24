// LSPClient.hpp
// C++ LSP Client implementation

#ifndef LSP_CLIENT_HPP
#define LSP_CLIENT_HPP

#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <future>
#include <optional>

#include "LSPTypes.hpp"

namespace gitreview {

// Forward declarations
namespace db { class LSPCache; }

namespace lsp {

// Forward declarations
class Process;

enum class Language {
    Unknown = 0,
    Rust,
    Python,
    JavaScript,
    TypeScript,
    Go,
    Cpp,
    C,
    Swift,
    Java,
    Kotlin,
    Ruby,
    Haskell
};

struct LanguageServerConfig {
    std::string executable;
    std::vector<std::string> arguments;
};

}  // namespace lsp
}  // namespace gitreview
#include "lsp/LSPWorkspace.hpp"
#include "lsp/LSPServerSettings.hpp"
namespace gitreview {
namespace lsp {

// Hover result
struct LSPHover {
    std::string contents;  // Markdown content
    std::optional<LSPRange> range;
};

// Symbol kinds (subset of LSP spec)
enum class SymbolKind {
    File = 1,
    Module = 2,
    Namespace = 3,
    Package = 4,
    Class = 5,
    Method = 6,
    Property = 7,
    Field = 8,
    Constructor = 9,
    Enum = 10,
    Interface = 11,
    Function = 12,
    Variable = 13,
    Constant = 14,
    String = 15,
    Number = 16,
    Boolean = 17,
    Array = 18,
    Object = 19,
    Key = 20,
    Null = 21,
    EnumMember = 22,
    Struct = 23,
    Event = 24,
    Operator = 25,
    TypeParameter = 26
};

std::string symbolKindToString(SymbolKind kind);
SymbolKind symbolKindFromInt(int kind);

// Document symbol (for outline)
struct LSPDocumentSymbol {
    std::string name;
    std::string detail;
    SymbolKind kind;
    LSPRange range;
    LSPRange selectionRange;
    std::vector<LSPDocumentSymbol> children;
};

// Folding range kind
enum class FoldingRangeKind {
    Comment,
    Imports,
    Region
};

std::string foldingRangeKindToString(FoldingRangeKind kind);

// Folding range
struct LSPFoldingRange {
    int startLine = 0;
    int endLine = 0;
    std::optional<FoldingRangeKind> kind;
};

// Workspace symbol
struct LSPSymbolInformation {
    std::string name;
    SymbolKind kind;
    LSPLocation location;
    std::string containerName;
};

class LSPClient {
public:
    using DefinitionCallback = std::function<void(LSPError, std::vector<LSPLocation>)>;
    using ReferencesCallback = std::function<void(LSPError, std::vector<LSPLocation>)>;
    using HoverCallback = std::function<void(LSPError, std::optional<LSPHover>)>;
    using DocumentSymbolsCallback = std::function<void(LSPError, std::vector<LSPDocumentSymbol>)>;
    using WorkspaceSymbolsCallback = std::function<void(LSPError, std::vector<LSPSymbolInformation>)>;
    using FoldingRangeCallback = std::function<void(LSPError, std::vector<LSPFoldingRange>)>;

    explicit LSPClient(std::string workspacePath, Language language);
    ~LSPClient();

    // Non-copyable
    LSPClient(const LSPClient&) = delete;
    LSPClient& operator=(const LSPClient&) = delete;

    // Movable
    LSPClient(LSPClient&&) noexcept;
    LSPClient& operator=(LSPClient&&) noexcept;

    // Cache management
    void setCache(std::shared_ptr<db::LSPCache> cache);
    void setGitSha(const std::string& sha);

    // Lifecycle
    LSPError start();
    void stop();
    bool isReady() const;

    // Document management
    LSPError didOpen(const std::string& fileUri,
                     const std::string& languageId,
                     int version,
                     const std::string& content);

    LSPError didClose(const std::string& fileUri);

    LSPError didChange(const std::string& fileUri,
                       int version,
                       const std::string& content);

    // LSP operations (synchronous)
    LSPError gotoDefinition(const std::string& fileUri,
                            LSPPosition position,
                            std::vector<LSPLocation>& outLocations);

    LSPError findReferences(const std::string& fileUri,
                            LSPPosition position,
                            bool includeDeclaration,
                            std::vector<LSPLocation>& outLocations);

    LSPError hover(const std::string& fileUri,
                   LSPPosition position,
                   std::optional<LSPHover>& outHover);

    LSPError documentSymbols(const std::string& fileUri,
                             std::vector<LSPDocumentSymbol>& outSymbols);

    LSPError workspaceSymbols(const std::string& query,
                              std::vector<LSPSymbolInformation>& outSymbols);

    /// True while the server is plausibly still warming up: it reported
    /// indexing activity (progress tokens, or "Indexing" log lines as
    /// sourcekit-lsp emits while it prepares a package) within the last
    /// few seconds, or it started moments ago and has said nothing yet.
    /// A semantic query that comes back empty in that state is retried
    /// briefly instead of being reported as "nothing" -- the difference
    /// between a symbol panel that works on the first click and one
    /// that stays empty.
    bool isWarmingUp() const;
    /// True when the most recent query gave up empty while the server
    /// was still reporting build/index activity (the answer is "still
    /// preparing", not "nothing to find").
    bool gaveUpWarming() const { return gaveUpWarming_.load(); }

    // LSP operations (asynchronous)
    void gotoDefinitionAsync(const std::string& fileUri,
                             LSPPosition position,
                             DefinitionCallback callback);

    void findReferencesAsync(const std::string& fileUri,
                             LSPPosition position,
                             bool includeDeclaration,
                             ReferencesCallback callback);

    void hoverAsync(const std::string& fileUri,
                    LSPPosition position,
                    HoverCallback callback);

    void documentSymbolsAsync(const std::string& fileUri,
                              DocumentSymbolsCallback callback);

    void workspaceSymbolsAsync(const std::string& query,
                               WorkspaceSymbolsCallback callback);

    // Folding ranges (synchronous)
    LSPError foldingRange(const std::string& fileUri,
                          std::vector<LSPFoldingRange>& outRanges);

    // Folding ranges (asynchronous)
    void foldingRangeAsync(const std::string& fileUri,
                           FoldingRangeCallback callback);

    /// The server to run for `lang` in `workspacePath`, after the
    /// `lsp-server` / `lsp-args` settings (globalServerSettings()).
    /// The full command line is `executable`, `leadingArgs`, the
    /// built-in arguments (serverArguments, then what prepareWorkspace
    /// adds), then `extraArgs`.
    struct ServerCommand {
        std::string executable;                 // absolute when found
        std::vector<std::string> leadingArgs;   // the rest of lsp-server's words
        std::vector<std::string> extraArgs;     // lsp-args
        ResolvedServerSettings settings;        // what applied, with origins
    };
    /// nullopt with `err` empty: no server is known for `lang`. nullopt
    /// with `err` set: a configured command cannot run (its binary is
    /// missing or not executable); `err` names the setting and where it
    /// was written. There is no fallback to the built-in server then:
    /// a typo must not quietly run a different server.
    static std::optional<ServerCommand> serverCommand(Language lang,
                                                      const std::string& workspacePath,
                                                      std::string& err);

    /// Command-line arguments the server for `lang` always needs in
    /// `workspacePath` (what `start()` passes, less what
    /// `prepareWorkspace` discovers). `lockFd`: see `javaDataDir`, -1
    /// when the server has no data directory. Close it after the spawn.
    static std::vector<std::string> serverArguments(Language lang, const std::string& workspacePath,
                                                    int& lockFd);

    // Accessors
    Language language() const { return language_; }

    /// What `start()` discovered/generated for this workspace (compile
    /// database, index store, notes). Valid after `start()`.
    const WorkspaceInfo& workspaceInfo() const { return workspaceInfo_; }
    const std::string& workspacePath() const { return workspacePath_; }

    // Wait for server-side indexing to complete (for servers like rust-analyzer)
    // Returns true if indexing completed, false if timed out
    bool waitForIndexing(int timeoutSeconds = 60);

    // Check if server is currently indexing
    bool isIndexing() const;

    /// The built-in server for `lang` (the one table of them): its
    /// executable, absolute when installed, and the arguments that
    /// executable needs to speak LSP on stdio. nullopt = no server.
    static std::optional<LanguageServerConfig> getServerConfig(Language lang);
    static std::string getLanguageId(Language lang);

private:

    // Protocol methods
    LSPError sendInitialize();
    void sendInitialized();

    // Message handling
    struct PendingRequest {
        std::promise<LSPResponse> promise;
    };

    LSPResponse sendRequest(const std::string& method,
                            const nlohmann::json& params);
    void sendNotification(const std::string& method,
                          const nlohmann::json& params);

    void handleOutput(const std::string& data);
    void parseMessages(const std::string& content);
    void handleResponse(const LSPResponse& response);
    void handleNotification(const std::string& method, const nlohmann::json& params);

    // Parsing helpers
    std::vector<LSPLocation> parseLocations(const nlohmann::json& result);
    std::optional<LSPLocation> parseLocation(const nlohmann::json& loc);
    std::optional<LSPHover> parseHover(const nlohmann::json& result);
    std::vector<LSPDocumentSymbol> parseDocumentSymbols(const nlohmann::json& result);
    LSPDocumentSymbol parseDocumentSymbol(const nlohmann::json& sym);
    std::vector<LSPSymbolInformation> parseSymbolInformation(const nlohmann::json& result);

    // State
    std::string workspacePath_;
    Language language_;
    WorkspaceInfo workspaceInfo_;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> running_{false};
    std::string currentGitSha_;

    // Cache
    std::shared_ptr<db::LSPCache> cache_;

    // Process management
    std::unique_ptr<Process> process_;

    // Request tracking
    std::atomic<int> nextRequestId_{1};
    std::unordered_map<int, std::shared_ptr<PendingRequest>> pendingRequests_;
    std::mutex requestsMutex_;

    // Document tracking
    std::unordered_set<std::string> openDocuments_;
    std::mutex documentsMutex_;

    // Output buffer for partial messages
    std::string outputBuffer_;
    std::mutex outputMutex_;

    // Indexing state tracking (for servers like rust-analyzer)
    std::atomic<bool> serverIndexing_{false};
    std::atomic<int> activeProgressTokens_{0};
    /// Warm-up tracking (see isWarmingUp): when the server started and
    /// when it last reported indexing activity, as steady-clock ms.
    std::atomic<long long> startedAtMs_{0};
    std::atomic<long long> lastIndexingActivityMs_{0};
    std::atomic<bool> gaveUpWarming_{false};
    /// The time limits (lsp-busy-retry, lsp-quiet-retry,
    /// lsp-start-timeout, lsp-request-timeout) in force, in ms: the
    /// settings' values or the built-in ones. Set by start().
    std::atomic<int> busyRetryMs_{180000};
    std::atomic<int> quietRetryMs_{5000};
    std::atomic<int> startTimeoutMs_{120000};
    std::atomic<int> requestTimeoutMs_{30000};
    /// jdtls answers requests while it is still importing the project,
    /// from whatever it knows so far: a references query then returns
    /// the open file's own uses, which is neither empty nor right. It
    /// says when it is done (`language/status` "ServiceReady"); until
    /// then a query waits. False only for a Java server that has not.
    std::atomic<bool> projectReady_{true};
    void waitForProject();
    void noteIndexingActivity();
    /// Server -> client requests (they carry BOTH "id" and "method",
    /// and the id may be a string). Unanswered, sourcekit-lsp never
    /// starts its `$/progress` stream for indexing, which is what
    /// tells us it is still warming up; clangd/rust-analyzer register
    /// capabilities the same way.
    void handleServerRequest(const nlohmann::json& id, const std::string& method,
                             const nlohmann::json& params);
    void sendRawMessage(const nlohmann::json& message);

    // The single-shot bodies; the public names wrap them in the
    // warm-up retry.
    LSPError gotoDefinitionOnce(const std::string& fileUri, LSPPosition position,
                                std::vector<LSPLocation>& outLocations);
    LSPError findReferencesOnce(const std::string& fileUri, LSPPosition position,
                                bool includeDeclaration, std::vector<LSPLocation>& outLocations);
    LSPError hoverOnce(const std::string& fileUri, LSPPosition position,
                       std::optional<LSPHover>& outHover);
    LSPError documentSymbolsOnce(const std::string& fileUri,
                                 std::vector<LSPDocumentSymbol>& outSymbols);
    LSPError workspaceSymbolsOnce(const std::string& query,
                                  std::vector<LSPSymbolInformation>& outSymbols);
    /// Run `attempt` (which sets `gotResults`) again while it yields
    /// nothing and the server is warming up; bounded.
    LSPError withWarmupRetry(const std::function<LSPError(bool& gotResults)>& attempt);
    std::mutex indexingMutex_;
    std::condition_variable indexingCondition_;
};

} // namespace lsp
} // namespace gitreview

#endif // LSP_CLIENT_HPP
