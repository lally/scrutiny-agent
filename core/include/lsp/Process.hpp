// Process.hpp
// Cross-platform process management for spawning LSP servers

#ifndef PROCESS_HPP
#define PROCESS_HPP

#include <string>
#include <vector>
#include <functional>
#include <memory>

namespace gitreview {
namespace lsp {

/// The PATH a child started from `executable` gets: `path` with the
/// executable's own directory in front, unless it is already there (or
/// the executable has no directory). A server is found in places that
/// are not on the PATH of an app started from the Finder (~/.ghcup/bin,
/// a version manager's shims, /opt/homebrew/bin), and it then looks for
/// its own tools by name: haskell-language-server-wrapper for `ghc` and
/// `cabal` beside it, typescript-language-server for `node`. Without
/// this the wrapper starts, cannot find GHC, and answers every request
/// "method not found".
std::string pathWithExecutableDir(const std::string& executable, const std::string& path);

class Process {
public:
    using OutputCallback = std::function<void(const std::string&)>;

    Process(std::string executable,
            std::vector<std::string> arguments,
            std::string workingDirectory);
    ~Process();

    // Non-copyable, non-movable (due to thread management)
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    Process(Process&&) = delete;
    Process& operator=(Process&&) = delete;

    // Lifecycle
    bool start();
    void stop();
    bool isRunning() const;

    // I/O
    void setOutputCallback(OutputCallback callback);

    /// Called once, on the read thread, when the process ends by itself
    /// (not through stop()). Set before start().
    void setExitCallback(std::function<void()> callback);
    bool write(const std::string& data);

    // Process info
    int pid() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    std::string executable_;
    std::vector<std::string> arguments_;
    std::string workingDirectory_;
};

} // namespace lsp
} // namespace gitreview

#endif // PROCESS_HPP
