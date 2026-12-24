// scrutiny-agent
//
// The remote backend process. The Mac app (RemoteBackend) spawns this
// over a user-supplied transport (ssh/tsh/kubectl exec/...) and speaks
// JSON-RPC 2.0 over stdio to it. The agent links GitReviewCore and
// answers Backend operations against the working tree it runs next to.
//
// Phase 2.5 — the concurrency model from docs/protocol.md:
//
//   stdin --> [reader thread] --> [priority work queue: interactive /
//             normal / bulk lanes, per-lane slot caps] --> [bounded
//             worker pool] --> [single priority-aware writer thread] -->
//             stdout
//
// Hard rules implemented here (plan "Two rules that are easy to get
// wrong"):
//   1. Single writer. Every outbound frame goes through ONE writer
//      thread. Worker threads never touch stdout, so frame bytes can
//      never interleave/corrupt.
//   2. Cancellation is wire-level. A `$/cancelRequest` notification
//      marks the request id cancelled; queued work is dropped before it
//      starts and long-running work polls the flag at safe points.
//
// Also: frame-cap negotiation in `meta.hello`, and chunked streaming
// (`rpc.chunk` + a small `streamed` envelope) for any response whose
// serialized body would exceed the negotiated cap.
//
// libgit2/git-manipulation thread-safety: audited (decisions doc 2.5
// hardening). git-manipulation's error state is `thread_local` and its
// libgit2 one-time init is a C++ function-local `static LibGit2Init`
// ("magic static") -- thread-safe-once *if first triggered
// single-threaded*. So at startup, before the pool, we call
// `gm_global_init()` (constructs that static on the main thread) and
// `gm_libgit2_threadsafe()`. When libgit2 has GIT_FEATURE_THREADS, git
// runs fully parallel: each request opens/uses/frees its OWN
// GMRepository on one worker thread, never shared -- exactly the plan's
// "distinct repos are independent". The global git mutex is kept only
// as a defensive fallback for a non-threadsafe libgit2 build.
//
// No Swift. Builds with the same CMake/Conan toolchain as the rest of
// GitReviewCore so it cross-compiles to Linux for the open-source agent.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <ctime>
#include <deque>
#include <fstream>
#include <sstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/inotify.h>
#include <sys/vfs.h>
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h>  // _NSGetExecutablePath (self-exec path for askpass)
#endif

#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <zlib.h>

#include "GitManipBridge.h"
#include "GitReviewCore.h"

using nlohmann::json;

namespace {

// Serialize a value for the wire. `git.showFile` can return whole-file
// bytes that are not valid UTF-8 (binary blobs); a strict dump() would
// throw mid-response. Replace invalid sequences with U+FFFD so emitting
// a response can never fail -- strictly safer than throwing, and for
// text (the StaleThreadAnalyzer use case) byte-identical.
std::string dumpSafe(const json& j) {
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

// ---- Diagnostics logger (Phase 2.10) ---------------------------------
//
// Config-gated on-disk structured log. Default policy "paths OK,
// contents redacted": method/id/lane/timing/sizes/errors + file/repo
// paths + LSP query strings + resolved LSP server path are logged from
// info/debug; full request/response payloads (incl. fileContent) only
// at trace. Size-capped with a single rotation so a remote home dir
// can't fill. NEVER writes stdout (that is the RPC channel) -- its own
// file fd only. Lines carry id+lane for end-to-end correlation.

enum class LogLevel { Off = 0, Error = 1, Warn = 2, Info = 3, Debug = 4,
                      Trace = 5 };
std::atomic<int> g_logLevel{0};
std::string g_logPath;                          // empty => disabled
std::mutex g_logMu;
constexpr std::size_t kLogRotateBytes = 8 * 1024 * 1024;
std::chrono::steady_clock::time_point g_startTime;

LogLevel parseLogLevel(const std::string& s) {
    if (s == "error") return LogLevel::Error;
    if (s == "warn")  return LogLevel::Warn;
    if (s == "info")  return LogLevel::Info;
    if (s == "debug") return LogLevel::Debug;
    if (s == "trace") return LogLevel::Trace;
    return LogLevel::Off;
}
const char* logLevelName(int l) {
    switch (l) {
        case 1: return "ERROR"; case 2: return "WARN"; case 3: return "INFO";
        case 4: return "DEBUG"; case 5: return "TRACE"; default: return "OFF";
    }
}
inline bool logOn(LogLevel l) {
    return !g_logPath.empty() &&
           static_cast<int>(l) <= g_logLevel.load(std::memory_order_relaxed);
}

void logWrite(LogLevel lvl, const std::string& msg) {
    if (!logOn(lvl)) return;
    char ts[32];
    std::time_t t = std::time(nullptr);
    std::tm tmv{};
    ::gmtime_r(&t, &tmv);
    std::strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tmv);
    std::string line = std::string(ts) + " " +
                       logLevelName(static_cast<int>(lvl)) + " " + msg + "\n";
    std::lock_guard<std::mutex> g(g_logMu);
    std::ofstream f(g_logPath, std::ios::app | std::ios::binary);
    if (!f) return;
    f.write(line.data(), static_cast<std::streamsize>(line.size()));
    if (f.good() &&
        static_cast<std::size_t>(f.tellp()) >= kLogRotateBytes) {
        f.close();
        std::string bak = g_logPath + ".1";   // single rotated backup
        std::rename(g_logPath.c_str(), bak.c_str());
    }
}

// Redact content-bearing params unless trace (paths/queries kept).
json redactParams(const json& p) {
    if (!p.is_object()) return p;
    json c = p;

    // Secrets are redacted at EVERY log level, including trace. The
    // agent's security claim is that a brokered credential exists only
    // transiently in the broker pipe; writing it to the log file would
    // both persist it on the remote box and hand it back over the wire
    // to any client calling logs.tail. There is no debugging scenario
    // that justifies either. (`diffcache.put` also carries a `value`,
    // but an object, so the is_string() guard leaves it alone.)
    for (const char* k : {"value", "secret", "password", "token"}) {
        auto it = c.find(k);
        if (it != c.end() && it->is_string()) *it = "<redacted>";
    }

    // File bodies are redacted for size and privacy, but are legitimate
    // debugging material, so trace level keeps them.
    if (g_logLevel.load(std::memory_order_relaxed) >=
        static_cast<int>(LogLevel::Trace))
        return c;
    for (const char* k : {"fileContent", "content"}) {
        auto it = c.find(k);
        if (it != c.end() && it->is_string())
            *it = "<redacted " +
                  std::to_string(it->get<std::string>().size()) + "B>";
    }
    return c;
}

// Protocol version this agent speaks. Negotiated in meta.hello; a
// mismatch tells the Mac to re-bootstrap a matching binary.
constexpr int kProtocolVersion = 1;

// Injected by the build (agent/CMakeLists.txt); release builds carry
// the git tag so meta.hello reports exactly the released version.
#ifndef SCRUTINY_AGENT_VERSION
#define SCRUTINY_AGENT_VERSION "0.0.0-dev"
#endif
constexpr const char* kAgentVersion = SCRUTINY_AGENT_VERSION;

// Stable error codes (mirror docs/protocol.md "Error model").
enum RpcError : int {
    kInternal       = 1000,
    kNotFound       = 1001,
    kInvalidRequest = 1002,
    kGitFailed      = 1003,
    kLspFailed      = 1004,
    kPermissionDenied = 1005,
    kVersionMismatch = 1006,
    kCancelled      = 1007,
};

// ---- Priority lanes --------------------------------------------------
//
// Lane is a property of the *call* (the Mac may set top-level "lane";
// otherwise a per-method default applies). It governs both worker-pool
// scheduling (per-lane slot caps) and writer scheduling (higher lanes
// preempt at frame boundaries).

enum class Lane { Interactive = 0, Normal = 1, Bulk = 2 };
constexpr int kLaneCount = 3;

const char* laneName(Lane l) {
    return l == Lane::Interactive ? "interactive"
         : l == Lane::Normal ? "normal" : "bulk";
}
// Request-scoped log prefix: "[id=<id> lane=<lane>] "
std::string logTag(const json& id, Lane lane) {
    return "[id=" + id.dump() + " lane=" + laneName(lane) + "] ";
}

Lane laneFromString(const std::string& s, Lane fallback) {
    if (s == "interactive") return Lane::Interactive;
    if (s == "normal")      return Lane::Normal;
    if (s == "bulk")        return Lane::Bulk;
    return fallback;
}

// Per-method default lane. Every method the agent serves today is a
// small interactive read; meta.debug defaults to normal so the test
// harness can explicitly tag lanes.
Lane defaultLaneFor(const std::string& method) {
    if (method == "meta.debug") return Lane::Normal;
    if (method == "index.run" || method == "git.clone" ||
        method == "git.fetch" || method == "git.ensureRepository")
        return Lane::Bulk;                           // long-running / network
    if (method == "cred.selftest") return Lane::Normal;
    // git.exec covers both quick reads (magit's refresh) and network
    // work; the client picks with the top-level "lane" field, and
    // Normal is the right default -- interactive stays reserved for
    // the typed, latency-critical methods.
    if (method == "git.exec") return Lane::Normal;
    if (method == "lsp.tunnelOpen") return Lane::Normal;  // server spawn
    return Lane::Interactive;  // incl. cred.provide (must unblock git fast)
}

// ---- Frame size / cap ------------------------------------------------
//
// Negotiated in meta.hello: the Mac proposes, the agent clamps into
// [64 KB, 256 KB] and confirms. Set once before heavy traffic; read by
// the response path on worker threads, hence atomic.

constexpr size_t kMinFrameCap     = 64 * 1024;
constexpr size_t kMaxFrameCap     = 256 * 1024;
constexpr size_t kDefaultFrameCap = 128 * 1024;
std::atomic<size_t> g_frameCap{kDefaultFrameCap};

// ---- Base64 (for rpc.chunk payloads) ---------------------------------

std::string base64Encode(const std::string& in) {
    static const char* T =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        unsigned n = (static_cast<unsigned char>(in[i]) << 16) |
                     (static_cast<unsigned char>(in[i + 1]) << 8) |
                     (static_cast<unsigned char>(in[i + 2]));
        out.push_back(T[(n >> 18) & 63]);
        out.push_back(T[(n >> 12) & 63]);
        out.push_back(T[(n >> 6) & 63]);
        out.push_back(T[n & 63]);
    }
    if (i < in.size()) {
        unsigned n = static_cast<unsigned char>(in[i]) << 16;
        bool two = (i + 1 < in.size());
        if (two) n |= static_cast<unsigned char>(in[i + 1]) << 8;
        out.push_back(T[(n >> 18) & 63]);
        out.push_back(T[(n >> 12) & 63]);
        out.push_back(two ? T[(n >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

// Base64 decode (for lsp.tunnelSend payloads). Returns nullopt on any
// malformed input -- the caller drops the frame rather than writing
// corrupted bytes into a language server's stdin.
std::optional<std::string> base64Decode(const std::string& in) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::string out;
    out.reserve((in.size() / 4) * 3);
    int buf = 0, bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\n' || c == '\r') continue;
        int v = val(c);
        if (v < 0) return std::nullopt;
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buf >> bits) & 0xFF));
        }
    }
    return out;
}

// ---- Cancellation registry ------------------------------------------
//
// $/cancelRequest marks an id cancelled. Workers consult this before
// starting queued work and (for long ops) at safe points. Keyed by the
// canonical JSON dump of the id so numeric and string ids both work.

class CancelRegistry {
public:
    void cancel(const std::string& key) {
        std::lock_guard<std::mutex> l(m_);
        cancelled_.insert(key);
    }
    bool isCancelled(const std::string& key) {
        std::lock_guard<std::mutex> l(m_);
        return cancelled_.count(key) != 0;
    }
    // Called when a request completes; bounds the set to in-flight ids.
    // A `$/cancelRequest` that arrives after completion leaves a stale
    // key (bounded by the rare cancel-after-done case; acceptable v1).
    void forget(const std::string& key) {
        std::lock_guard<std::mutex> l(m_);
        cancelled_.erase(key);
    }
private:
    std::mutex m_;
    std::unordered_set<std::string> cancelled_;
};

CancelRegistry g_cancel;

// ---- Reading framed input (reader thread only) -----------------------
//
// LSP-style: "Content-Length: <n>\r\n\r\n" then exactly <n> UTF-8 bytes.
// Only the single reader thread calls these.

bool readExact(std::string& out, size_t n) {
    out.resize(n);
    size_t got = 0;
    while (got < n) {
        ssize_t r = ::read(STDIN_FILENO, out.data() + got, n - got);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

bool readHeaderLine(std::string& line) {
    line.clear();
    char c = 0;
    while (true) {
        ssize_t r = ::read(STDIN_FILENO, &c, 1);
        if (r <= 0) return false;
        if (c == '\n') {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return true;
        }
        line.push_back(c);
    }
}

// Outcome of one framing attempt. Malformed headers must be
// distinguishable from EOF: the transport is a shell pipe, so a late
// login banner, a stray `motd` line, or a client with a differently
// cased header would otherwise look exactly like "the transport
// closed" and silently kill the agent mid-session.
enum class FrameStatus { Ok, Eof, Malformed };

struct FrameRead {
    FrameStatus status = FrameStatus::Eof;
    std::string body;
    std::string reason;   // set when status == Malformed
};

// Case-insensitive prefix test, so `content-length:` and
// `Content-length:` are accepted alongside the canonical spelling.
// LSP clients in the wild differ here (this repo's own Emacs client
// matches case-insensitively), and being strict costs a session.
bool headerIs(const std::string& line, const char* name) {
    const size_t n = std::strlen(name);
    if (line.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(line[i])) !=
            std::tolower(static_cast<unsigned char>(name[i]))) return false;
    }
    return true;
}

FrameRead readFrame() {
    size_t contentLength = 0;
    bool haveLength = false;
    bool sawAnyHeader = false;
    while (true) {
        std::string line;
        if (!readHeaderLine(line)) return {FrameStatus::Eof, {}, {}};
        if (line.empty()) break;  // blank line terminates headers
        sawAnyHeader = true;
        constexpr const char* kCL = "Content-Length:";
        if (headerIs(line, kCL)) {
            contentLength = std::strtoul(line.c_str() + std::strlen(kCL),
                                         nullptr, 10);
            haveLength = true;
        }
    }
    if (!haveLength) {
        // A header block with no Content-Length. Report it and let the
        // caller resynchronize; the next well-formed frame is served
        // normally. A bare "\r\n\r\n" (sawAnyHeader == false) is just
        // padding between frames and is skipped without complaint.
        if (!sawAnyHeader) return {FrameStatus::Malformed, {}, {}};
        return {FrameStatus::Malformed, {},
                "frame header block carried no Content-Length"};
    }
    std::string body;
    if (!readExact(body, contentLength)) return {FrameStatus::Eof, {}, {}};
    return {FrameStatus::Ok, std::move(body), {}};
}

// ---- Writer thread (the single writer) -------------------------------
//
// The ONLY code that writes stdout. Workers hand it fully-serialized
// frames tagged with a lane; at every frame boundary it transmits the
// highest-priority frame that is ready, so an interactive response is
// never stuck behind a multi-chunk bulk body.

class Writer {
public:
    void start() {
        thread_ = std::thread([this] { loop(); });
    }
    // Flush remaining frames and join. Called once, after the reader
    // loop ends and all workers have joined (no more producers).
    void stop() {
        {
            std::lock_guard<std::mutex> l(m_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    // Enqueue one ready-to-transmit frame body in `lane`.
    void enqueue(Lane lane, std::string payload) {
        {
            std::lock_guard<std::mutex> l(m_);
            bytes_.fetch_add(payload.size(), std::memory_order_relaxed);
            q_[static_cast<int>(lane)].push_back(std::move(payload));
        }
        cv_.notify_one();
    }

    // Bytes currently queued (all lanes). The LSP tunnel readers use
    // this as a back-pressure signal: they stop pulling from a chatty
    // language server while the transport is behind, which propagates
    // to the server's stdout pipe -- bounded memory end to end.
    size_t queuedBytes() const {
        return bytes_.load(std::memory_order_relaxed);
    }

private:
    bool anyReadyLocked() const {
        for (int i = 0; i < kLaneCount; ++i)
            if (!q_[i].empty()) return true;
        return false;
    }

    void loop() {
        while (true) {
            std::string frame;
            {
                std::unique_lock<std::mutex> l(m_);
                cv_.wait(l, [this] { return stop_ || anyReadyLocked(); });
                if (!anyReadyLocked()) {
                    // stop_ and fully drained -> exit.
                    return;
                }
                for (int i = 0; i < kLaneCount; ++i) {
                    if (!q_[i].empty()) {
                        frame = std::move(q_[i].front());
                        q_[i].pop_front();
                        break;
                    }
                }
                bytes_.fetch_sub(frame.size(), std::memory_order_relaxed);
            }
            std::string header =
                "Content-Length: " + std::to_string(frame.size()) + "\r\n\r\n";
            if (::fwrite(header.data(), 1, header.size(), stdout) != header.size() ||
                ::fwrite(frame.data(), 1, frame.size(), stdout) != frame.size()) {
                // Transport gone (SIGPIPE is ignored): nothing more we
                // can deliver. Stop the writer; the process will exit.
                return;
            }
            ::fflush(stdout);
        }
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::array<std::deque<std::string>, kLaneCount> q_;
    std::atomic<size_t> bytes_{0};
    bool stop_ = false;
    std::thread thread_;
};

Writer g_writer;

// ---- Compression -------------------------------------------------------
//
// Negotiated in meta.hello (`encodings: ["deflate"]`), off otherwise.
//
// Nearly everything this agent sends is text that compresses five to
// ten times over -- JSON, source files, diffs, a language server's
// completion lists -- and it sends it base64-wrapped where the frame
// cap or the tunnel requires, which inflates it by a third first. On a
// link whose throughput is the constraint, bytes are latency.
//
// It applies to what the agent SENDS: large responses (carried as
// rpc.chunk with `encoding: "deflate"` on the final envelope) and
// lsp.tunnelRecv data (`z: true` per notification). Each compressed
// unit is a complete zlib stream, so a client needs nothing stateful to
// decode it.
std::atomic<bool> g_deflate{false};
// Set around the one reply that must go out plain whatever was just
// negotiated: the hello that does the negotiating.
thread_local bool t_plainReply = false;
constexpr size_t kDeflateMinResponse = 1024;
constexpr size_t kDeflateMinTunnel = 512;

// zlib-compress `in`, or nullopt if that would not make it smaller.
std::optional<std::string> deflateBytes(const char* in, size_t n) {
    uLongf bound = ::compressBound(static_cast<uLong>(n));
    std::string out(bound, '\0');
    // Level 4: most of the ratio of the default at well under half the
    // CPU -- this runs on a host the user is waiting on.
    if (::compress2(reinterpret_cast<Bytef*>(out.data()), &bound,
                    reinterpret_cast<const Bytef*>(in),
                    static_cast<uLong>(n), 4) != Z_OK)
        return std::nullopt;
    if (bound + bound / 8 >= n) return std::nullopt;   // not worth it
    out.resize(bound);
    return out;
}

// ---- Response path (chunking) ----------------------------------------
//
// Worker threads build a complete JSON-RPC envelope string and hand it
// here. Within the cap -> one plain frame. Over the cap -> a sequence
// of base64 `rpc.chunk` notifications keyed by id, then a small
// `{ "result": { "streamed": true, "bytes": N } }` envelope. Each chunk
// is enqueued as its own frame so higher-priority frames interleave.

void respondEnvelope(const json& id, Lane lane, const std::string& envelope) {
    const size_t cap = g_frameCap.load();
    std::optional<std::string> packed;
    if (g_deflate.load() && !t_plainReply &&
        envelope.size() >= kDeflateMinResponse)
        packed = deflateBytes(envelope.data(), envelope.size());
    if (!packed && envelope.size() <= cap) {
        if (logOn(LogLevel::Debug))
            logWrite(LogLevel::Debug, logTag(id, lane) + "resp bytes=" +
                     std::to_string(envelope.size()) + " chunked=false");
        g_writer.enqueue(lane, envelope);
        return;
    }
    // Chunked -- because it is over the cap, or because it is being
    // sent compressed, which the plain-JSON frame cannot carry.
    const std::string b64 = base64Encode(packed ? *packed : envelope);
    // Keep each chunk frame comfortably under the cap (the rpc.chunk
    // JSON wrapper is tiny; 4 KB headroom is ample).
    const size_t headroom = 4096;
    const size_t maxData = cap > headroom ? cap - headroom : cap / 2;
    size_t off = 0;
    int seq = 0;
    while (off < b64.size()) {
        size_t take = std::min(maxData, b64.size() - off);
        bool last = (off + take >= b64.size());
        json note = {
            {"jsonrpc", "2.0"},
            {"method", "rpc.chunk"},
            {"params", {{"id", id},
                        {"seq", seq},
                        {"last", last},
                        {"data", b64.substr(off, take)}}},
        };
        g_writer.enqueue(lane, dumpSafe(note));
        off += take;
        ++seq;
    }
    json fin = {{"jsonrpc", "2.0"},
                {"id", id},
                {"result", {{"streamed", true},
                            {"bytes", envelope.size()}}}};
    if (packed) fin["result"]["encoding"] = "deflate";
    g_writer.enqueue(lane, dumpSafe(fin));
    if (logOn(LogLevel::Debug))
        logWrite(LogLevel::Debug, logTag(id, lane) + "resp bytes=" +
                 std::to_string(envelope.size()) + " chunked=true chunks=" +
                 std::to_string(seq));
}

// Handle context: carries the id/lane and routes results/errors through
// the chunking response path. Replaces the old free sendResult/sendError.
struct Responder {
    json id;
    std::string idKey;
    Lane lane;

    void result(const json& r) const {
        respondEnvelope(id, lane,
                        dumpSafe(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", r}}));
    }
    void error(int code, const std::string& message) const {
        if (logOn(LogLevel::Warn))
            logWrite(LogLevel::Warn, logTag(id, lane) + "error code=" +
                     std::to_string(code) + " msg=" + message);
        respondEnvelope(
            id, lane,
            dumpSafe(json{{"jsonrpc", "2.0"},
                          {"id", id},
                          {"error", {{"code", code}, {"message", message}}}}));
    }
};

// Whether the fs write surface is served. The agent is read-only
// unless the operator passes --allow-write; writes stay inside the
// same --allow-root sandbox either way. Written once in main() before
// any worker starts, read-only thereafter.
bool g_allowWrite = false;

// `scrutiny-managed = true` in the config file: the Scrutiny client
// wrote it and rewrites it from its settings on every connection. Absent
// or false (the default) the file belongs to the host and that client
// only reads it. The agent does nothing with it but report it in the
// hello facts; the key exists so a config file can say who owns it in
// the format the agent reads, rather than in a comment.
bool g_scrutinyManaged = false;

// The git subcommands `git.exec` will run, from --git-exec /
// --git-exec-preset. Empty (the default) means git.exec is disabled and
// is not advertised in meta.hello. Written once in main() before any
// worker starts, read-only thereafter -- no locking.
std::vector<std::string> g_gitExecAllowed;

// A null-id error (parse failure) goes straight to the writer at normal
// priority; there is no Responder/lane context for it.
void sendNullIdError(int code, const std::string& message) {
    g_writer.enqueue(
        Lane::Normal,
        dumpSafe(json{{"jsonrpc", "2.0"},
                      {"id", nullptr},
                      {"error", {{"code", code}, {"message", message}}}}));
}

// ---- git serialization ----------------------------------------------
//
// Set once at startup from gm_libgit2_threadsafe() (see file header).
// false (default / threadsafe libgit2): no locking -- each request uses
// its own GMRepository on its own worker thread. true (non-threadsafe
// libgit2 fallback): every gm_* sequence runs under g_gitMutex.
std::atomic<bool> g_serializeGit{false};
std::mutex g_gitMutex;

// Conditionally locks g_gitMutex (only when serialization is required).
struct GitGuard {
    std::unique_lock<std::mutex> lk;
    GitGuard() {
        if (g_serializeGit.load(std::memory_order_relaxed)) {
            lk = std::unique_lock<std::mutex>(g_gitMutex);
        }
    }
};

// ---- Methods ---------------------------------------------------------

// meta.hello { clientVersion, supportedProtocolVersions:[..], frameCap? }
//   -> { agentVersion, protocolVersion, frameCap, capabilities:[..] }
// or VERSION_MISMATCH if the client cannot speak kProtocolVersion.
void addHelloFacts(json& hello);   // defined with meta.capabilities

void handleHello(const Responder& rsp, const json& params) {
    bool ok = false;
    if (auto it = params.find("supportedProtocolVersions");
        it != params.end() && it->is_array()) {
        for (const auto& v : *it) {
            if (v.is_number_integer() && v.get<int>() == kProtocolVersion) ok = true;
        }
    }
    if (!ok) {
        rsp.error(kVersionMismatch,
                  "agent speaks protocol " + std::to_string(kProtocolVersion));
        return;
    }
    bool deflate = false;
    if (auto it = params.find("encodings");
        it != params.end() && it->is_array()) {
        for (const auto& e : *it)
            if (e.is_string() && e.get<std::string>() == "deflate")
                deflate = true;
    }
    // Frame-cap negotiation: clamp the Mac's proposal into range, else
    // keep the default. Single number for the connection lifetime.
    size_t cap = kDefaultFrameCap;
    if (auto it = params.find("frameCap");
        it != params.end() && it->is_number_integer()) {
        long long proposed = it->get<long long>();
        if (proposed < static_cast<long long>(kMinFrameCap)) proposed = kMinFrameCap;
        if (proposed > static_cast<long long>(kMaxFrameCap)) proposed = kMaxFrameCap;
        cap = static_cast<size_t>(proposed);
    }
    g_frameCap.store(cap);
    json capabilities = json::array({"git.headSha",
                                                  "git.repoMetadata",
                                                  "git.remotes",
                                                  "git.branches",
                                                  "git.commits",
                                                  "git.aheadBehind",
                                                  "git.diffForCommit",
                                                  "git.workingTreeDiff",
                                                  "git.stagedDiff",
                                                  "git.checkoutBranch",
                                                  "git.showFile",
                                                  "git.diff",
                                                  "git.isAncestor",
                                                  "fs.readFile",
                                                  "fs.listDirectory",
                                                  "fs.stat",
                                                  "fs.statBatch",
                                                  "lsp.gotoDefinition",
                                                  "lsp.findReferences",
                                                  "lsp.hover",
                                                  "lsp.documentSymbols",
                                                  "lsp.workspaceSymbols",
                                                  "lsp.foldingRange",
                                                  "lsp.workspaceInfo",
                                                  "lsp.tunnelOpen",
                                                  "lsp.tunnelSend",
                                                  "lsp.tunnelClose",
                                                  "meta.debug",
                                                  "meta.stat",
                                                  "meta.capabilities",
                                                  "fs.selftest",
                                                  "logs.tail",
                                                  "index.create",
                                                  "index.run",
                                                  "index.cancel",
                                                  "index.destroy",
                                                  "watch.head",
                                                  "watch.tree",
                                                  "watch.stop",
                                                  "git.clone",
                                                  "git.fetch",
                                                  "git.ensureRepository",
                                                  "cred.provide",
                                                  "diffcache.get",
                                                  "diffcache.put",
                                                  "diffcache.prune"});
    // git.exec is served only when the operator allowlisted something,
    // and `capabilities` is contractually the exhaustive list of what
    // this agent actually serves -- so it is advertised only then. A
    // client (the magit integration) uses its presence to decide
    // whether it can route git through the agent at all.
    if (!g_gitExecAllowed.empty()) {
        capabilities.push_back("git.exec");
        capabilities.push_back("git.spawn");
        capabilities.push_back("git.signal");
    }
    // The fs write surface, likewise advertised only when enabled: a
    // client checks for it to decide whether it can serve save-buffer
    // itself or must fall back to its own slower path.
    if (g_allowWrite) {
        for (const char* m : {"fs.writeFile", "fs.mkdir", "fs.delete",
                              "fs.rename", "fs.copy", "fs.chmod"})
            capabilities.push_back(m);
    }
    json hello{{"agentVersion", kAgentVersion},
               {"protocolVersion", kProtocolVersion},
               {"frameCap", cap},
               {"capabilities", capabilities}};
    // Everything a client needs to know about this process before its
    // first real request, in the reply it has to wait for anyway. On a
    // slow link a second round trip at connect (meta.capabilities) is
    // a second of the user's time, and these facts cannot change for
    // the life of the process.
    addHelloFacts(hello);
    if (deflate) hello["encoding"] = "deflate";
    // The hello itself goes out plain; everything after it may not.
    // Switched on BEFORE the reply is sent: a client that pipelines its
    // first request behind the hello must get the same answer every
    // time, not one that depends on which thread ran first.
    g_deflate.store(deflate);
    t_plainReply = true;
    rsp.result(hello);
    t_plainReply = false;
}

// git.headSha { path } -> { headSha }
void handleHeadSha(const Responder& rsp, const json& params) {
    auto it = params.find("path");
    if (it == params.end() || !it->is_string()) {
        rsp.error(kInvalidRequest, "git.headSha requires string param 'path'");
        return;
    }
    const std::string path = it->get<std::string>();
    GitGuard gl;
    GMRepository* repo = gm_repository_open(path.c_str());
    if (repo == nullptr) {
        const char* err = gm_get_last_error();
        rsp.error(kNotFound,
                  std::string("could not open repository at '") + path + "': " +
                      (err ? err : "unknown error"));
        return;
    }
    const char* oid = gm_repository_head_oid(repo);
    if (oid == nullptr) {
        gm_repository_free(repo);
        rsp.error(kGitFailed, "could not resolve HEAD at '" + path + "'");
        return;
    }
    std::string headSha = oid;
    gm_repository_free(repo);
    rsp.result(json{{"headSha", headSha}});
}

// Nullable C string -> JSON string or null.
json strOrNull(const char* s) {
    return s == nullptr ? json(nullptr) : json(std::string(s));
}

// git.repoMetadata { path }
//   -> { path, isBare, headSha, currentBranch, hasUncommittedChanges }
void handleRepoMetadata(const Responder& rsp, const json& params) {
    auto it = params.find("path");
    if (it == params.end() || !it->is_string()) {
        rsp.error(kInvalidRequest, "git.repoMetadata requires string param 'path'");
        return;
    }
    const std::string path = it->get<std::string>();
    GitGuard gl;
    GMRepository* repo = gm_repository_open(path.c_str());
    if (repo == nullptr) {
        const char* err = gm_get_last_error();
        rsp.error(kNotFound,
                  std::string("could not open repository at '") + path + "': " +
                      (err ? err : "unknown error"));
        return;
    }
    // `path` is the work tree -- what the user (and every other git.*
    // method's `path` param) means by "the repository". libgit2's
    // repository path is the gitdir ("<repo>/.git/"), which is the
    // right answer only for a bare repo; reporting it for a normal
    // clone hands the client a path it did not ask about and that
    // reads as wrong in any UI that displays it. `gitDir` carries the
    // gitdir for callers that genuinely want it.
    const char* workdir = gm_repository_workdir(repo);
    const char* gitdir = gm_repository_path(repo);
    json result{
        {"path", strOrNull(workdir != nullptr ? workdir : gitdir)},
        {"gitDir", strOrNull(gitdir)},
        {"isBare", gm_repository_is_bare(repo)},
        {"headSha", strOrNull(gm_repository_head_oid(repo))},
        {"currentBranch", strOrNull(gm_repository_current_branch(repo))},
        {"hasUncommittedChanges", gm_repository_has_uncommitted_changes(repo)},
    };
    gm_repository_free(repo);
    rsp.result(result);
}

// Open a repo for a `{ path }` request, or send the standard NOT_FOUND
// error and return nullptr. Caller holds a GitGuard and frees the repo.
GMRepository* openForRequest(const Responder& rsp, const json& params,
                             const char* method) {
    auto it = params.find("path");
    if (it == params.end() || !it->is_string()) {
        rsp.error(kInvalidRequest,
                  std::string(method) + " requires string param 'path'");
        return nullptr;
    }
    const std::string path = it->get<std::string>();
    GMRepository* repo = gm_repository_open(path.c_str());
    if (repo == nullptr) {
        const char* err = gm_get_last_error();
        rsp.error(kNotFound,
                  std::string("could not open repository at '") + path + "': " +
                      (err ? err : "unknown error"));
    }
    return repo;
}

// Non-empty C string -> JSON string, else null (mirrors the Swift side,
// which treats an empty upstream/remoteName as nil).
json nonEmptyOrNull(const char* s) {
    return (s == nullptr || *s == '\0') ? json(nullptr) : json(std::string(s));
}

// git.remotes { path } -> { remotes: [ { name, url, pushUrl } ] }
// Wire-honest with LocalBackend/GitRepository.getRemotes (pushUrl falls
// back to the fetch url when unset; entries missing name/url are skipped).
void handleRemotes(const Responder& rsp, const json& params) {
    GitGuard gl;
    GMRepository* repo = openForRequest(rsp, params, "git.remotes");
    if (repo == nullptr) return;
    size_t count = 0;
    GMRemoteInfo* infos = gm_repository_get_remotes(repo, &count);
    json arr = json::array();
    for (size_t i = 0; infos != nullptr && i < count; ++i) {
        GMRemoteInfo* r = gm_remote_info_at_index(infos, i);
        if (r == nullptr) continue;
        const char* name = gm_remote_info_get_name(r);
        const char* url = gm_remote_info_get_url(r);
        if (name == nullptr || url == nullptr) continue;
        const char* push = gm_remote_info_get_push_url(r);
        arr.push_back({{"name", std::string(name)},
                       {"url", std::string(url)},
                       {"pushUrl", std::string(push != nullptr ? push : url)}});
    }
    if (infos != nullptr) gm_remote_info_free(infos, count);
    gm_repository_free(repo);
    rsp.result(json{{"remotes", arr}});
}

// git.branches { path, local, remote }
//   -> { branches: [ { name, refname, targetOid, isRemote, isHead,
//                       upstream|null, remoteName|null } ] }
void handleBranches(const Responder& rsp, const json& params) {
    bool local = true, remote = false;
    if (auto it = params.find("local"); it != params.end() && it->is_boolean())
        local = it->get<bool>();
    if (auto it = params.find("remote"); it != params.end() && it->is_boolean())
        remote = it->get<bool>();
    GitGuard gl;
    GMRepository* repo = openForRequest(rsp, params, "git.branches");
    if (repo == nullptr) return;
    size_t count = 0;
    GMBranchInfo* infos = gm_repository_get_branches(repo, local, remote, &count);
    json arr = json::array();
    for (size_t i = 0; infos != nullptr && i < count; ++i) {
        GMBranchInfo* b = gm_branch_info_at_index(infos, i);
        if (b == nullptr) continue;
        const char* name = gm_branch_info_get_name(b);
        const char* refname = gm_branch_info_get_refname(b);
        const char* target = gm_branch_info_get_target_oid(b);
        if (name == nullptr || refname == nullptr || target == nullptr) continue;
        arr.push_back({{"name", std::string(name)},
                       {"refname", std::string(refname)},
                       {"targetOid", std::string(target)},
                       {"isRemote", gm_branch_info_is_remote(b)},
                       {"isHead", gm_branch_info_is_head(b)},
                       {"upstream", nonEmptyOrNull(gm_branch_info_get_upstream(b))},
                       {"remoteName", nonEmptyOrNull(gm_branch_info_get_remote_name(b))}});
    }
    if (infos != nullptr) gm_branch_info_free(infos, count);
    gm_repository_free(repo);
    rsp.result(json{{"branches", arr}});
}

// git.commits { path, branch?, limit }
//   -> { commits: [ { oid, shortOid, message, summary, authorName,
//                      authorEmail, authorTime (epoch s), parentOids[] } ] }
void handleCommits(const Responder& rsp, const json& params) {
    std::string branch;
    bool haveBranch = false;
    if (auto it = params.find("branch");
        it != params.end() && it->is_string()) {
        branch = it->get<std::string>();
        haveBranch = true;
    }
    long long limit = 100;
    if (auto it = params.find("limit");
        it != params.end() && it->is_number_integer()) {
        limit = it->get<long long>();
    }
    GitGuard gl;
    GMRepository* repo = openForRequest(rsp, params, "git.commits");
    if (repo == nullptr) return;
    size_t count = 0;
    GMCommitInfo* infos = gm_repository_get_commits(
        repo, haveBranch ? branch.c_str() : nullptr,
        static_cast<size_t>(limit < 0 ? 0 : limit), &count);
    json arr = json::array();
    for (size_t i = 0; infos != nullptr && i < count; ++i) {
        GMCommitInfo* c = gm_commit_info_at_index(infos, i);
        if (c == nullptr) continue;
        const char* oid = gm_commit_info_get_oid(c);
        const char* shortOid = gm_commit_info_get_short_oid(c);
        const char* message = gm_commit_info_get_message(c);
        const char* summary = gm_commit_info_get_summary(c);
        const char* an = gm_commit_info_get_author_name(c);
        const char* ae = gm_commit_info_get_author_email(c);
        if (oid == nullptr || shortOid == nullptr || message == nullptr ||
            summary == nullptr || an == nullptr || ae == nullptr)
            continue;
        json parents = json::array();
        size_t pc = gm_commit_info_get_parent_count(c);
        for (size_t j = 0; j < pc; ++j) {
            const char* p = gm_commit_info_get_parent_oid(c, j);
            if (p != nullptr) parents.push_back(std::string(p));
        }
        arr.push_back({{"oid", std::string(oid)},
                       {"shortOid", std::string(shortOid)},
                       {"message", std::string(message)},
                       {"summary", std::string(summary)},
                       {"authorName", std::string(an)},
                       {"authorEmail", std::string(ae)},
                       {"authorTime", static_cast<int64_t>(
                                          gm_commit_info_get_author_time(c))},
                       {"parentOids", parents}});
    }
    if (infos != nullptr) gm_commit_info_free(infos, count);
    gm_repository_free(repo);
    rsp.result(json{{"commits", arr}});
}

// git.aheadBehind { path, branch } -> { ahead, behind }
void handleAheadBehind(const Responder& rsp, const json& params) {
    auto bIt = params.find("branch");
    if (bIt == params.end() || !bIt->is_string()) {
        rsp.error(kInvalidRequest, "git.aheadBehind requires string param 'branch'");
        return;
    }
    const std::string branch = bIt->get<std::string>();
    GitGuard gl;
    GMRepository* repo = openForRequest(rsp, params, "git.aheadBehind");
    if (repo == nullptr) return;
    size_t ahead = 0, behind = 0;
    gm_repository_get_ahead_behind(repo, branch.c_str(), &ahead, &behind);
    gm_repository_free(repo);
    rsp.result(json{{"ahead", static_cast<int64_t>(ahead)},
                    {"behind", static_cast<int64_t>(behind)}});
}

// git.diffForCommit { path, sha }
//   -> { diffs: [ { status (int), oldPath, newPath, patch,
//                    hunks: [ { oldStart, oldLines, newStart, newLines,
//                               header, lines: [ { origin (1-char str),
//                               content, oldLineNo, newLineNo } ] } ] } ] }
// Wire-honest with GitRepository.getDiffForCommit: the raw libgit2
// status int and the raw origin char are sent verbatim; the Mac applies
// the exact same status switch / Origin(rawValue:) mapping (skipping
// unknown origins). An invalid/empty sha yields an empty list (not an
// error envelope) -- LocalBackend returns [] there too, so parity holds.
//
// Shared serializer for a GMFileDiff* array. git.diffForCommit /
// git.workingTreeDiff / git.stagedDiff all return the same wire shape;
// kept in one place so the agent/Mac decoder pair stays single-sourced.
static json serializeFileDiffs(GMFileDiff* diffs, size_t count) {
    json arr = json::array();
    for (size_t i = 0; diffs != nullptr && i < count; ++i) {
        GMFileDiff* d = gm_file_diff_at_index(diffs, i);
        if (d == nullptr) continue;
        const char* oldPath = gm_file_diff_get_old_path(d);
        const char* newPath = gm_file_diff_get_new_path(d);
        const char* patch = gm_file_diff_get_patch(d);
        if (oldPath == nullptr || newPath == nullptr || patch == nullptr) continue;
        json hunks = json::array();
        size_t hc = gm_file_diff_get_hunk_count(d);
        for (size_t j = 0; j < hc; ++j) {
            GMDiffHunk* h = gm_file_diff_get_hunk(d, j);
            if (h == nullptr) continue;
            const char* hdr = gm_diff_hunk_get_header(h);
            json lines = json::array();
            size_t lc = gm_diff_hunk_get_line_count(h);
            for (size_t k = 0; k < lc; ++k) {
                GMDiffLine* ln = gm_diff_hunk_get_line(h, k);
                if (ln == nullptr) continue;
                const char* content = gm_diff_line_get_content(ln);
                lines.push_back(
                    {{"origin", std::string(1, gm_diff_line_get_origin(ln))},
                     {"content", std::string(content != nullptr ? content : "")},
                     {"oldLineNo", gm_diff_line_get_old_lineno(ln)},
                     {"newLineNo", gm_diff_line_get_new_lineno(ln)}});
            }
            hunks.push_back({{"oldStart", gm_diff_hunk_get_old_start(h)},
                             {"oldLines", gm_diff_hunk_get_old_lines(h)},
                             {"newStart", gm_diff_hunk_get_new_start(h)},
                             {"newLines", gm_diff_hunk_get_new_lines(h)},
                             {"header", std::string(hdr != nullptr ? hdr : "")},
                             {"lines", lines}});
        }
        arr.push_back({{"status", gm_file_diff_get_status(d)},
                       {"oldPath", std::string(oldPath)},
                       {"newPath", std::string(newPath)},
                       {"patch", std::string(patch)},
                       {"hunks", hunks}});
    }
    return arr;
}

// git.checkoutBranch { path, branch } -> empty result on success;
// JSON-RPC error envelope (kInternal + libgit2 reason) on failure.
// The same SAFE strategy as on Mac — the branch's tree is checked out
// against the current HEAD as baseline, then HEAD moves; if the
// working tree has edits that conflict with the target branch,
// libgit2 refuses and nothing moves. The error string is bubbled
// verbatim so the user sees what's blocking the switch.
void handleCheckoutBranch(const Responder& rsp, const json& params) {
    auto bIt = params.find("branch");
    if (bIt == params.end() || !bIt->is_string()) {
        rsp.error(kInvalidRequest, "git.checkoutBranch requires string param 'branch'");
        return;
    }
    const std::string branch = bIt->get<std::string>();
    GitGuard gl;
    GMRepository* repo = openForRequest(rsp, params, "git.checkoutBranch");
    if (repo == nullptr) return;
    if (!gm_repository_checkout_branch(repo, branch.c_str())) {
        const char* err = gm_get_last_error();
        const std::string msg = err != nullptr && err[0] != '\0'
            ? std::string(err) : std::string("checkout failed");
        gm_repository_free(repo);
        rsp.error(kInternal, msg);
        return;
    }
    gm_repository_free(repo);
    rsp.result(json::object());
}

void handleDiffForCommit(const Responder& rsp, const json& params) {
    auto sIt = params.find("sha");
    if (sIt == params.end() || !sIt->is_string()) {
        rsp.error(kInvalidRequest, "git.diffForCommit requires string param 'sha'");
        return;
    }
    const std::string sha = sIt->get<std::string>();
    GitGuard gl;
    GMRepository* repo = openForRequest(rsp, params, "git.diffForCommit");
    if (repo == nullptr) return;
    size_t count = 0;
    GMFileDiff* diffs = gm_commit_get_diff(repo, sha.c_str(), &count);
    json arr = serializeFileDiffs(diffs, count);
    if (diffs != nullptr) gm_file_diff_free(diffs, count);
    gm_repository_free(repo);
    rsp.result(json{{"diffs", arr}});
}

// git.workingTreeDiff { path }
//   -> same wire shape as git.diffForCommit
// Working-tree diff (index → workdir, including untracked files,
// recursed) — pairs with the boolean in git.repoMetadata. The wire
// format is byte-identical with git.diffForCommit so the Mac decoder
// is shared.
void handleWorkingTreeDiff(const Responder& rsp, const json& params) {
    GitGuard gl;
    GMRepository* repo = openForRequest(rsp, params, "git.workingTreeDiff");
    if (repo == nullptr) return;
    size_t count = 0;
    GMFileDiff* diffs = gm_repository_get_workdir_diff(repo, &count);
    json arr = serializeFileDiffs(diffs, count);
    if (diffs != nullptr) gm_file_diff_free(diffs, count);
    gm_repository_free(repo);
    rsp.result(json{{"diffs", arr}});
}

// git.stagedDiff { path }
//   -> same wire shape as git.diffForCommit
// HEAD-tree → index diff (staged changes). Falls back to empty-tree
// → index for a repo with no HEAD yet. Pairs with git.workingTreeDiff
// to cover every "not yet committed" change with staged-vs-unstaged
// distinguished.
void handleStagedDiff(const Responder& rsp, const json& params) {
    GitGuard gl;
    GMRepository* repo = openForRequest(rsp, params, "git.stagedDiff");
    if (repo == nullptr) return;
    size_t count = 0;
    GMFileDiff* diffs = gm_repository_get_staged_diff(repo, &count);
    json arr = serializeFileDiffs(diffs, count);
    if (diffs != nullptr) gm_file_diff_free(diffs, count);
    gm_repository_free(repo);
    rsp.result(json{{"diffs", arr}});
}

// ---- Raw git utilities (subprocess) ----------------------------------
//
// gitShowFile / gitDiff / gitIsAncestor are the StaleThreadAnalyzer
// primitives. LocalBackend runs `/usr/bin/git` via Process and keys off
// the exit code; the agent mirrors that exactly with a fork/exec runner
// (no shell -> no injection; argv passed verbatim). These are plain
// subprocesses, not libgit2, so no GitGuard is needed (independent
// processes are inherently parallel-safe).

struct GitRun { int exitCode; std::string out; std::string err; };

// Run `git` with optional extra environment ("KEY=VALUE" entries set in
// the child before exec) and separate stdout/stderr capture. `runGit`
// (no env, stderr captured but ignored by its callers) preserves the
// prior behavior for showFile/diff/isAncestor.
// Run `exe` (PATH-resolved) with args/cwd/extra-env, capturing stdout
// and stderr separately. `runGitEnv`/`runGit` are thin "git" wrappers;
// the credential self-test re-execs THIS binary as the askpass child.
//
// `input`, when given, is fed to the child's stdin. When it is not, the
// child's stdin is /dev/null -- never inherited. The agent's own stdin
// is the RPC channel: a child left holding it that decides to read
// (`git apply`, `git hash-object --stdin`, anything that prompts) would
// consume the client's next frames as its input, and the session would
// hang with both ends waiting.
// Both ends close-on-exec from birth. Requests run concurrently, and a
// pipe made here must not be inherited by a child some OTHER thread
// forks in the meantime: a long-lived one (a language server, a git
// waiting on an editor) would hold this command's pipe open, and its
// reader would never see end-of-file. dup2 onto 0/1/2 in the intended
// child clears the flag on those.
int cloexecPipe(int fds[2]) {
#ifdef __linux__
    return ::pipe2(fds, O_CLOEXEC);
#else
    if (::pipe(fds) != 0) return -1;
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return 0;
#endif
}

GitRun runProc(const std::string& exe, const std::vector<std::string>& args,
                const std::string& cwd, const std::vector<std::string>& env,
                const std::string* input = nullptr) {
    int outfd[2], errfd[2], infd[2] = {-1, -1};
    if (cloexecPipe(outfd) != 0) return {-1, "", ""};
    if (cloexecPipe(errfd) != 0) { ::close(outfd[0]); ::close(outfd[1]);
                              return {-1, "", ""}; }
    if (input != nullptr && cloexecPipe(infd) != 0) {
        ::close(outfd[0]); ::close(outfd[1]);
        ::close(errfd[0]); ::close(errfd[1]);
        return {-1, "", ""};
    }
    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(outfd[0]); ::close(outfd[1]);
        ::close(errfd[0]); ::close(errfd[1]);
        if (infd[0] >= 0) { ::close(infd[0]); ::close(infd[1]); }
        return {-1, "", ""};
    }
    if (pid == 0) {
        ::close(outfd[0]); ::close(errfd[0]);
        if (infd[0] >= 0) {
            ::close(infd[1]);
            ::dup2(infd[0], STDIN_FILENO);
            ::close(infd[0]);
        } else {
            const int devnull = ::open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                if (devnull != STDIN_FILENO) ::close(devnull);
            }
        }
        ::dup2(outfd[1], STDOUT_FILENO); ::close(outfd[1]);
        ::dup2(errfd[1], STDERR_FILENO); ::close(errfd[1]);
        if (::chdir(cwd.c_str()) != 0) _exit(127);
        // setenv after fork (child is single-threaded; immediately
        // exec's) -- the standard, portable askpass-env technique.
        // "KEY=VALUE" sets; a bare "KEY" unsets.
        for (const auto& kv : env) {
            auto eq = kv.find('=');
            if (eq == std::string::npos) { ::unsetenv(kv.c_str()); continue; }
            ::setenv(kv.substr(0, eq).c_str(),
                     kv.substr(eq + 1).c_str(), 1);
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char*>(exe.c_str()));
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execvp(exe.c_str(), argv.data());
        _exit(127);
    }
    ::close(outfd[1]); ::close(errfd[1]);
    std::string out, errOut;
    // Feed stdin and drain both outputs in one loop, so that a child
    // which writes before it has finished reading (or the reverse)
    // cannot deadlock against us on a full pipe.
    size_t fed = 0;
    if (infd[0] >= 0) {
        ::close(infd[0]);
        ::fcntl(infd[1], F_SETFL, ::fcntl(infd[1], F_GETFL) | O_NONBLOCK);
        if (input->empty()) { ::close(infd[1]); infd[1] = -1; }
    }
    struct pollfd pf[3] = {{outfd[0], POLLIN, 0}, {errfd[0], POLLIN, 0},
                           {infd[1], POLLOUT, 0}};
    int open = 2;
    char buf[65536];
    while (open > 0) {
        if (::poll(pf, 3, -1) < 0) { if (errno == EINTR) continue; break; }
        if (pf[2].fd >= 0 && (pf[2].revents & (POLLOUT | POLLERR | POLLHUP))) {
            const ssize_t w = ::write(pf[2].fd, input->data() + fed,
                                      input->size() - fed);
            if (w > 0) fed += static_cast<size_t>(w);
            // Done, or the child stopped reading (EPIPE): either way
            // close our end so it sees EOF.
            if (fed >= input->size() ||
                (w < 0 && errno != EAGAIN && errno != EINTR)) {
                ::close(pf[2].fd);
                pf[2].fd = -1;
            }
        }
        for (int i = 0; i < 2; ++i) {
            if (pf[i].fd < 0) continue;
            if (pf[i].revents & (POLLIN | POLLHUP)) {
                ssize_t r = ::read(pf[i].fd, buf, sizeof(buf));
                if (r > 0) (i == 0 ? out : errOut)
                               .append(buf, static_cast<size_t>(r));
                else { ::close(pf[i].fd); pf[i].fd = -1; --open; }
            }
        }
    }
    if (pf[2].fd >= 0) ::close(pf[2].fd);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (logOn(LogLevel::Debug)) {
        std::string a;
        for (const auto& x : args) a += (a.empty() ? "" : " ") + x;
        logWrite(LogLevel::Debug, exe + " [" + a + "] cwd=" + cwd + " exit=" +
                 std::to_string(code) + " outBytes=" +
                 std::to_string(out.size()) + " errBytes=" +
                 std::to_string(errOut.size()));
    }
    return {code, std::move(out), std::move(errOut)};
}

GitRun runGitEnv(const std::vector<std::string>& args, const std::string& cwd,
                 const std::vector<std::string>& env,
                 const std::string* input = nullptr) {
    return runProc("git", args, cwd, env, input);
}

GitRun runGit(const std::vector<std::string>& args, const std::string& cwd) {
    return runProc("git", args, cwd, {});
}

// Defined with the LSP section; forward-declared so the fs handler
// (grouped with the git utilities, earlier) can name GRC errors too.
const char* grcErrName(GRCError e);

// Pull a required string param or send INVALID_REQUEST. Returns false
// (and responds) on failure.
bool reqStr(const Responder& rsp, const json& params,
            const char* key, const char* method, std::string& out) {
    auto it = params.find(key);
    if (it == params.end() || !it->is_string()) {
        rsp.error(kInvalidRequest,
                  std::string(method) + " requires string param '" + key + "'");
        return false;
    }
    out = it->get<std::string>();
    return true;
}

// Pull an optional string param. Returns false (silently) when the key
// is absent or not a string -- the caller decides what that means.
bool reqStrOptional(const json& params, const char* key, std::string& out) {
    auto it = params.find(key);
    if (it == params.end() || !it->is_string()) return false;
    out = it->get<std::string>();
    return true;
}

// Defined with the credential broker further down; git.exec needs it
// for the subcommands that can hit the network.
GitRun runGitBrokered(const std::vector<std::string>& args,
                      const std::string& cwd, const std::string& authOpId);

// ---- git.exec policy -------------------------------------------------
//
// `git.exec` lets a client run a git subcommand the agent has no typed
// method for -- the point being that a real git UI (magit) can drive
// the remote over the one multiplexed connection instead of opening a
// TRAMP session per invocation.
//
// That is a genuinely wider surface than the rest of the protocol, so
// it is OFF unless the operator turns it on, and even then it runs
// only what the operator listed:
//
//   --git-exec <subcommand>     allow one subcommand (repeatable)
//   --git-exec-preset <name>    read-only | magit  (expands to a set)
//
// Two checks, and the second is the one that actually matters:
//
//  1. The subcommand must be on the list.
//  2. No argument may be one of git's "run this command for me"
//     options. Whitelisting subcommands alone is NOT sufficient
//     security: `git -c core.pager=... status`, `-c
//     credential.helper=...`, `-c alias.x=!sh`, `--upload-pack=`,
//     `--exec-path=` and friends all turn any allowed subcommand into
//     arbitrary code execution. Those are refused wherever they appear.
//
// Repo-local config and hooks are a separate matter: they are the
// user's own, already trusted by every other git.* method, and equally
// reachable via `git.fetch`. What must not happen is the *client*
// injecting them.

// Subcommands that only read. Safe to expose on their own.
//
// `branch`, `tag`, `symbolic-ref` and `config` are not in this list
// although a UI cannot draw a status buffer without them: each of them
// both reads and writes, depending on its arguments. Under this preset
// they are served in their reading forms only (isReadOnlyInvocation).
const char* const kGitExecReadOnly[] = {
    "blame", "cat-file", "check-attr", "check-ignore", "check-ref-format",
    "count-objects", "describe", "diff", "diff-files", "diff-index",
    "diff-tree", "for-each-ref", "grep", "log", "ls-files", "ls-remote",
    "ls-tree", "merge-base", "name-rev", "patch-id", "rev-list",
    "rev-parse", "shortlog", "show", "show-ref", "status",
    "var", "verify-commit", "verify-tag", "version", "whatchanged"};

// What magit needs to be magit: the read-only set plus the working
// operations. This is a broad grant -- close to "git" -- and is
// documented as such; an operator who wants less lists subcommands
// individually with --git-exec.
const char* const kGitExecMagit[] = {
    "add", "am", "apply", "bisect", "checkout", "cherry", "cherry-pick",
    "clean", "commit", "fetch", "format-patch", "merge", "mv", "notes",
    "pull", "push", "range-diff", "rebase", "reflog", "remote", "reset",
    "restore", "revert", "rm", "stash", "submodule", "switch",
    "update-index", "worktree",
    "branch", "tag", "symbolic-ref",
    // The plumbing magit builds stashes, work-in-progress refs and
    // resets out of. Each of these was missing, so each was refused
    // here and re-run by the client over its fallback path -- in the
    // middle of sequences whose other half DID run here.
    "read-tree", "write-tree", "commit-tree", "update-ref", "mktree",
    "hash-object", "checkout-index", "merge-tree", "sparse-checkout",
    "request-pull", "bundle", "subtree", "init", "interpret-trailers",
    "rerere", "stripspace",
    // magit reads configuration on every refresh (`config --list -z`,
    // `config --get-all ...`) and writes it from its branch and remote
    // popups. Without this each of those was refused here and re-run
    // by the client over its slow fallback path, several per refresh.
    "config"};

// Set by the read-only preset: subcommands that both read and write
// are then served in their reading forms only (isReadOnlyInvocation).
bool g_gitExecReadForms = false;

// Whether `args[from..]` -- everything after the `config` subcommand --
// can only READ configuration. Deliberately strict: an explicit getter
// action is required, because the bare forms are ambiguous by arity
// (`config k` reads, `config k v` writes), and every option must be
// one that merely scopes or formats the answer. `--file`/`--blob`
// would point git at an arbitrary path and are not accepted.
bool isReadOnlyConfigQuery(const std::vector<std::string>& args, size_t from) {
    static const char* const kActions[] = {
        "--get", "--get-all", "--get-regexp", "--get-urlmatch",
        "--list", "-l", "--get-color", "--get-colorbool"};
    static const char* const kModifiers[] = {
        "--local", "--global", "--system", "--worktree",
        "-z", "--null", "--name-only", "--show-origin", "--show-scope",
        "--includes", "--no-includes", "--include",
        "--bool", "--int", "--bool-or-int", "--path", "--expiry-date",
        "--fixed-value"};
    bool sawAction = false;
    for (size_t j = from; j < args.size(); ++j) {
        const std::string& a = args[j];
        if (a.empty() || a[0] != '-') continue;      // a key or a pattern
        bool known = false;
        for (const char* act : kActions)
            if (a == act) { known = true; sawAction = true; }
        for (const char* mod : kModifiers)
            if (a == mod) known = true;
        if (a.rfind("--type=", 0) == 0 || a.rfind("--default=", 0) == 0)
            known = true;
        if (!known) return false;
    }
    return sawAction;
}

// Whether every option in `args[from..]` is one of `allowed` (exactly,
// or as `--name=value` when listed with a trailing '='), and whether
// any positional argument is present.
bool onlyTheseOptions(const std::vector<std::string>& args, size_t from,
                      std::initializer_list<const char*> allowed,
                      bool& sawPositional) {
    sawPositional = false;
    for (size_t j = from; j < args.size(); ++j) {
        const std::string& a = args[j];
        if (a.empty() || a[0] != '-') { sawPositional = true; continue; }
        bool ok = false;
        for (const char* opt : allowed) {
            const size_t n = std::strlen(opt);
            if (n > 0 && opt[n - 1] == '=' ? a.rfind(opt, 0) == 0 : a == opt)
                ok = true;
        }
        if (!ok) return false;
    }
    return true;
}

bool hasArg(const std::vector<std::string>& args, size_t from,
            std::initializer_list<const char*> any) {
    for (size_t j = from; j < args.size(); ++j)
        for (const char* opt : any)
            if (args[j] == opt) return true;
    return false;
}

// The reading forms of the subcommands that also write. Allowlisted
// option by option: `git branch` lists with no arguments and creates
// with one, `git tag x` creates and `git tag -l x` matches, so "no
// mutating option was given" is not the same as "this only reads".
bool isReadOnlyInvocation(const std::string& subcommand,
                          const std::vector<std::string>& args, size_t from) {
    bool positional = false;
    if (subcommand == "config") return isReadOnlyConfigQuery(args, from);
    if (subcommand == "branch") {
        if (!onlyTheseOptions(
                args, from,
                {"--list", "-l", "-a", "--all", "-r", "--remotes", "-v", "-vv",
                 "--verbose", "--show-current", "--no-color", "--color",
                 "--color=", "--no-column", "--column", "--column=",
                 "--format=", "--sort=", "--abbrev=", "--no-abbrev",
                 "-i", "--ignore-case", "--contains=", "--no-contains=",
                 "--merged=", "--no-merged=", "--points-at="},
                positional))
            return false;
        // A positional is a pattern only when listing was asked for.
        return !positional || hasArg(args, from, {"--list", "-l"});
    }
    if (subcommand == "tag") {
        if (!onlyTheseOptions(
                args, from,
                {"--list", "-l", "-n", "--no-color", "--color", "--color=",
                 "--no-column", "--column", "--column=", "--format=",
                 "--sort=", "-i", "--ignore-case", "--contains=",
                 "--no-contains=", "--merged=", "--no-merged=",
                 "--points-at="},
                positional))
            return false;
        return !positional || hasArg(args, from, {"--list", "-l"});
    }
    if (subcommand == "symbolic-ref") {
        // `symbolic-ref NAME` reads; a second name, -d or -m writes.
        if (!onlyTheseOptions(args, from,
                              {"--short", "-q", "--quiet", "--no-recurse"},
                              positional))
            return false;
        size_t names = 0;
        for (size_t j = from; j < args.size(); ++j)
            if (!args[j].empty() && args[j][0] != '-') ++names;
        return names == 1;
    }
    return false;
}

// git's option parser accepts any unambiguous ABBREVIATION of a long
// option (`--upload-p=...` is `--upload-pack=...`, `--outp x` is
// `--output x`), and takes a value either attached with `=` or as the
// next argument. So an option is refused by every spelling that could
// resolve to it: any argument whose name -- the part before `=` -- is
// a prefix of the denied name. Comparing whole strings, which is what
// this code did at first, stops only the client that spells it out.
bool spellsLongOption(const std::string& arg, const char* denied) {
    if (arg.size() < 3 || arg[0] != '-' || arg[1] != '-') return false;
    const std::string name = arg.substr(0, arg.find('='));
    return std::strncmp(name.c_str(), denied, name.size()) == 0;
}

// A cluster of single-letter options (`-lO`, `-nf`) containing `letter`.
// Over-inclusive on purpose: `-eOops` (a pattern that happens to hold
// the letter) is refused as well, and costs that request the fast path.
bool hasShortOption(const std::string& arg, char letter) {
    return arg.size() >= 2 && arg[0] == '-' && arg[1] != '-' &&
           arg.find(letter, 1) != std::string::npos;
}

// A path that is absolute, or climbs with `..`.
bool leavesTheRepository(const std::string& arg) {
    if (arg.empty() || arg[0] == '-') return false;
    if (arg[0] == '/') return true;
    size_t at = 0;
    while (at <= arg.size()) {
        size_t slash = arg.find('/', at);
        if (slash == std::string::npos) slash = arg.size();
        if (arg.compare(at, slash - at, "..") == 0) return true;
        at = slash + 1;
    }
    return false;
}

// Options that are harmless for most subcommands and a way out of the
// sandbox, or into a shell, for particular ones. Checked in addition
// to isForbiddenGitArg, which is subcommand-blind.
bool isForbiddenFor(const std::string& subcommand, const std::string& arg) {
    auto spells = [&](const char* d) { return spellsLongOption(arg, d); };
    if (subcommand == "diff" || subcommand == "grep") {
        // Compare / search arbitrary files, repository or not: reads
        // anything the agent's user can.
        if (spells("--no-index")) return true;
    }
    if (subcommand == "diff") {
        // ...and `git diff` does the same thing unasked when handed a
        // path outside the work tree.
        if (leavesTheRepository(arg)) return true;
    }
    if (subcommand == "grep") {
        // `-O<cmd>` runs <cmd> on the matching files; `-f <file>`
        // reads patterns from any file, which makes it an oracle for
        // that file's contents.
        if (spells("--open-files-in-pager") || spells("--file") ||
            hasShortOption(arg, 'O') || hasShortOption(arg, 'f'))
            return true;
    }
    if (subcommand == "blame" || subcommand == "annotate") {
        // Blame an arbitrary file's contents as if it were the tracked
        // one; `-S` and `--ignore-revs-file` read a file and quote it
        // back in their error messages.
        if (spells("--contents") || spells("--ignore-revs-file") ||
            hasShortOption(arg, 'S'))
            return true;
    }
    if (subcommand == "ls-files") {
        // Exclude patterns read from any file: an oracle again.
        if (spells("--exclude-from") || hasShortOption(arg, 'X'))
            return true;
    }
    return false;
}

// `-c <key>=<value>` config keys a request may set. Allowlisted by
// key, never deny-listed: the keys that make git run a program
// (core.pager, core.editor, core.sshCommand, credential.helper,
// alias.*, diff.external, *.textconv, http.*, ...) are too many and
// too easy to extend for a deny list to be trustworthy. Everything
// here only affects formatting or local behavior.
//
// The set exists because a real git UI needs it: magit passes
// `-c core.preloadIndex=true -c log.showSignature=false -c color.ui=false
//  -c color.diff=false -c diff.noPrefix=false` on every single
// invocation, so refusing -c outright would mean refusing magit.
// Extend with --git-exec-config <key>.
std::vector<std::string> g_gitExecConfigKeys;

const char* const kGitExecConfigDefaults[] = {
    "advice",                    // whole section: advisory messages only
    "color",                     // whole section: output coloring only
    "core.abbrev", "core.commitgraph", "core.preloadindex",
    "core.quotepath", "core.untrackedcache",
    "diff.algorithm", "diff.context", "diff.mnemonicprefix",
    "diff.noprefix", "diff.renames", "diff.submodule",
    "gc.auto",
    "i18n.logoutputencoding",
    "log.date", "log.showsignature",
    "status.relativepaths", "status.showuntrackedfiles"};

std::string asciiLower(std::string s) {
    for (auto& ch : s)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

// True if `setting` ("key=value") names a permitted config key. A bare
// section in the allowlist ("color") permits every key under it.
bool isAllowedGitConfig(const std::string& setting) {
    const std::string key =
        asciiLower(setting.substr(0, setting.find('=')));
    if (key.empty()) return false;
    const std::string section = key.substr(0, key.find('.'));
    for (const auto& allowed : g_gitExecConfigKeys) {
        if (key == allowed) return true;
        if (allowed.find('.') == std::string::npos && section == allowed)
            return true;
    }
    return false;
}

// Options that hand git a command to execute, write a file of the
// client's choosing, or relocate what "the repository" means. Refused
// anywhere in the argument list, in every spelling (spellsLongOption).
//
// Two options that really exist are prefixes of a denied one and would
// be caught with it: `--text` (treat as text; `--textconv` runs a
// program) and `--path` (`git config --path`). An exact match wins in
// git's parser, so they are let through -- except where the subcommand
// has no such option of its own and the short spelling could only be
// an abbreviation of the denied one.
bool isForbiddenGitArg(const std::string& subcommand,
                       const std::string& arg) {
    static const char* const kExactDeny[] = {"-c", "-C"};
    for (const char* deny : kExactDeny)
        if (arg == deny) return true;
    if (arg.rfind("-c=", 0) == 0) return true;
    // `-O<orderfile>` (diff family) reads any file; `-O<cmd>` (grep)
    // runs one.
    if (arg.rfind("-O", 0) == 0) return true;
    if (arg.rfind("--textconv", 0) == 0) return true;
    const std::string name = arg.substr(0, arg.find('='));
    if (name == "--text" && subcommand != "cat-file") return false;
    if (name == "--path" && subcommand == "config") return false;
    static const char* const kDeny[] = {
        "--config-env", "--exec-path", "--upload-pack", "--receive-pack",
        "--git-dir", "--work-tree", "--namespace", "--ext-diff",
        "--output",              // writes wherever the client points it
        "--gpg-sign",            // invokes an arbitrary signing program
        "--textconv",
        "--pathspec-from-file",  // reads any file
    };
    for (const char* deny : kDeny)
        if (spellsLongOption(arg, deny)) return true;
    return false;
}

// Global options accepted before the subcommand. Everything else in
// that position is refused: the allowlist is what keeps a client from
// reaching the denied options above by a spelling we did not predict.
bool isAllowedGlobalGitArg(const std::string& arg) {
    static const char* const kAllow[] = {
        "--no-pager", "--paginate", "--no-replace-objects",
        "--literal-pathspecs", "--no-optional-locks", "--bare"};
    for (const char* ok : kAllow)
        if (arg == ok) return true;
    return false;
}

// Validate `args`. On success returns true and sets `subcommand`; on
// failure fills `err` with a message naming the offending argument.
bool gitExecPermitted(const std::vector<std::string>& args,
                      std::string& subcommand, std::string& err) {
    if (g_gitExecAllowed.empty()) {
        err = "git.exec is disabled; start the agent with --git-exec "
              "<subcommand> or --git-exec-preset <read-only|magit>";
        return false;
    }

    // Pass 1: the global options, up to the subcommand. `-c` is handled
    // here and ONLY here -- a config setting is meaningful before the
    // subcommand, and confining it to this position keeps the check in
    // one place rather than scattered through arbitrary argument
    // grammars.
    size_t i = 0;
    while (i < args.size() && !args[i].empty() && args[i][0] == '-') {
        if (args[i] == "-c") {
            if (i + 1 >= args.size()) {
                err = "-c requires a <key>=<value> argument";
                return false;
            }
            const std::string& setting = args[i + 1];
            if (!isAllowedGitConfig(setting)) {
                err = "config setting '" + setting + "' is not permitted; "
                      "this agent allows -c only for a fixed set of "
                      "formatting and local-behavior keys (extend with "
                      "--git-exec-config)";
                return false;
            }
            i += 2;
            continue;
        }
        if (!isAllowedGlobalGitArg(args[i])) {
            err = "global option '" + args[i] + "' is not permitted before "
                  "a git.exec subcommand";
            return false;
        }
        ++i;
    }
    if (i >= args.size()) {
        err = "git.exec requires a subcommand";
        return false;
    }

    subcommand = args[i];
    const bool readForm =
        g_gitExecReadForms && isReadOnlyInvocation(subcommand, args, i + 1);
    if (!readForm &&
        std::find(g_gitExecAllowed.begin(), g_gitExecAllowed.end(),
                  subcommand) == g_gitExecAllowed.end()) {
        err = "git subcommand '" + subcommand + "' is not in this agent's "
              "git.exec allowlist";
        return false;
    }

    // Pass 2: everything from the subcommand onward. `-c` is forbidden
    // here (it was already consumed above if legitimate), as are the
    // options that hand git a program to run or move the repository.
    for (size_t j = i; j < args.size(); ++j) {
        // `rev-parse --git-dir` is a question ("where is the git
        // directory?"), not the global option of the same spelling
        // that relocates the repository -- that one takes a value and
        // is only meaningful before the subcommand, where pass 1
        // already refused it. Every git UI asks this on every refresh.
        if (subcommand == "rev-parse" && j > i && args[j] == "--git-dir")
            continue;
        // `-c` and `-C` set configuration and change directory only as
        // GLOBAL options, which pass 1 has already dealt with. After
        // the subcommand they are that subcommand's own: `log -c`
        // (combined diffs), `diff -C` and `blame -C` (copy detection),
        // `commit -C` (reuse a message), `grep -c` (count), `switch -c`
        // (create). Refusing them here protected nothing and sent every
        // one of those commands down the client's fallback path.
        if (j > i && (args[j] == "-c" || args[j] == "-C")) continue;
        if (isForbiddenFor(subcommand, args[j])) {
            err = "argument '" + args[j] + "' is refused for 'git " +
                  subcommand + "': it reaches outside the repository or "
                  "runs a program";
            return false;
        }
        if (isForbiddenGitArg(subcommand, args[j])) {
            err = "argument '" + args[j] + "' is refused: it would let the "
                  "request run an arbitrary command through git";
            return false;
        }
    }
    return true;
}

// Subcommands that may need to authenticate; those get the credential
// broker wired up exactly as git.fetch does.
bool gitExecNeedsCredentials(const std::string& subcommand) {
    return subcommand == "fetch" || subcommand == "pull" ||
           subcommand == "push" || subcommand == "ls-remote" ||
           subcommand == "clone" || subcommand == "submodule";
}

// git.exec { repoPath, args[], authOpId? }
//        -> { exitCode, stdout, stderr, truncated }
// Runs one allowlisted git subcommand in repoPath. Output is capped so
// a `git log` on a huge repository cannot exhaust memory; anything
// over the cap sets `truncated` rather than silently losing the tail
// without saying so.
constexpr size_t kGitExecMaxOutput = 16 * 1024 * 1024;

void fsBarrier();   // defined with the directory watcher
std::optional<std::string> resolveAndAuthorize(
    const std::string& userPath, int& code, std::string& err);
std::optional<std::string> resolveAndAuthorizeForCreate(
    const std::string& userPath, int& code, std::string& err);

// Environment a request may set for the git it runs.
//
// A git UI does not only pass arguments. magit builds a stash by
// pointing GIT_INDEX_FILE at a scratch index and running `update-index`
// and `write-tree` against THAT; run the same commands without the
// variable and they are applied to the user's real index instead --
// which is what happened to every command sent here before this
// existed, since nothing carried the environment across. So the
// variables that change what a command MEANS must travel with it, and a
// request naming one this agent will not honor is refused rather than
// run without it: the client then takes its slow path, which does
// carry it.
//
// Allowlisted by name, like `-c` keys and for the same reason: the
// variables that make git run a program (GIT_EDITOR, GIT_SSH_COMMAND,
// GIT_EXTERNAL_DIFF, GIT_ASKPASS, GIT_PAGER, GIT_EXEC_PATH, ...) or look
// somewhere else for the repository or its configuration (GIT_DIR,
// GIT_WORK_TREE, GIT_CONFIG_*) are too many to enumerate reliably.
bool isAllowedGitEnv(const std::string& key) {
    static const char* const kAllow[] = {
        "GIT_INDEX_FILE",
        "GIT_AUTHOR_NAME", "GIT_AUTHOR_EMAIL", "GIT_AUTHOR_DATE",
        "GIT_COMMITTER_NAME", "GIT_COMMITTER_EMAIL", "GIT_COMMITTER_DATE",
        "GIT_OPTIONAL_LOCKS", "GIT_REFLOG_ACTION", "GIT_MERGE_AUTOEDIT",
        "GIT_LITERAL_PATHSPECS", "GIT_GLOB_PATHSPECS",
        "GIT_NOGLOB_PATHSPECS", "GIT_ICASE_PATHSPECS",
        "LC_ALL", "LC_MESSAGES", "LC_CTYPE", "LANG", "LANGUAGE", "TZ",
        "INSIDE_EMACS", "NO_COLOR", "TERM"};
    for (const char* ok : kAllow)
        if (key == ok) return true;
    return false;
}

// Set by the magit preset (or `git-exec-editor`): a request may then
// name the program git runs to edit a commit message or a rebase
// plan. That is arbitrary execution, and so is only offered where it
// already is -- the magit preset serves `rebase --exec` -- but it is
// what lets a commit be written in the client's own editor: the
// "editor" git is given announces the file and waits to be signalled.
bool g_gitExecEditors = false;

// `env`: { NAME: value | null } -- set, or unset, for one command.
// Appends "KEY=VALUE" / "KEY" entries to `env`. Returns false, having
// responded, when a variable is refused or malformed.
bool gitEnvFromParams(const Responder& rsp, const json& params,
                      const std::string& repoPath,
                      std::vector<std::string>& env) {
    auto ev = params.find("env");
    if (ev == params.end() || ev->is_null()) return true;
    if (!ev->is_object()) {
        rsp.error(kInvalidRequest, "'env' must be an object");
        return false;
    }
    for (auto it2 = ev->begin(); it2 != ev->end(); ++it2) {
        const std::string& key = it2.key();
        // UNSETTING a git variable only removes an influence this
        // process might have inherited; it cannot add one. Callers do
        // it defensively (project.el clears GIT_DIR before every
        // `ls-files`), and refusing would cost them the fast path for
        // asking that nothing unusual be in effect.
        if (it2->is_null() && key.rfind("GIT_", 0) == 0) {
            env.push_back(key);
            continue;
        }
        // All four are how git is told which editor to run.
        const bool editor = g_gitExecEditors &&
                            (key == "GIT_EDITOR" ||
                             key == "GIT_SEQUENCE_EDITOR" ||
                             key == "EDITOR" || key == "VISUAL");
        if (!editor && !isAllowedGitEnv(key)) {
            rsp.error(kPermissionDenied,
                      "environment variable '" + key + "' is not one "
                      "this agent will set for git; the command was "
                      "not run");
            return false;
        }
        if (it2->is_null()) { env.push_back(key); continue; }
        if (!it2->is_string()) {
            rsp.error(kInvalidRequest,
                      "'env' values must be strings or null");
            return false;
        }
        std::string value = it2->get<std::string>();
        if (key == "GIT_INDEX_FILE") {
            // A path git will read and WRITE: it stays inside the
            // sandbox like every other path a client names.
            int code = 0;
            std::string why;
            auto canon = resolveAndAuthorizeForCreate(
                value.empty() || value[0] == '/' ? value
                                                 : repoPath + "/" + value,
                code, why);
            if (!canon) { rsp.error(code, why); return false; }
            value = *canon;
        }
        env.push_back(key + "=" + value);
    }
    return true;
}

void handleGitExec(const Responder& rsp, const json& params) {
    std::string repoPath;
    if (!reqStr(rsp, params, "repoPath", "git.exec", repoPath)) return;
    auto it = params.find("args");
    if (it == params.end() || !it->is_array()) {
        rsp.error(kInvalidRequest, "git.exec requires array param 'args'");
        return;
    }
    std::vector<std::string> args;
    for (const auto& arg : *it) {
        if (!arg.is_string()) {
            rsp.error(kInvalidRequest,
                      "git.exec 'args' must contain only strings");
            return;
        }
        args.push_back(arg.get<std::string>());
    }

    std::string subcommand, err;
    if (!gitExecPermitted(args, subcommand, err)) {
        rsp.error(kPermissionDenied, err);
        return;
    }
    // The directory git runs in is a path a client named, and gets the
    // same treatment as every other one: resolved, and inside the
    // roots. Without this the fs sandbox ended wherever git.exec began.
    {
        int code = 0;
        std::string why;
        auto canonRepo = resolveAndAuthorize(repoPath, code, why);
        if (!canonRepo) { rsp.error(code, why); return; }
        repoPath = *canonRepo;
    }
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info,
                 "git.exec " + subcommand + " in " + repoPath);

    // Never let git page or prompt: both would hang a request forever
    // on a pipe with no terminal.
    // Applied AFTER whatever the request asked for, so that asking to
    // unset them does not work.
    std::vector<std::string> env;
    std::vector<std::string> argv{"--no-pager"};
    argv.insert(argv.end(), args.begin(), args.end());

    if (!gitEnvFromParams(rsp, params, repoPath, env)) return;
    const bool customEnv = !env.empty();
    env.push_back("GIT_PAGER=cat");
    env.push_back("GIT_TERMINAL_PROMPT=0");

    // `stdinBase64`: what the command reads on stdin. This is how a
    // hunk is staged (`git apply --cached -`), so without it the most
    // common thing done in a git UI could not go over this channel.
    std::optional<std::string> input;
    if (auto in = params.find("stdinBase64");
        in != params.end() && in->is_string()) {
        input = base64Decode(in->get<std::string>());
        if (!input) {
            rsp.error(kInvalidRequest,
                      "git.exec 'stdinBase64' is not valid base64");
            return;
        }
    }

    GitRun g;
    std::string authOpId;
    if (gitExecNeedsCredentials(subcommand) &&
        reqStrOptional(params, "authOpId", authOpId)) {
        // The brokered path carries neither; say so rather than run
        // the command without something it was told it depends on.
        if (customEnv || input) {
            rsp.error(kInvalidRequest,
                      "git.exec cannot combine 'authOpId' with 'env' or "
                      "'stdinBase64'; use git.spawn");
            return;
        }
        g = runGitBrokered(argv, repoPath, authOpId);
    } else {
        g = runGitEnv(argv, repoPath, env, input ? &*input : nullptr);
    }
    // Whatever this command changed on disk is announced (fs.changed)
    // BEFORE its reply, so a client that keeps a copy of the
    // directories involved has an up-to-date one by the time it reads
    // the exit code. Its next question is about exactly those files.
    fsBarrier();

    bool truncated = false;
    if (g.out.size() > kGitExecMaxOutput) {
        g.out.resize(kGitExecMaxOutput);
        truncated = true;
    }
    if (g.err.size() > kGitExecMaxOutput) {
        g.err.resize(kGitExecMaxOutput);
        truncated = true;
    }
    // A non-zero exit is data, not a protocol error: git uses exit
    // codes to answer questions (`diff --quiet`, `merge-base
    // --is-ancestor`), and the caller needs the code, not an exception.
    rsp.result(json{{"exitCode", g.exitCode},
                    {"stdout", g.out},
                    {"stderr", g.err},
                    {"truncated", truncated}});
}

// git.showFile { path, sha, file } -> { content: string | null }
// Mirrors LocalBackend.gitShowFile: `git show <sha>:<file>`; stdout on
// exit 0, else null.
void handleShowFile(const Responder& rsp, const json& params) {
    std::string path, sha, file;
    if (!reqStr(rsp, params, "path", "git.showFile", path)) return;
    if (!reqStr(rsp, params, "sha", "git.showFile", sha)) return;
    if (!reqStr(rsp, params, "file", "git.showFile", file)) return;
    GitRun g = runGit({"show", sha + ":" + file}, path);
    rsp.result(json{{"content",
                     g.exitCode == 0 ? json(g.out) : json(nullptr)}});
}

// git.diff { path, from, to, file } -> { diff: string | null }
// Mirrors LocalBackend.gitDiff: `git diff -U3 <from>..<to> -- <file>`.
void handleGitDiff(const Responder& rsp, const json& params) {
    std::string path, from, to, file;
    if (!reqStr(rsp, params, "path", "git.diff", path)) return;
    if (!reqStr(rsp, params, "from", "git.diff", from)) return;
    if (!reqStr(rsp, params, "to", "git.diff", to)) return;
    if (!reqStr(rsp, params, "file", "git.diff", file)) return;
    GitRun g = runGit({"diff", "-U3", from + ".." + to, "--", file}, path);
    rsp.result(json{{"diff", g.exitCode == 0 ? json(g.out) : json(nullptr)}});
}

// git.isAncestor { path, ancestor, descendant } -> { isAncestor: bool }
// Mirrors LocalBackend.gitIsAncestor: `git merge-base --is-ancestor`
// (exit 0 = ancestor, anything else = not).
void handleIsAncestor(const Responder& rsp, const json& params) {
    std::string path, ancestor, descendant;
    if (!reqStr(rsp, params, "path", "git.isAncestor", path)) return;
    if (!reqStr(rsp, params, "ancestor", "git.isAncestor", ancestor)) return;
    if (!reqStr(rsp, params, "descendant", "git.isAncestor", descendant)) return;
    GitRun g = runGit(
        {"merge-base", "--is-ancestor", ancestor, descendant}, path);
    rsp.result(json{{"isAncestor", g.exitCode == 0}});
}

// Defined later (anchors relative roots under $HOME); forward-declared
// so the fs handlers below can resolve paths the same way as
// clone/fetch/diffcache.
std::string resolveRoot(const std::string& p);

// ---- Filesystem sandbox ---------------------------------------------
//
// The agent runs over an authenticated transport, but its user-facing
// promise is "scoped to your clones" -- not "anything readable by the
// remote uid." Before any fs surface touches the kernel, the supplied
// path is (a) anchored under $HOME if relative (resolveRoot, same
// convention as clone/fetch/diffcache), then (b) canonicalized via
// realpath() so every symlink is followed, then (c) checked against a
// configured allowlist. The kernel sees only the canonical path, which
// closes the symlink-swap TOCTOU window: a follow-up rename would
// affect the original input, not the canonical path we hand to read().
//
// Sources of g_allowedRoots (filled once in main() before workers
// start, then read-only -- no locking):
//   * `--allow-root <path>` on the agent's argv (repeatable). Anchored
//     via resolveRoot (so "src" -> "$HOME/src"), realpath()'d, deduped.
//   * If none configured, defaults to [realpath($HOME)]. That is the
//     "at minimum, outside the agent's $HOME" floor from the threat
//     model -- a user who wants to narrow further (e.g. "$HOME/src")
//     does so by passing --allow-root on the host's bootstrap line.
std::vector<std::string> g_allowedRoots;

// The same roots as they were given (anchored, not realpath()'d), for
// the ones whose spelling realpath() changed. Reported beside
// g_allowedRoots so a client can recognise a name written the way the
// user wrote it -- "/home/dev/src" when /home is a symlink to
// /data/home, "/var/folders/..." on macOS where /var is one -- as
// inside the sandbox without a round trip to be told so. The sandbox
// itself never consults this list: every request path is still
// canonicalized and checked against g_allowedRoots.
std::vector<std::string> g_allowedRootsAsGiven;

// Config files named on the exec line (or by another config) that could
// not be read. Not fatal -- see applyConfigFile -- but no longer silent
// either: meta.capabilities reports them, so a client that sent a
// config can tell the user the agent is not running the policy it
// thinks it is. Written in main() before any worker starts.
std::vector<std::string> g_configUnreadable;
std::vector<std::string> g_configLoaded;
// Every config line or flag that was not applied ("<file>:<line>:
// <reason>"), reported in the hello facts and meta.capabilities: a typo
// in a config file must reach the user, not only the agent's stderr.
std::vector<std::string> g_configWarnings;

// True iff `path` is at-or-below `root` on a component boundary. Both
// must be canonical absolutes ('/'-free of '..' and trailing '/'). The
// component boundary matters: "/a/bc" must NOT be considered under
// "/a/b" -- only "/a/b" itself and "/a/b/..." are.
bool isUnderRoot(const std::string& path, const std::string& root) {
    if (root.empty()) return false;
    if (path.size() < root.size()) return false;
    if (path.compare(0, root.size(), root) != 0) return false;
    if (path.size() == root.size()) return true;        // path == root
    if (root.back() == '/') return true;                // root is "/"
    return path[root.size()] == '/';
}

// Anchor + symlink-resolve + allowlist-check. Returns the canonical
// absolute path on success. On failure, fills `err` with a message
// suitable for the wire and sets `code` to NOT_FOUND (path can't be
// resolved on disk) or PERMISSION_DENIED (resolved, but outside every
// allowed root). The returned canonical path is what the caller hands
// to grc_fs_* / directory_iterator -- never the raw input.
std::optional<std::string> resolveAndAuthorize(
    const std::string& userPath, int& code, std::string& err) {
    const std::string anchored = resolveRoot(userPath);
    char real[4096];
    if (::realpath(anchored.c_str(), real) == nullptr) {
        code = kNotFound;
        err = "could not resolve '" + userPath + "': " +
              std::strerror(errno);
        return std::nullopt;
    }
    std::string canon(real);
    for (const auto& root : g_allowedRoots) {
        if (isUnderRoot(canon, root)) return canon;
    }
    code = kPermissionDenied;
    err = "path '" + canon +
          "' is outside the agent's allowed roots (configure with "
          "--allow-root)";
    return std::nullopt;
}

// Defined with the fs metadata section below; the read handlers above
// it report size/mtime through the same helper.
json statJson(const std::string& path);
long long mtimeNanos(const struct stat& st);

// fs.readFile { path } -> { content }
// Working-tree read via the Core fs surface (grc_fs_read_file). Pure
// I/O, so no GitGuard (the kernel arbitrates; free parallelism). The
// JSON emit is UTF-8-safe (dumpSafe) so binary blobs don't abort the
// response; out_size is authoritative (content may contain NULs).
//
// Sandbox: the canonical (symlink-resolved) path must lie inside a
// configured allowed root. Reads the canonical path -- not the raw
// input -- so a post-check symlink swap can't redirect the read.
void handleFsReadFile(const Responder& rsp, const json& params) {
    std::string path;
    if (!reqStr(rsp, params, "path", "fs.readFile", path)) return;
    int code = 0;
    std::string err;
    auto canon = resolveAndAuthorize(path, code, err);
    if (!canon) {
        rsp.error(code, err);
        return;
    }
    // `maxBytes`: decline, with the size, rather than send more than
    // the client is prepared to hold. A client fetching a body ahead of
    // knowing its size (so that the open costs one round trip, not
    // two) needs the agent to be the one that looks first.
    if (auto it = params.find("maxBytes");
        it != params.end() && it->is_number_integer()) {
        struct stat pre{};
        if (::stat(canon->c_str(), &pre) == 0 && S_ISREG(pre.st_mode) &&
            static_cast<long long>(pre.st_size) > it->get<long long>()) {
            rsp.result(json{{"tooLarge", true},
                            {"size", static_cast<long long>(pre.st_size)},
                            {"mtime", static_cast<long long>(pre.st_mtime)},
                            {"mtimeNs", mtimeNanos(pre)},
                            {"mode", static_cast<int>(pre.st_mode & 07777)}});
            return;
        }
    }
    char* buf = nullptr;
    int64_t size = 0;
    GRCError e = grc_fs_read_file(canon->c_str(), &buf, &size);
    if (e != GRC_SUCCESS) {
        rsp.error(e == GRC_ERROR_INVALID_ARGUMENT ? kInvalidRequest
                                                  : kNotFound,
                  "could not read '" + *canon + "': " + grcErrName(e));
        return;
    }
    std::string content(buf, buf + (size > 0 ? static_cast<size_t>(size) : 0));
    grc_free_string(buf);

    json out;
    // `base64: true` returns the bytes verbatim. A JSON string cannot
    // carry arbitrary bytes, so a client that must reproduce a file
    // exactly -- an editor writing it back -- asks for base64 and does
    // its own decoding. `content` stays the default for the callers
    // that just want text.
    if (params.value("base64", false)) {
        out["contentBase64"] = base64Encode(content);
    } else {
        out["content"] = content;
    }
    // The modification time comes back with the bytes so a client can
    // detect a concurrent change without a second round trip -- the
    // whole point on a slow link.
    if (params.value("stat", false)) {
        json st = statJson(*canon);
        out["size"] = st.value("size", 0LL);
        out["mtime"] = st.value("mtime", 0LL);
        out["mtimeNs"] = st.value("mtimeNs", 0LL);
        out["mode"] = st.value("mode", 0);
    }
    rsp.result(out);
}

// One directory entry with attributes, in the shape fs.listDirectory
// returns and fs.changed pushes. `{ name, deleted: true }` when the
// name is no longer there -- which is itself the news, for a watcher.
json attributedEntry(const std::string& dir, const std::string& name) {
    const std::string child = dir + "/" + name;
    json st = statJson(child);
    if (!st.value("exists", false))
        return json{{"name", name}, {"deleted", true}};
    json entry{{"name", name}, {"isDir", st.value("isDir", false)}};
    for (const char* key : {"size", "mtime", "mtimeNs", "mode", "isSymlink",
                            "symlinkTarget", "isRegular", "uid", "gid",
                            "readable", "writable"}) {
        if (st.contains(key)) entry[key] = st[key];
    }
    // The resolved path, so a client can answer file-truename from the
    // listing instead of stat'ing every entry again.
    char real[4096];
    entry["path"] = ::realpath(child.c_str(), real) != nullptr
                        ? std::string(real)
                        : child;
    return entry;
}

// ---- Directory watches: fs.changed -----------------------------------
//
// A client that has listed a directory holds a copy of it. Without
// this, the copy can only be trusted for a guessed number of seconds,
// and every command issued after that pays a round trip to re-read
// state that almost never changed. With it, the agent keeps the copy
// current: it watches each directory a client asks to have watched and
// pushes the entries that changed. The client's copy is then good for
// as long as the connection is, and a directory listing becomes
// something that is fetched once.
//
// What is pushed is the new STATE of each changed name (its attributes,
// or `deleted`), not an invalidation -- so the client never has to come
// back and ask, and applying a notification twice, or one that a
// listing already reflects, is harmless.
//
// Linux only (inotify). Elsewhere, and on filesystems where inotify
// cannot see changes made by other machines (NFS, SMB, FUSE, ...),
// `watch` is declined and the listing says `watching: false`; the
// client then falls back to its time-based cache for that directory.
class DirWatcher {
public:
    // Start watching `dir` (canonical). Returns whether it is watched.
    // Call BEFORE reading the directory: a change that lands between
    // the two is then reported rather than lost.
    bool watch(const std::string& dir) {
#if defined(__linux__)
        std::lock_guard<std::mutex> l(m_);
        if (byDir_.count(dir) != 0) return true;
        if (stopping_ || !localFilesystem(dir)) return false;
        if (fd_ < 0 && !startLocked()) return false;
        const int wd = ::inotify_add_watch(
            fd_, dir.c_str(),
            IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                IN_CLOSE_WRITE | IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF |
                IN_MOVE_SELF | IN_ONLYDIR);
        if (wd < 0) return false;   // ENOSPC (watch limit), EACCES, ...
        byDir_[dir] = wd;
        byWd_[wd] = Watch{dir, {}};
        order_.push_back(dir);
        // Bounded: the oldest watch gives way. Its directory is told,
        // so the client stops treating its copy as live.
        while (byDir_.size() > kMaxWatches && !order_.empty()) {
            const std::string victim = order_.front();
            order_.pop_front();
            if (victim == dir) { order_.push_back(dir); continue; }
            dropLocked(victim, true);
        }
        return true;
#else
        (void)dir;
        return false;
#endif
    }

    // Stop watching `dir` without telling anyone (the caller is about
    // to say what it needs to in its own reply).
    void forget(const std::string& dir) {
#if defined(__linux__)
        std::lock_guard<std::mutex> l(m_);
        dropLocked(dir, false);
#else
        (void)dir;
#endif
    }

    // Deliver every change that has already happened, now, and return
    // once the notifications are queued. A request handler calls this
    // before replying to anything that modified the filesystem; since
    // fs.changed travels on the interactive lane, it is then on the
    // wire ahead of that reply. The kernel queues an inotify event as
    // part of the operation that causes it, so "already happened" is
    // exactly what is in the queue at this moment.
    void barrier() {
#if defined(__linux__)
        std::unique_lock<std::mutex> l(m_);
        if (fd_ < 0 || stopping_ || byDir_.empty()) return;
        const unsigned long want = ++barrierAsked_;
        const char b = 2;
        (void)!::write(wake_[1], &b, 1);
        barrierCv_.wait_for(l, std::chrono::milliseconds(500),
                            [&] { return barrierDone_ >= want || stopping_; });
#endif
    }

    void stop() {
#if defined(__linux__)
        {
            std::lock_guard<std::mutex> l(m_);
            stopping_ = true;
            if (fd_ < 0) return;
        }
        barrierCv_.notify_all();
        const char b = 1;
        (void)!::write(wake_[1], &b, 1);
        if (thread_.joinable()) thread_.join();
        ::close(fd_);
        ::close(wake_[0]);
        ::close(wake_[1]);
        fd_ = -1;
#endif
    }

    size_t count() {
        std::lock_guard<std::mutex> l(m_);
        return byDir_.size();
    }

private:
#if defined(__linux__)
    static constexpr size_t kMaxWatches = 2048;
    // Names changed in one directory within one coalescing window
    // beyond which the whole listing is declared stale instead.
    static constexpr size_t kMaxNamesPerNote = 256;
    // A directory that keeps changing (a build tree, a log directory)
    // is not worth narrating: after this many notifications inside
    // kBusyWindowMs its watch is dropped and the client goes back to
    // its time-based cache for it.
    static constexpr int kBusyNotes = 40;
    static constexpr int kBusyWindowMs = 10000;
    static constexpr int kQuietMs = 25;     // coalesce until this quiet...
    static constexpr int kMaxHoldMs = 150;  // ...but never hold longer

    struct Watch {
        std::string dir;
        std::deque<std::chrono::steady_clock::time_point> notes;
    };

    // inotify reports only what happens through THIS machine's kernel.
    // On a network filesystem another host's write is invisible, and a
    // watch there would vouch for a copy it cannot keep current.
    static bool localFilesystem(const std::string& dir) {
        struct statfs sf{};
        if (::statfs(dir.c_str(), &sf) != 0) return false;
        switch (static_cast<unsigned long>(sf.f_type)) {
        case 0x6969UL:       // NFS
        case 0x517BUL:       // SMB
        case 0xFF534D42UL:   // CIFS
        case 0xFE534D42UL:   // SMB2
        case 0x65735546UL:   // FUSE (sshfs, rclone, ...)
        case 0x00C36400UL:   // Ceph
        case 0x01021997UL:   // 9p
        case 0x0BD00BD0UL:   // Lustre
        case 0x47504653UL:   // GPFS
        case 0x5346414FUL:   // AFS
        case 0x73757245UL:   // Coda
        case 0x564CUL:       // NCP
            return false;
        default:
            return true;
        }
    }

    bool startLocked() {
        fd_ = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd_ < 0) return false;
        if (::pipe(wake_) != 0) { ::close(fd_); fd_ = -1; return false; }
        ::fcntl(wake_[0], F_SETFD, FD_CLOEXEC);
        ::fcntl(wake_[1], F_SETFD, FD_CLOEXEC);
        thread_ = std::thread([this] { loop(); });
        return true;
    }

    void dropLocked(const std::string& dir, bool tell) {
        auto it = byDir_.find(dir);
        if (it == byDir_.end()) return;
        ::inotify_rm_watch(fd_, it->second);
        byWd_.erase(it->second);
        byDir_.erase(it);
        order_.erase(std::remove(order_.begin(), order_.end(), dir),
                     order_.end());
        if (tell) emit(json{{"path", dir}, {"reset", true},
                            {"unwatched", true}});
    }

    static void emit(json params) {
        g_writer.enqueue(Lane::Interactive,
                         dumpSafe(json{{"jsonrpc", "2.0"},
                                       {"method", "fs.changed"},
                                       {"params", std::move(params)}}));
    }

    void loop() {
        // dir -> names changed in the current window; an empty set with
        // `reset` means "re-read the whole thing".
        std::map<std::string, std::unordered_set<std::string>> pending;
        std::unordered_set<std::string> resets, gone;
        bool overflow = false;
        alignas(struct inotify_event) char buf[64 * 1024];
        while (true) {
            struct pollfd pf[2] = {{fd_, POLLIN, 0}, {wake_[0], POLLIN, 0}};
            const bool holding = !pending.empty() || !resets.empty() ||
                                 !gone.empty() || overflow;
            // Idle: sleep until something happens. Holding: wait for
            // the burst to go quiet, bounded by kMaxHoldMs overall.
            auto holdStart = std::chrono::steady_clock::now();
            int timeout = holding ? kQuietMs : -1;
            int n = ::poll(pf, 2, timeout);
            if (n < 0 && errno == EINTR) continue;
            unsigned long barrier = 0;
            if (pf[1].revents != 0) {
                char wake[64];
                (void)!::read(wake_[0], wake, sizeof(wake));
                std::lock_guard<std::mutex> l(m_);
                if (stopping_) return;
                barrier = barrierAsked_;
            }
            bool flush = (n == 0) || barrier != 0;
            // A barrier drains whatever is queued even if poll did not
            // report it yet in this pass.
            if ((n > 0 && (pf[0].revents & POLLIN) != 0) || barrier != 0) {
                while (true) {
                    const ssize_t r = ::read(fd_, buf, sizeof(buf));
                    if (r <= 0) break;
                    std::lock_guard<std::mutex> l(m_);
                    for (char* p = buf; p < buf + r;) {
                        auto* ev = reinterpret_cast<struct inotify_event*>(p);
                        p += sizeof(struct inotify_event) + ev->len;
                        if ((ev->mask & IN_Q_OVERFLOW) != 0) {
                            overflow = true;
                            continue;
                        }
                        auto it = byWd_.find(ev->wd);
                        if (it == byWd_.end()) continue;
                        const std::string& dir = it->second.dir;
                        if ((ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF |
                                         IN_IGNORED)) != 0) {
                            gone.insert(dir);
                            continue;
                        }
                        if (ev->len == 0) continue;
                        const std::string name(ev->name);
                        // Our own atomic-write temp files come and go
                        // inside one request; nobody needs to hear.
                        if (name.rfind(".scrutiny-write-", 0) == 0) continue;
                        auto& names = pending[dir];
                        if (names.size() >= kMaxNamesPerNote)
                            resets.insert(dir);
                        else
                            names.insert(name);
                    }
                }
                if (!holdStartSet_) {
                    firstEvent_ = holdStart;
                    holdStartSet_ = true;
                }
                flush = barrier != 0 ||
                        std::chrono::steady_clock::now() - firstEvent_ >=
                            std::chrono::milliseconds(kMaxHoldMs);
            }
            struct BarrierDone {
                DirWatcher* w; unsigned long n;
                ~BarrierDone() {
                    if (n == 0) return;
                    { std::lock_guard<std::mutex> l(w->m_);
                      w->barrierDone_ = std::max(w->barrierDone_, n); }
                    w->barrierCv_.notify_all();
                }
            } barrierDone{this, flush ? barrier : 0};
            if (!flush) continue;
            holdStartSet_ = false;

            if (overflow) {
                // The kernel dropped events: nothing a client holds can
                // be vouched for. Watches stay; copies must be re-read.
                emit(json{{"all", true}, {"reset", true}});
                overflow = false;
                pending.clear();
                resets.clear();
            }
            for (const auto& dir : gone) {
                std::lock_guard<std::mutex> l(m_);
                pending.erase(dir);
                resets.erase(dir);
                dropLocked(dir, true);
            }
            gone.clear();
            const auto now = std::chrono::steady_clock::now();
            for (auto& kv : pending) {
                const std::string& dir = kv.first;
                bool busy = false;
                {
                    std::lock_guard<std::mutex> l(m_);
                    auto wdIt = byDir_.find(dir);
                    if (wdIt == byDir_.end()) continue;   // dropped meanwhile
                    auto& notes = byWd_[wdIt->second].notes;
                    notes.push_back(now);
                    while (!notes.empty() &&
                           now - notes.front() >
                               std::chrono::milliseconds(kBusyWindowMs))
                        notes.pop_front();
                    if (static_cast<int>(notes.size()) > kBusyNotes) {
                        dropLocked(dir, true);
                        busy = true;
                    }
                }
                if (busy) continue;
                if (resets.count(dir) != 0) {
                    emit(json{{"path", dir}, {"reset", true}});
                    continue;
                }
                json entries = json::array();
                for (const auto& name : kv.second)
                    entries.push_back(attributedEntry(dir, name));
                emit(json{{"path", dir},
                          {"entries", std::move(entries)},
                          {"self", statJson(dir)}});
            }
            pending.clear();
            resets.clear();
        }
    }

    int fd_ = -1;
    int wake_[2] = {-1, -1};
    std::unordered_map<int, Watch> byWd_;
    std::deque<std::string> order_;
    std::thread thread_;
    std::chrono::steady_clock::time_point firstEvent_{};
    bool holdStartSet_ = false;
    std::condition_variable barrierCv_;
    unsigned long barrierAsked_ = 0;
    unsigned long barrierDone_ = 0;
#endif
    std::mutex m_;
    std::unordered_map<std::string, int> byDir_;
    [[maybe_unused]] bool stopping_ = false;  // read only on Linux
};

DirWatcher g_dirWatcher;

void fsBarrier() { g_dirWatcher.barrier(); }

// fs.listDirectory { path } -> { path, entries: [{ name, isDir }] }
// Read-only listing for the remote-clone directory browser. Relative
// paths anchor under $HOME (resolveRoot), matching clone/fetch/diffcache.
// The returned `path` is **canonical+absolute** (realpath() resolves
// `.`/`..`/symlinks) so the browser can start at "." (=> the remote
// $HOME) and then do reliable parent/child path math off it.
// `.`/`..` are naturally excluded by directory_iterator; `is_directory`
// follows symlinks (a link to a dir reads as a dir, so the browser can
// descend it) -- parity with LocalBackend (fileExists follows links).
// Entries are sorted by name ascending so local and remote orderings
// match. Pure I/O (kernel arbitrates), so no GitGuard.
//
// Sandbox: same allowlist as fs.readFile -- the directory the browser
// lands on must be inside a configured allowed root. The browser
// cannot peek at /etc or any other tree outside the user's clones.
void handleFsListDirectory(const Responder& rsp, const json& params) {
    std::string path;
    if (!reqStr(rsp, params, "path", "fs.listDirectory", path)) return;
    int code = 0;
    std::string err;
    auto canon = resolveAndAuthorize(path, code, err);
    if (!canon) {
        rsp.error(code, err);
        return;
    }
    path = *canon;
    // Watch first, read second: a change landing between the two is
    // then delivered as fs.changed instead of falling in the gap.
    const bool wantWatch = params.value("watch", false);
    const bool watching = wantWatch && g_dirWatcher.watch(path);
    std::error_code ec;
    std::filesystem::directory_iterator it(path, ec), end;
    if (ec) {
        rsp.error(kNotFound,
                  "could not list '" + path + "': " + ec.message());
        return;
    }
    const bool wantAttributes = params.value("attributes", false);
    std::vector<std::pair<std::string, bool>> kids;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code dec;
        bool isDir = it->is_directory(dec);  // follows symlinks
        kids.emplace_back(it->path().filename().string(), isDir);
    }
    // A client that only wants to know about ONE name in here asks for
    // the listing because the listing answers its next ten questions
    // too -- but not at any price. Past `maxEntries` it gets the count
    // instead and asks about that one name directly; a directory of
    // fifty thousand files must not become megabytes on a slow link
    // because somebody ran file-exists-p in it.
    if (auto it = params.find("maxEntries");
        it != params.end() && it->is_number_integer() &&
        kids.size() > static_cast<size_t>(std::max(0, it->get<int>()))) {
        if (watching) g_dirWatcher.forget(path);
        json big{{"path", path}, {"tooLarge", true}, {"count", kids.size()}};
        if (wantAttributes) big["self"] = statJson(path);
        if (wantWatch) big["watching"] = false;
        rsp.result(big);
        return;
    }
    std::sort(kids.begin(), kids.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    json entries = json::array();
    for (const auto& k : kids) {
        if (wantAttributes) {
            // Attributes for the whole listing in one reply: dired and
            // minibuffer completion would otherwise stat every entry
            // individually, which is exactly the round-trip storm this
            // method exists to avoid.
            json entry = attributedEntry(path, k.first);
            // Vanished between readdir and stat: it is not there.
            if (entry.value("deleted", false)) continue;
            entries.push_back(std::move(entry));
        } else {
            entries.push_back(json{{"name", k.first}, {"isDir", k.second}});
        }
    }
    json out{{"path", path}, {"entries", entries}};
    // The directory's own attributes ride along: the next thing a
    // client asks after listing a directory is about the directory.
    if (wantAttributes) out["self"] = statJson(path);
    if (wantWatch) out["watching"] = watching;
    rsp.result(out);
}
// ---- fs metadata and writes ------------------------------------------
//
// These exist so an Emacs file-name handler can serve find-file, save,
// dired and completion over the agent channel instead of TRAMP's
// shell protocol -- on a link where opening a session is expensive
// that is the difference between remote editing being usable and not.
//
// Writes are OFF unless the operator passes --allow-write. The agent
// was read-only by design, and turning that off is the operator's
// decision, not a client's. Everything still goes through the same
// --allow-root sandbox; --allow-write widens *what* may be done to a
// path, never *which* paths are reachable.
// Names the temp file an atomic write lands in. Only needs to be
// unique among concurrent writes in this process.
std::atomic<unsigned long> g_writeSeq{0};

// Authorize a path that does not exist yet (a file about to be
// created, a directory about to be made). realpath() fails on a
// missing leaf, so the PARENT is resolved and authorized and the leaf
// is appended to the canonical parent. The kernel then sees a path
// whose every existing component was checked -- a symlinked parent
// cannot redirect the write outside the roots.
std::optional<std::string> resolveAndAuthorizeForCreate(
    const std::string& userPath, int& code, std::string& err) {
    const std::string anchored = resolveRoot(userPath);
    // An existing path takes the ordinary route (this also covers
    // overwriting a file that is already there).
    {
        char real[4096];
        if (::realpath(anchored.c_str(), real) != nullptr)
            return resolveAndAuthorize(userPath, code, err);
    }
    // Peel off trailing components until something exists. `mkdir -p`
    // legitimately names several missing levels at once, so a helper
    // that only handled a missing leaf would refuse it.
    std::vector<std::string> missing;
    std::string existing = anchored;
    while (true) {
        const size_t slash = existing.find_last_of('/');
        if (slash == std::string::npos || slash == 0) {
            code = kInvalidRequest;
            err = "refusing to create '" + userPath +
                  "' at the filesystem root";
            return std::nullopt;
        }
        const std::string leaf = existing.substr(slash + 1);
        existing = existing.substr(0, slash);
        if (leaf.empty() || leaf == ".") continue;
        if (leaf == "..") {
            // A `..` below a component that does not exist cannot be
            // resolved safely: there is no directory to step out of,
            // so the check would be guessing.
            code = kInvalidRequest;
            err = "'" + userPath + "' traverses '..' through a missing "
                  "directory";
            return std::nullopt;
        }
        missing.push_back(leaf);
        char real[4096];
        if (::realpath(existing.c_str(), real) != nullptr) break;
    }
    if (missing.empty()) {
        code = kInvalidRequest;
        err = "'" + userPath + "' does not name a path to create";
        return std::nullopt;
    }
    // Authorize the deepest component that actually exists; every
    // symlink along it is resolved, so nothing below can escape.
    auto canonExisting = resolveAndAuthorize(existing, code, err);
    if (!canonExisting) return std::nullopt;
    std::string out = *canonExisting;
    for (auto it = missing.rbegin(); it != missing.rend(); ++it)
        out += "/" + *it;
    return out;
}

// Authorize a path without resolving its own final component, so a
// symlink can be described rather than followed. The parent is fully
// canonicalized and checked, which is what keeps the sandbox intact:
// no existing directory component can point outside the roots.
std::optional<std::string> resolveAndAuthorizeNoFollow(
    const std::string& userPath, int& code, std::string& err) {
    const std::string anchored = resolveRoot(userPath);
    const size_t slash = anchored.find_last_of('/');
    if (slash == std::string::npos || slash == 0)
        return resolveAndAuthorize(userPath, code, err);
    const std::string leaf = anchored.substr(slash + 1);
    // "." and ".." have no leaf to preserve, and a trailing slash means
    // a directory was named; ordinary resolution is right for those.
    if (leaf.empty() || leaf == "." || leaf == "..")
        return resolveAndAuthorize(userPath, code, err);
    int parentCode = 0;
    std::string parentErr;
    auto canonParent = resolveAndAuthorize(anchored.substr(0, slash),
                                           parentCode, parentErr);
    if (canonParent) return *canonParent + "/" + leaf;
    // The parent may legitimately be outside the roots -- an allowed
    // root's own parent always is. Fall back to authorizing the path
    // itself, which is the stricter check, never a looser one.
    return resolveAndAuthorize(userPath, code, err);
}

// Reject a write when the agent was not started with --allow-write.
bool writesPermitted(const Responder& rsp, const char* method) {
    if (g_allowWrite) return true;
    rsp.error(kPermissionDenied,
              std::string(method) + " is disabled; this agent is read-only "
              "(start it with --allow-write to enable the fs write surface)");
    return false;
}

// `struct stat` as the wire shape the Emacs handler turns into an
// Emacs `file-attributes` list. mtime is seconds since the epoch;
// `mode` is the permission bits only, so a client never has to know
// the platform's S_IF* encoding.
long long mtimeNanos(const struct stat& st) {
#if defined(__APPLE__)
    return static_cast<long long>(st.st_mtimespec.tv_sec) * 1000000000LL +
           st.st_mtimespec.tv_nsec;
#else
    return static_cast<long long>(st.st_mtim.tv_sec) * 1000000000LL +
           st.st_mtim.tv_nsec;
#endif
}

json statJson(const std::string& path) {
    struct stat st{};
    struct stat lst{};
    const bool haveLink = (::lstat(path.c_str(), &lst) == 0);
    if (::stat(path.c_str(), &st) != 0) {
        // A dangling symlink: it exists as a link even though its
        // target does not, and a client must be able to tell.
        if (haveLink && S_ISLNK(lst.st_mode)) {
            char buf[4096];
            const ssize_t n = ::readlink(path.c_str(), buf, sizeof(buf) - 1);
            return json{{"exists", true}, {"isDir", false},
                        {"isRegular", false}, {"isSymlink", true},
                        {"symlinkTarget", n > 0 ? std::string(buf, n) : ""},
                        {"size", 0}, {"mtime", 0},
                        {"mode", static_cast<int>(lst.st_mode & 07777)},
                        {"readable", false}, {"writable", false}};
        }
        return json{{"exists", false}};
    }
    std::string target;
    if (haveLink && S_ISLNK(lst.st_mode)) {
        char buf[4096];
        const ssize_t n = ::readlink(path.c_str(), buf, sizeof(buf) - 1);
        if (n > 0) target.assign(buf, n);
    }
    return json{{"exists", true},
                {"isDir", S_ISDIR(st.st_mode)},
                {"isRegular", S_ISREG(st.st_mode)},
                {"isSymlink", haveLink && S_ISLNK(lst.st_mode)},
                {"symlinkTarget", target},
                {"size", static_cast<long long>(st.st_size)},
                {"mtime", static_cast<long long>(st.st_mtime)},
                // Whole seconds cannot tell two saves in the same second
                // apart, and a conditional write (fs.writeFile ifMtimeNs)
                // is only as good as the timestamp it compares.
                {"mtimeNs", mtimeNanos(st)},
                {"mode", static_cast<int>(st.st_mode & 07777)},
                {"uid", static_cast<int>(st.st_uid)},
                {"gid", static_cast<int>(st.st_gid)},
                {"readable", ::access(path.c_str(), R_OK) == 0},
                {"writable", ::access(path.c_str(), W_OK) == 0}};
}

// fs.stat { path } -> the shape above, or { exists: false }.
// A path outside the roots is PERMISSION_DENIED; a path inside them
// that simply is not there answers { exists: false } rather than an
// error, because "does this exist?" is the question being asked.
void handleFsStat(const Responder& rsp, const json& params) {
    std::string path;
    if (!reqStr(rsp, params, "path", "fs.stat", path)) return;
    int code = 0;
    std::string err;
    // Authorize via the parent, NOT via the path itself: canonicalizing
    // the final component resolves a symlink away, so the answer would
    // describe the target and `isSymlink` would always be false. Every
    // directory component is still resolved and checked, so nothing
    // below the roots becomes reachable.
    auto canon = resolveAndAuthorizeNoFollow(path, code, err);
    if (!canon) {
        if (code == kNotFound) { rsp.result(json{{"exists", false}}); return; }
        rsp.error(code, err);
        return;
    }
    json out = statJson(*canon);
    // `path` is the canonical name of the target, which is what a
    // client wants for file-truename; the stat fields above describe
    // the link itself.
    char real[4096];
    out["path"] = ::realpath(canon->c_str(), real) != nullptr
                      ? std::string(real)
                      : *canon;
    rsp.result(out);
}

// fs.statBatch { paths[] } -> { stats: [...] } in the same order.
// dired and minibuffer completion stat every entry in a directory;
// one round trip for all of them is the entire point on a slow link.
void handleFsStatBatch(const Responder& rsp, const json& params) {
    auto it = params.find("paths");
    if (it == params.end() || !it->is_array()) {
        rsp.error(kInvalidRequest, "fs.statBatch requires array param 'paths'");
        return;
    }
    json stats = json::array();
    for (const auto& entry : *it) {
        if (!entry.is_string()) {
            stats.push_back(json{{"exists", false},
                                 {"error", "path is not a string"}});
            continue;
        }
        int code = 0;
        std::string err;
        auto canon = resolveAndAuthorizeForCreate(entry.get<std::string>(),
                                                  code, err);
        if (!canon) {
            // One bad path must not fail the batch: the caller gets a
            // per-entry answer and decides what to do about it.
            json bad{{"exists", false}};
            if (code == kPermissionDenied) bad["denied"] = true;
            stats.push_back(bad);
            continue;
        }
        json one = statJson(*canon);
        one["path"] = *canon;
        stats.push_back(one);
    }
    rsp.result(json{{"stats", stats}});
}

// fs.writeFile { path, content | contentBase64, mode?, createDirs? }
//            -> { ok, size, mtime }
// Atomic: the bytes land in a temp file beside the target, are fsync'd,
// then renamed over it. A crash or a dropped transport therefore leaves
// either the old file or the new one -- never a truncated buffer, which
// is the failure mode that loses a user's work.
void handleFsWriteFile(const Responder& rsp, const json& params) {
    if (!writesPermitted(rsp, "fs.writeFile")) return;
    std::string path;
    if (!reqStr(rsp, params, "path", "fs.writeFile", path)) return;

    std::string bytes;
    if (auto it = params.find("contentBase64");
        it != params.end() && it->is_string()) {
        auto decoded = base64Decode(it->get<std::string>());
        if (!decoded) {
            rsp.error(kInvalidRequest,
                      "fs.writeFile 'contentBase64' is not valid base64");
            return;
        }
        bytes = std::move(*decoded);
    } else if (auto ct = params.find("content");
               ct != params.end() && ct->is_string()) {
        bytes = ct->get<std::string>();
    } else {
        rsp.error(kInvalidRequest,
                  "fs.writeFile requires string param 'content' or "
                  "'contentBase64'");
        return;
    }

    int code = 0;
    std::string err;
    auto canon = resolveAndAuthorizeForCreate(path, code, err);
    if (!canon) { rsp.error(code, err); return; }

    const size_t slash = canon->find_last_of('/');
    const std::string dir = canon->substr(0, slash);
    if (params.value("createDirs", false)) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
    }

    // The temp file must share a filesystem with the target for
    // rename() to be atomic, so it goes in the same directory.
    std::string tmp = dir + "/.scrutiny-write-" +
                      std::to_string(static_cast<long long>(::getpid())) +
                      "-" + std::to_string(g_writeSeq.fetch_add(1) + 1);
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        rsp.error(kInternal, "could not create '" + tmp + "': " +
                                 std::strerror(errno));
        return;
    }
    size_t written = 0;
    bool failed = false;
    while (written < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + written,
                                  bytes.size() - written);
        if (n <= 0) { failed = true; break; }
        written += static_cast<size_t>(n);
    }
    // fsync before rename: without it the rename can be durable while
    // the contents are not, which is how "the file is there but empty"
    // happens after a crash.
    if (!failed && ::fsync(fd) != 0) failed = true;
    const std::string writeErr = failed ? std::strerror(errno) : "";
    ::close(fd);
    if (failed) {
        ::unlink(tmp.c_str());
        rsp.error(kInternal, "write to '" + *canon + "' failed: " + writeErr);
        return;
    }

    // Preserve the existing mode when overwriting; otherwise honor an
    // explicit mode, else fall back to the process umask's 0644.
    mode_t mode = 0644;
    struct stat st{};
    const bool existed = (::stat(canon->c_str(), &st) == 0);
    if (existed) mode = st.st_mode & 07777;

    // Conditional write: "replace the file I read, not whatever is
    // there now". The client names the mtime it last saw; if the file
    // has moved on (or appeared, or gone) the write is not installed
    // and the answer says so -- as data, because a conflict is a
    // question for the user, not a failure of the request. This is
    // what lets a client trust its cached attributes when saving
    // instead of spending a round trip re-checking them first.
    // `ifMtimeNs: 0` means "only if it does not exist".
    if (auto it = params.find("ifMtimeNs");
        it != params.end() && it->is_number_integer()) {
        const long long expected = it->get<long long>();
        const long long actual = existed ? mtimeNanos(st) : 0;
        if (expected != actual) {
            ::unlink(tmp.c_str());
            json cur = existed ? statJson(*canon) : json{{"exists", false}};
            rsp.result(json{{"ok", false},
                            {"conflict", true},
                            {"exists", existed},
                            {"size", cur.value("size", 0LL)},
                            {"mtime", cur.value("mtime", 0LL)},
                            {"mtimeNs", cur.value("mtimeNs", 0LL)}});
            return;
        }
    }
    if (auto it = params.find("mode");
        it != params.end() && it->is_number_integer())
        mode = static_cast<mode_t>(it->get<int>() & 07777);
    ::chmod(tmp.c_str(), mode);

    if (::rename(tmp.c_str(), canon->c_str()) != 0) {
        const std::string reason = std::strerror(errno);
        ::unlink(tmp.c_str());
        rsp.error(kInternal,
                  "could not install '" + *canon + "': " + reason);
        return;
    }
    json out = statJson(*canon);
    fsBarrier();
    rsp.result(json{{"ok", true},
                    {"size", out.value("size", 0LL)},
                    {"mtime", out.value("mtime", 0LL)},
                    {"mtimeNs", out.value("mtimeNs", 0LL)},
                    {"mode", out.value("mode", 0)},
                    // The file as a directory entry, exactly as a
                    // listing would show it: a client keeping a copy
                    // of the directory files this and is current,
                    // without waiting to be told by fs.changed.
                    {"entry", attributedEntry(dir, canon->substr(slash + 1))}});
}

// fs.mkdir { path, parents? } -> { ok }
void handleFsMkdir(const Responder& rsp, const json& params) {
    if (!writesPermitted(rsp, "fs.mkdir")) return;
    std::string path;
    if (!reqStr(rsp, params, "path", "fs.mkdir", path)) return;
    int code = 0;
    std::string err;
    auto canon = resolveAndAuthorizeForCreate(path, code, err);
    if (!canon) { rsp.error(code, err); return; }
    std::error_code ec;
    if (params.value("parents", false)) {
        std::filesystem::create_directories(*canon, ec);
    } else {
        std::filesystem::create_directory(*canon, ec);
    }
    if (ec && !std::filesystem::is_directory(*canon)) {
        rsp.error(kInternal,
                  "could not create '" + *canon + "': " + ec.message());
        return;
    }
    fsBarrier();
    rsp.result(json{{"ok", true}});
}

// fs.delete { path, recursive? } -> { ok, removed }
void handleFsDelete(const Responder& rsp, const json& params) {
    if (!writesPermitted(rsp, "fs.delete")) return;
    std::string path;
    if (!reqStr(rsp, params, "path", "fs.delete", path)) return;
    int code = 0;
    std::string err;
    auto canon = resolveAndAuthorize(path, code, err);
    if (!canon) { rsp.error(code, err); return; }
    std::error_code ec;
    std::uintmax_t removed = 0;
    if (params.value("recursive", false)) {
        removed = std::filesystem::remove_all(*canon, ec);
    } else {
        // remove() on a non-empty directory fails, which is what the
        // caller asked for by not passing recursive.
        removed = std::filesystem::remove(*canon, ec) ? 1 : 0;
    }
    if (ec) {
        rsp.error(kInternal,
                  "could not delete '" + *canon + "': " + ec.message());
        return;
    }
    fsBarrier();
    rsp.result(json{{"ok", true},
                    {"removed", static_cast<long long>(removed)}});
}

// fs.rename { from, to } -> { ok }. BOTH ends are authorized: renaming
// is a write to the destination as much as to the source.
void handleFsRename(const Responder& rsp, const json& params) {
    if (!writesPermitted(rsp, "fs.rename")) return;
    std::string from, to;
    if (!reqStr(rsp, params, "from", "fs.rename", from)) return;
    if (!reqStr(rsp, params, "to", "fs.rename", to)) return;
    int code = 0;
    std::string err;
    auto canonFrom = resolveAndAuthorize(from, code, err);
    if (!canonFrom) { rsp.error(code, err); return; }
    auto canonTo = resolveAndAuthorizeForCreate(to, code, err);
    if (!canonTo) { rsp.error(code, err); return; }
    std::error_code ec;
    std::filesystem::rename(*canonFrom, *canonTo, ec);
    if (ec) {
        rsp.error(kInternal, "could not rename '" + *canonFrom + "' to '" +
                                 *canonTo + "': " + ec.message());
        return;
    }
    fsBarrier();
    rsp.result(json{{"ok", true}});
}

// fs.copy { from, to, overwrite? } -> { ok }
void handleFsCopy(const Responder& rsp, const json& params) {
    if (!writesPermitted(rsp, "fs.copy")) return;
    std::string from, to;
    if (!reqStr(rsp, params, "from", "fs.copy", from)) return;
    if (!reqStr(rsp, params, "to", "fs.copy", to)) return;
    int code = 0;
    std::string err;
    auto canonFrom = resolveAndAuthorize(from, code, err);
    if (!canonFrom) { rsp.error(code, err); return; }
    auto canonTo = resolveAndAuthorizeForCreate(to, code, err);
    if (!canonTo) { rsp.error(code, err); return; }
    std::error_code ec;
    auto options = params.value("overwrite", false)
                       ? std::filesystem::copy_options::overwrite_existing
                       : std::filesystem::copy_options::none;
    if (std::filesystem::is_directory(*canonFrom))
        options |= std::filesystem::copy_options::recursive;
    std::filesystem::copy(*canonFrom, *canonTo, options, ec);
    if (ec) {
        rsp.error(kInternal, "could not copy '" + *canonFrom + "' to '" +
                                 *canonTo + "': " + ec.message());
        return;
    }
    fsBarrier();
    rsp.result(json{{"ok", true}});
}

// fs.chmod { path, mode } -> { ok }
void handleFsChmod(const Responder& rsp, const json& params) {
    if (!writesPermitted(rsp, "fs.chmod")) return;
    std::string path;
    if (!reqStr(rsp, params, "path", "fs.chmod", path)) return;
    auto it = params.find("mode");
    if (it == params.end() || !it->is_number_integer()) {
        rsp.error(kInvalidRequest, "fs.chmod requires int param 'mode'");
        return;
    }
    int code = 0;
    std::string err;
    auto canon = resolveAndAuthorize(path, code, err);
    if (!canon) { rsp.error(code, err); return; }
    if (::chmod(canon->c_str(),
                static_cast<mode_t>(it->get<int>() & 07777)) != 0) {
        rsp.error(kInternal, "could not chmod '" + *canon + "': " +
                                 std::strerror(errno));
        return;
    }
    fsBarrier();
    rsp.result(json{{"ok", true}});
}

// ---- LSP session manager (grc_lsp_client_*) --------------------------
//
// Mirrors the Mac's CoreLSPManager: one language-server client per
// (workspace, language), created+started lazily and reused for the
// connection's lifetime (servers are expensive to spawn). Core's
// LSPClient is one-in-flight-per-session, so each client is serialized
// behind its own mutex; distinct clients run in parallel. The SQLite
// LSP cache is deliberately NOT attached here -- decisions doc C8.3 /
// Phase 5 supersede it with a Mac-side RAM LRU, so wiring the
// soon-to-be-removed grc_cache_* path into the agent would be throwaway
// (correctness is unaffected; the cache is a pure perf layer).

struct LspSession {
    GRCLSPClient* client = nullptr;
    std::mutex mu;                             // one in-flight req / session
    struct Doc { int32_t version; std::string content; };
    std::map<std::string, Doc> docs;           // file_uri -> last one sent
};

std::mutex g_lspMu;
std::map<std::string, std::unique_ptr<LspSession>> g_lspSessions;

// Get-or-create a started client. nullptr + errMsg on failure (the
// caller maps it to an LSP_FAILED rpc error). Element pointers from a
// node-based std::map are stable, so returning the raw pointer while
// other sessions are inserted is safe.
const char* grcErrName(GRCError e) {
    switch (e) {
        case GRC_SUCCESS: return "SUCCESS";
        case GRC_ERROR_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
        case GRC_ERROR_NO_LANGUAGE_SERVER: return "NO_LANGUAGE_SERVER";
        case GRC_ERROR_CONNECTION_FAILED: return "CONNECTION_FAILED";
        case GRC_ERROR_TIMEOUT: return "TIMEOUT";
        case GRC_ERROR_LSP_ERROR: return "LSP_ERROR";
        case GRC_ERROR_NOT_INITIALIZED: return "NOT_INITIALIZED";
        case GRC_ERROR_ALLOCATION_FAILED: return "ALLOCATION_FAILED";
        case GRC_ERROR_DATABASE_ERROR: return "DATABASE_ERROR";
        default: return "UNKNOWN";
    }
}

// What to install on this host when no server binary can be found for
// `lang`. Rides in the RPC error and the text-fallback note so the
// client can show it verbatim.
std::string lspInstallHint(int32_t lang) {
    switch (static_cast<GRCLanguage>(lang)) {
    case GRC_LANG_SWIFT:
        return "install a Swift toolchain on this host (https://www.swift.org/install/ or swiftly) "
               "so that `sourcekit-lsp` is on the PATH of the shell that starts the agent (the "
               "login shell over ssh), then Reconnect";
    case GRC_LANG_CPP:
    case GRC_LANG_C:
        return "install clangd (e.g. `apt install clangd`) and make sure the project has a "
               "compile_commands.json (CMake: -DCMAKE_EXPORT_COMPILE_COMMANDS=ON)";
    case GRC_LANG_RUST:
        return "install rust-analyzer (`rustup component add rust-analyzer`)";
    case GRC_LANG_PYTHON:
        return "install python-lsp-server (`pip install python-lsp-server`)";
    case GRC_LANG_GO:
        return "install gopls (`go install golang.org/x/tools/gopls@latest`)";
    case GRC_LANG_JAVASCRIPT:
    case GRC_LANG_TYPESCRIPT:
        return "install typescript-language-server (`npm install -g typescript typescript-language-server`)";
    case GRC_LANG_JAVA:
        return "install the Eclipse JDT language server so that `jdtls` is on the PATH "
               "(https://github.com/eclipse-jdtls/eclipse.jdt.ls; `brew install jdtls`), and the "
               "Java it needs (21 or newer for current releases)";
    case GRC_LANG_KOTLIN:
        return "install a Kotlin language server so that `kotlin-language-server` "
               "(https://github.com/fwcd/kotlin-language-server; `brew install kotlin-language-server`) "
               "or JetBrains' `kotlin-lsp` is on the PATH, and a JDK";
    case GRC_LANG_RUBY:
        return "install a Ruby language server so that `ruby-lsp` (`gem install ruby-lsp`) or "
               "`solargraph` (`gem install solargraph`) is on the PATH";
    case GRC_LANG_HASKELL:
        return "install haskell-language-server with ghcup (`ghcup install hls`; "
               "https://www.haskell.org/ghcup/) so that `haskell-language-server-wrapper` is on the "
               "PATH or in ~/.ghcup/bin, with the GHC the project builds with";
    default:
        return "no language server is configured for this language";
    }
}

// The server command for `lang` in `workspace`, after the lsp-server /
// lsp-args settings (grc_language_server_command_json).
struct LspCommand {
    bool known = false;                  // a server exists for the language
    std::vector<std::string> command;    // executable, then lsp-server's words
    std::vector<std::string> extraArgs;  // lsp-args, after the built-in flags
    std::string commandOrigin;           // "" = the built-in server
    std::string error;                   // a configured command cannot run

    std::string display() const {
        std::string out;
        for (const auto& w : command) out += (out.empty() ? "" : " ") + w;
        return out;
    }
};

LspCommand lspCommandFor(int32_t lang, const std::string& workspace) {
    LspCommand c;
    char* raw = grc_language_server_command_json(static_cast<GRCLanguage>(lang),
                                                 workspace.c_str());
    if (raw == nullptr) return c;
    const json j = json::parse(raw, nullptr, false);
    grc_free_string(raw);
    c.known = true;
    if (j.is_discarded()) { c.error = "unreadable server command"; return c; }
    if (j.contains("error")) { c.error = j["error"].get<std::string>(); return c; }
    c.command = j.value("command", std::vector<std::string>{});
    c.extraArgs = j.value("extraArgs", std::vector<std::string>{});
    if (auto s = j.find("settings"); s != j.end() && (*s)["commandOrigin"].is_string())
        c.commandOrigin = (*s)["commandOrigin"].get<std::string>();
    return c;
}

json lspSettingsJson() {
    char* raw = grc_lsp_settings_json();
    json j = raw != nullptr ? json::parse(raw, nullptr, false) : json::array();
    if (raw != nullptr) grc_free_string(raw);
    return j.is_discarded() ? json::array() : j;
}

// What to do when the server for `lang` is missing or will not start:
// install it, or, when an lsp-server setting chose it, check that.
std::string lspFixHint(int32_t lang, const LspCommand& cmd) {
    if (!cmd.commandOrigin.empty())
        return "check the lsp-server setting at " + cmd.commandOrigin + " (it runs `" +
               cmd.display() + "')";
    return lspInstallHint(lang);
}

LspSession* lspSessionFor(const std::string& workspace, int32_t lang,
                          std::string& errMsg) {
    const std::string key = workspace + "\x1f" + std::to_string(lang);
    std::lock_guard<std::mutex> g(g_lspMu);
    auto it = g_lspSessions.find(key);
    if (it != g_lspSessions.end()) {
        LspSession* dead = it->second.get();
        if (grc_lsp_client_is_ready(dead->client)) return dead;
        // The server exited. Start another in the same session (other
        // lanes may hold the pointer); its requests have already failed,
        // so this lock is not a wait. Destroying first frees what the
        // old one held, such as a Java data directory.
        std::lock_guard<std::mutex> sg(dead->mu);
        if (logOn(LogLevel::Warn) && dead->client != nullptr)
            logWrite(LogLevel::Warn, "lsp server exited, restarting lang=" +
                     std::to_string(lang) + " ws='" + workspace + "'");
        grc_lsp_client_destroy(dead->client);
        dead->client = nullptr;
        dead->docs.clear();
    }

    // Resolve the server command up front: it is the single most
    // useful datum when "why did LSP fail?" -- include it both in the
    // surfaced RPC error (never hide errors) and the log. A configured
    // command that cannot run fails here, naming its setting; there is
    // no fallback to the built-in server.
    const LspCommand cmd = lspCommandFor(lang, workspace);
    if (!cmd.error.empty()) {
        errMsg = "language server not started (lang=" + std::to_string(lang) +
                 " ws='" + workspace + "'): " + cmd.error;
        if (logOn(LogLevel::Error))
            logWrite(LogLevel::Error, "lsp session create FAILED " + errMsg);
        return nullptr;
    }
    const std::string serverPath = cmd.known ? cmd.display() : "<none configured>";

    GRCError err = GRC_SUCCESS;
    GRCLSPClient* client = grc_lsp_client_create(
        workspace.c_str(), static_cast<GRCLanguage>(lang), &err);
    if (client == nullptr || err != GRC_SUCCESS) {
        if (client != nullptr) grc_lsp_client_destroy(client);
        errMsg = "could not create language server (lang=" +
                 std::to_string(lang) + " server='" + serverPath +
                 "' ws='" + workspace + "'): " + grcErrName(err) +
                 " -- to fix: " + lspFixHint(lang, cmd);
        if (logOn(LogLevel::Error))
            logWrite(LogLevel::Error, "lsp session create FAILED " + errMsg);
        return nullptr;
    }
    GRCError serr = grc_lsp_client_start(client);
    if (serr != GRC_SUCCESS) {
        grc_lsp_client_destroy(client);
        errMsg = "language server failed to start (lang=" +
                 std::to_string(lang) + " server='" + serverPath +
                 "' ws='" + workspace + "'): " + grcErrName(serr) +
                 " -- to fix: " + lspFixHint(lang, cmd);
        if (logOn(LogLevel::Error))
            logWrite(LogLevel::Error, "lsp session start FAILED " + errMsg);
        return nullptr;
    }
    auto& slot = g_lspSessions[key];
    if (!slot) slot = std::make_unique<LspSession>();
    LspSession* ptr = slot.get();
    {
        std::lock_guard<std::mutex> sg(ptr->mu);
        ptr->client = client;
    }
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "lsp session ready lang=" +
                 std::to_string(lang) + " server='" + serverPath +
                 "' ws='" + workspace + "'");
    return ptr;
}

// Sync a document into the server (did_open first time, else
// did_change). Caller holds session->mu.
void lspSyncDoc(LspSession* s, const std::string& uri,
                const std::string& languageId, const std::string& content) {
    auto it = s->docs.find(uri);
    if (it == s->docs.end()) {
        s->docs[uri] = {1, content};
        grc_lsp_client_did_open(s->client, uri.c_str(), languageId.c_str(),
                                1, content.c_str());
    } else if (it->second.content != content) {
        // Only a real edit: every query carries the file, and a server
        // reparses on each change (jdtls also drops Javadoc from hovers).
        it->second.content = content;
        grc_lsp_client_did_change(s->client, uri.c_str(), ++it->second.version, content.c_str());
    }
}

// ---- GRC -> JSON (mirrors the Mac's Core* struct fields) -------------

json jPos(const GRCPosition& p) {
    return json{{"line", p.line}, {"character", p.character}};
}
json jRange(const GRCRange& r) {
    return json{{"start", jPos(r.start)}, {"end", jPos(r.end)}};
}
json jLoc(const GRCLocation& l) {
    return json{{"uri", std::string(l.uri != nullptr ? l.uri : "")},
                {"range", jRange(l.range)}};
}
json jDocSym(const GRCDocumentSymbol& s) {
    json children = json::array();
    for (int32_t i = 0; s.children != nullptr && i < s.children_count; ++i)
        children.push_back(jDocSym(s.children[i]));
    return json{{"name", std::string(s.name != nullptr ? s.name : "")},
                {"detail", s.detail != nullptr ? json(std::string(s.detail))
                                               : json(nullptr)},
                {"kind", static_cast<int>(s.kind)},
                {"range", jRange(s.range)},
                {"selectionRange", jRange(s.selection_range)},
                {"children", children}};
}

// Common request params shared by the file-scoped LSP methods.
bool lspCommon(const Responder& rsp, const json& p, const char* method,
               std::string& ws, int32_t& lang, std::string& uri,
               std::string& langId, std::string& content) {
    std::string filePath;
    if (!reqStr(rsp, p, "workspacePath", method, ws)) return false;
    auto lit = p.find("language");
    if (lit == p.end() || !lit->is_number_integer()) {
        rsp.error(kInvalidRequest,
                  std::string(method) + " requires int param 'language'");
        return false;
    }
    lang = lit->get<int32_t>();
    if (!reqStr(rsp, p, "filePath", method, filePath)) return false;
    if (!reqStr(rsp, p, "fileContent", method, content)) return false;
    // A clone-relative path is joined onto the workspace: "file://Sources/x"
    // is a URI outside every workspace and sourcekit-lsp answers it with
    // single-file fallback settings (nothing cross-file), silently.
    if (!filePath.empty() && filePath[0] != '/') {
        std::string base = ws;
        while (base.size() > 1 && base.back() == '/') base.pop_back();
        filePath = base + "/" + filePath;
    }
    uri = "file://" + filePath;
    const char* lid = grc_language_id(static_cast<GRCLanguage>(lang));
    langId = lid != nullptr ? lid : "plaintext";
    return true;
}

bool lspPos(const Responder& rsp, const json& p, const char* method,
            GRCPosition& pos) {
    auto l = p.find("line");
    auto c = p.find("character");
    if (l == p.end() || !l->is_number_integer() ||
        c == p.end() || !c->is_number_integer()) {
        rsp.error(kInvalidRequest,
                  std::string(method) + " requires int 'line' and 'character'");
        return false;
    }
    pos.line = l->get<int32_t>();
    pos.character = c->get<int32_t>();
    return true;
}

// lsp.workspaceInfo { workspacePath, language } -> the core's
// WorkspaceInfo JSON: compileCommandsDir / indexStorePath / source /
// crossFileCapable / notes. Starts the server for the workspace if it
// is not running yet (that is where discovery happens), so a client
// can ask "why is this thin?" and show the notes.
void handleLspWorkspaceInfo(const Responder& rsp, const json& p) {
    std::string ws;
    if (!reqStr(rsp, p, "workspacePath", "lsp.workspaceInfo", ws)) return;
    auto lit = p.find("language");
    if (lit == p.end() || !lit->is_number_integer()) {
        rsp.error(kInvalidRequest, "lsp.workspaceInfo requires int param 'language'");
        return;
    }
    std::string err;
    LspSession* s = lspSessionFor(ws, lit->get<int32_t>(), err);
    if (s == nullptr) { rsp.error(kLspFailed, err); return; }
    std::lock_guard<std::mutex> g(s->mu);
    char* raw = grc_lsp_client_workspace_info_json(s->client);
    json info = json::object();
    if (raw != nullptr) {
        info = json::parse(raw, nullptr, false);
        if (info.is_discarded()) info = json::object();
        grc_free_string(raw);
    }
    rsp.result(info);
}

// lsp.gotoDefinition / lsp.findReferences -> { locations: [...] }
void handleLspLocations(const Responder& rsp, const json& p,
                        const char* method, bool references) {
    std::string ws, uri, langId, content;
    int32_t lang;
    if (!lspCommon(rsp, p, method, ws, lang, uri, langId, content)) return;
    GRCPosition pos{};
    if (!lspPos(rsp, p, method, pos)) return;
    bool incl = true;
    if (auto i = p.find("includeDeclaration"); i != p.end() && i->is_boolean())
        incl = i->get<bool>();
    // Text-search fallback: when no server can be started, or the server
    // answers empty, scan the workspace for declaration-shaped lines
    // (definitions) / whole-word occurrences (references) of the symbol
    // under the cursor. The result says so (`source: "text"` + `note`),
    // so the client labels it; the reason is never hidden.
    std::string source = "server";
    std::string note;
    GRCLocationArray out{};
    auto textFallback = [&](const std::string& why) -> bool {
        GRCError te = references
            ? grc_lsp_text_references(ws.c_str(), static_cast<GRCLanguage>(lang), uri.c_str(),
                                      content.c_str(), pos, incl, &out)
            : grc_lsp_text_definitions(ws.c_str(), static_cast<GRCLanguage>(lang), uri.c_str(),
                                       content.c_str(), pos, &out);
        if (te != GRC_SUCCESS) {
            rsp.error(kLspFailed, std::string(method) + " text fallback failed (grc error " +
                                      std::to_string(static_cast<int>(te)) + "); " + why);
            return false;
        }
        source = "text";
        note = why;
        if (logOn(LogLevel::Info))
            logWrite(LogLevel::Info, std::string(method) + " -> text search (" +
                     std::to_string(out.count) + " hits): " + why);
        return true;
    };
    std::string err;
    LspSession* s = lspSessionFor(ws, lang, err);
    if (s == nullptr) {
        if (!textFallback("no language server: " + err)) return;
    } else {
        std::lock_guard<std::mutex> g(s->mu);
        lspSyncDoc(s, uri, langId, content);
        GRCError e;
        if (references) {
            e = grc_lsp_client_find_references(s->client, uri.c_str(), pos, incl, &out);
        } else {
            e = grc_lsp_client_goto_definition(s->client, uri.c_str(), pos, &out);
        }
        if (e != GRC_SUCCESS) {
            rsp.error(kLspFailed, std::string(method) + " failed (grc error " +
                                      std::to_string(static_cast<int>(e)) + ")");
            return;
        }
        // find-references answering only the declaration is "nothing"
        // for the user's purposes, the same rule the warm-up retry uses.
        const bool empty = references && incl ? out.count <= 1 : out.count == 0;
        if (empty) {
            const bool stillBusy = grc_lsp_client_gave_up_warming(s->client);
            grc_free_locations(&out);
            out = GRCLocationArray{};
            const std::string why = stillBusy
                ? "the language server was still preparing its index (build/indexing activity "
                  "continued past the wait limit); results are a text search meanwhile"
                : "the language server answered nothing for this symbol; results are a text search";
            if (!textFallback(why)) return;
        }
    }
    json arr = json::array();
    for (int32_t i = 0; out.locations != nullptr && i < out.count; ++i)
        arr.push_back(jLoc(out.locations[i]));
    grc_free_locations(&out);
    json result{{"locations", arr}, {"source", source}};
    if (!note.empty()) result["note"] = note;
    rsp.result(result);
}

void handleLspHover(const Responder& rsp, const json& p) {
    std::string ws, uri, langId, content;
    int32_t lang;
    if (!lspCommon(rsp, p, "lsp.hover", ws, lang, uri, langId, content)) return;
    GRCPosition pos{};
    if (!lspPos(rsp, p, "lsp.hover", pos)) return;
    std::string err;
    LspSession* s = lspSessionFor(ws, lang, err);
    if (s == nullptr) { rsp.error(kLspFailed, err); return; }
    std::lock_guard<std::mutex> g(s->mu);
    lspSyncDoc(s, uri, langId, content);
    GRCHover h{};
    GRCError e = grc_lsp_client_hover(s->client, uri.c_str(), pos, &h);
    if (e != GRC_SUCCESS) {
        rsp.error(kLspFailed, "lsp.hover failed (grc error " +
                                  std::to_string(static_cast<int>(e)) + ")");
        return;
    }
    json hov;
    if (h.contents == nullptr || *h.contents == '\0') {
        hov = json(nullptr);  // no hover -> null (Mac maps to nil)
    } else {
        hov = json{{"contents", std::string(h.contents)},
                   {"hasRange", h.has_range},
                   {"range", h.has_range ? jRange(h.range) : json(nullptr)}};
    }
    grc_free_hover(&h);
    rsp.result(json{{"hover", hov}});
}

void handleLspDocumentSymbols(const Responder& rsp, const json& p) {
    std::string ws, uri, langId, content;
    int32_t lang;
    if (!lspCommon(rsp, p, "lsp.documentSymbols", ws, lang, uri, langId,
                   content))
        return;
    std::string err;
    LspSession* s = lspSessionFor(ws, lang, err);
    if (s == nullptr) { rsp.error(kLspFailed, err); return; }
    std::lock_guard<std::mutex> g(s->mu);
    lspSyncDoc(s, uri, langId, content);
    GRCDocumentSymbolArray out{};
    GRCError e = grc_lsp_client_document_symbols(s->client, uri.c_str(), &out);
    if (e != GRC_SUCCESS) {
        rsp.error(kLspFailed, "lsp.documentSymbols failed (grc error " +
                                  std::to_string(static_cast<int>(e)) + ")");
        return;
    }
    json arr = json::array();
    for (int32_t i = 0; out.symbols != nullptr && i < out.count; ++i)
        arr.push_back(jDocSym(out.symbols[i]));
    grc_free_document_symbols(&out);
    rsp.result(json{{"symbols", arr}});
}

void handleLspWorkspaceSymbols(const Responder& rsp, const json& p) {
    std::string ws, query;
    if (!reqStr(rsp, p, "workspacePath", "lsp.workspaceSymbols", ws)) return;
    if (!reqStr(rsp, p, "query", "lsp.workspaceSymbols", query)) return;
    auto lit = p.find("language");
    if (lit == p.end() || !lit->is_number_integer()) {
        rsp.error(kInvalidRequest,
                  "lsp.workspaceSymbols requires int param 'language'");
        return;
    }
    int32_t lang = lit->get<int32_t>();
    std::string err;
    LspSession* s = lspSessionFor(ws, lang, err);
    if (s == nullptr) { rsp.error(kLspFailed, err); return; }
    std::lock_guard<std::mutex> g(s->mu);
    GRCSymbolInformationArray out{};
    GRCError e =
        grc_lsp_client_workspace_symbols(s->client, query.c_str(), &out);
    if (e != GRC_SUCCESS) {
        rsp.error(kLspFailed, "lsp.workspaceSymbols failed (grc error " +
                                  std::to_string(static_cast<int>(e)) + ")");
        return;
    }
    json arr = json::array();
    for (int32_t i = 0; out.symbols != nullptr && i < out.count; ++i) {
        const GRCSymbolInformation& si = out.symbols[i];
        arr.push_back(
            {{"name", std::string(si.name != nullptr ? si.name : "")},
             {"kind", static_cast<int>(si.kind)},
             {"location", jLoc(si.location)},
             {"containerName", si.container_name != nullptr
                                   ? json(std::string(si.container_name))
                                   : json(nullptr)}});
    }
    grc_free_symbol_information(&out);
    rsp.result(json{{"symbols", arr}});
}

void handleLspFoldingRange(const Responder& rsp, const json& p) {
    std::string ws, uri, langId, content;
    int32_t lang;
    if (!lspCommon(rsp, p, "lsp.foldingRange", ws, lang, uri, langId, content))
        return;
    std::string err;
    LspSession* s = lspSessionFor(ws, lang, err);
    if (s == nullptr) { rsp.error(kLspFailed, err); return; }
    std::lock_guard<std::mutex> g(s->mu);
    lspSyncDoc(s, uri, langId, content);
    GRCFoldingRangeArray out{};
    GRCError e = grc_lsp_client_folding_range(s->client, uri.c_str(), &out);
    if (e != GRC_SUCCESS) {
        rsp.error(kLspFailed, "lsp.foldingRange failed (grc error " +
                                  std::to_string(static_cast<int>(e)) + ")");
        return;
    }
    json arr = json::array();
    for (int32_t i = 0; out.ranges != nullptr && i < out.count; ++i) {
        const GRCFoldingRange& fr = out.ranges[i];
        arr.push_back({{"startLine", fr.start_line},
                       {"endLine", fr.end_line},
                       {"hasKind", fr.has_kind},
                       {"kind", static_cast<int>(fr.kind)}});
    }
    grc_free_folding_ranges(&out);
    rsp.result(json{{"ranges", arr}});
}

// ---- LSP tunnel (Phase 6 envelope) ------------------------------------
//
// Raw LSP passthrough. `lsp.tunnelOpen` spawns the language server for
// a (workspacePath, language) with cwd = workspacePath; after that the
// agent is a dumb byte pipe. `lsp.tunnelSend` notifications carry
// base64 client->server bytes; the agent emits `lsp.tunnelRecv`
// notifications (base64, <= 32 KiB per frame) for server->client bytes
// and `lsp.tunnelClosed` when the server exits. The agent does NOT
// parse or reframe LSP messages -- framing is the endpoints' contract
// -- which is what lets a real LSP client (eglot, the Mac's LSPClient)
// speak its native protocol through the multiplexed channel, with the
// server running next to the code.
//
// Byte ORDER is guaranteed by construction: sends are enqueued by the
// single reader thread in arrival order and drained by one
// stdin-writer thread per tunnel; receives are produced by one
// stdout-reader thread per tunnel and serialized by the single frame
// writer. Back-pressure is end-to-end and bounded on both directions:
// the stdout reader stops pulling from the server while the frame
// writer is behind (kTunnelWriterHighWater), which backs up into the
// server's stdout pipe; the outbound queue blocks the agent's reader
// thread past kTunnelOutqMax (the client's own send discipline is the
// real bound there).
//
// This intentionally coexists with the request-level lsp.* methods:
// those serve clients that want six canned queries with agent-side
// sessions; the tunnel serves clients that already speak LSP.

constexpr size_t kTunnelChunk = 32 * 1024;
constexpr size_t kTunnelWriterHighWater = 4 * 1024 * 1024;
constexpr size_t kTunnelOutqMax = 8 * 1024 * 1024;

struct Tunnel {
    std::string id;
    pid_t pid = -1;
    int stdinFd = -1;
    int stdoutFd = -1;
    std::thread stdinWriter;
    std::thread stdoutReader;
    std::atomic<bool> closing{false};
    std::atomic<bool> reaped{false};       // waitpid done (pid invalid)
    std::atomic<bool> stdinDone{false};
    std::atomic<bool> stdoutDone{false};
    // Outbound (client -> server) byte queue, reader-thread order.
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::string> outq;
    size_t outqBytes = 0;
    // Set by lsp.tunnelSend{eof}: close the process's stdin once what
    // is queued has been written. A language server never needs it; a
    // `git apply` reading a patch does not finish without it.
    std::atomic<bool> eof{false};
    std::atomic<bool> stdinGone{false};  // process exited / closed its stdin
    // A process started by git.spawn rather than lsp.tunnelOpen: it
    // leads its own process group (so a signal can be aimed at the
    // editor it started, and at nothing else), and it is forgotten
    // when it exits rather than when the client closes it.
    bool isGit = false;
    std::shared_ptr<void> keepAlive;       // e.g. its credential broker
};

std::mutex g_tunMu;
std::map<std::string, std::shared_ptr<Tunnel>> g_tunnels;
// Closed tunnels whose threads have not been joined yet. Joined
// opportunistically once both threads flag done, and exhaustively at
// shutdown (after SIGKILL guarantees prompt thread exit).
std::vector<std::shared_ptr<Tunnel>> g_tunnelGraveyard;
std::atomic<unsigned long> g_tunSeq{0};

void tunnelStdinLoop(std::shared_ptr<Tunnel> t) {
    while (true) {
        std::string chunk;
        {
            std::unique_lock<std::mutex> l(t->mu);
            t->cv.wait(l, [&] {
                return t->closing.load() || t->eof.load() ||
                       t->stdinGone.load() || !t->outq.empty();
            });
            // closing or end-of-input, drained -- or nobody to write to
            if (t->outq.empty() || t->stdinGone.load()) break;
            chunk = std::move(t->outq.front());
            t->outq.pop_front();
            t->outqBytes -= chunk.size();
        }
        t->cv.notify_all();  // unblock a reader waiting on outqBytes
        size_t off = 0;
        bool failed = false;
        while (off < chunk.size()) {
            ssize_t w = ::write(t->stdinFd, chunk.data() + off,
                                chunk.size() - off);
            if (w <= 0) { failed = true; break; }
            off += static_cast<size_t>(w);
        }
        if (failed) {
            // Its stdin is gone. Whoever is waiting for room in the
            // queue will never get any; let them go.
            t->stdinGone.store(true);
            t->cv.notify_all();
            break;
        }
    }
    ::close(t->stdinFd);
    t->stdinDone.store(true);
}

void tunnelStdoutLoop(std::shared_ptr<Tunnel> t) {
    std::vector<char> buf(kTunnelChunk);
    bool leaderExited = false;
    int leaderStatus = 0;
    while (true) {
        // Back-pressure: don't pull from a chatty server while the
        // transport is behind.
        while (g_writer.queuedBytes() > kTunnelWriterHighWater &&
               !t->closing.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (t->isGit && !leaderExited) {
            // A command is over when IT exits, not when the last
            // process holding its output pipe does. A hook or an
            // editor that leaves something running in the background
            // must not keep the client waiting on a commit that has
            // already been made -- so watch the process as well as
            // the pipe, and once it is gone take only what is already
            // written.
            struct pollfd pf{t->stdoutFd, POLLIN, 0};
            const int ready = ::poll(&pf, 1, 100);
            if (ready < 0 && errno == EINTR) continue;
            // Checked every time round, not only when the pipe is
            // quiet: something chatty left running in the background
            // must not be able to postpone this indefinitely.
            if (::waitpid(t->pid, &leaderStatus, WNOHANG) == t->pid) {
                leaderExited = true;
                // From here the pid may be reused; nothing may signal
                // it on this command's behalf any more.
                t->reaped.store(true);
                ::fcntl(t->stdoutFd, F_SETFL,
                        ::fcntl(t->stdoutFd, F_GETFL) | O_NONBLOCK);
            }
            if (ready == 0) continue;
        }
        ssize_t n = ::read(t->stdoutFd, buf.data(), buf.size());
        if (n <= 0) break;   // EOF -- or, after the leader exited, drained
        std::optional<std::string> packed;
        if (g_deflate.load() && static_cast<size_t>(n) >= kDeflateMinTunnel)
            packed = deflateBytes(buf.data(), static_cast<size_t>(n));
        json note = {{"jsonrpc", "2.0"},
                     {"method", "lsp.tunnelRecv"},
                     {"params",
                      {{"tunnelId", t->id},
                       {"data", base64Encode(
                                    packed ? *packed
                                           : std::string(buf.data(),
                                                         static_cast<size_t>(n)))}}}};
        if (packed) note["params"]["z"] = true;
        g_writer.enqueue(Lane::Interactive, dumpSafe(note));
    }
    ::close(t->stdoutFd);
    int status = leaderStatus;
    int exitCode = -1;
    std::string reason = "exit";
    if (leaderExited || ::waitpid(t->pid, &status, 0) == t->pid) {
        if (WIFEXITED(status)) {
            exitCode = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            exitCode = 128 + WTERMSIG(status);
            reason = "signal " + std::to_string(WTERMSIG(status));
        }
    }
    t->reaped.store(true);
    // The process is gone: nothing more will be written to it. Release
    // the stdin thread (otherwise it waits forever for input that has
    // nowhere to go, and this tunnel is never freed) and anyone blocked
    // in tunnelSend waiting for room in its queue -- that is the
    // connection's reader thread, and it would never come back.
    // (Not `closing`: that would make a send racing with this exit
    // answer "unknown tunnel" ahead of the real exit status below.)
    t->stdinGone.store(true);
    t->cv.notify_all();
    if (t->isGit) {
        // Whatever the command did to the repository is announced
        // before its exit is: the client's next move is a refresh.
        fsBarrier();
        // Nobody closes a finished command; forget it here.
        std::lock_guard<std::mutex> g(g_tunMu);
        auto it = g_tunnels.find(t->id);
        if (it != g_tunnels.end()) {
            g_tunnelGraveyard.push_back(it->second);
            g_tunnels.erase(it);
        }
    }
    json note = {{"jsonrpc", "2.0"},
                 {"method", "lsp.tunnelClosed"},
                 {"params", {{"tunnelId", t->id},
                             {"exitCode", exitCode},
                             {"reason", reason}}}};
    g_writer.enqueue(Lane::Interactive, dumpSafe(note));
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "lsp.tunnelClosed id=" + t->id +
                 " exit=" + std::to_string(exitCode));
    t->stdoutDone.store(true);
}

// Join and drop graveyard tunnels whose threads have both finished.
// Caller holds g_tunMu.
void reapTunnelGraveyardLocked() {
    auto it = g_tunnelGraveyard.begin();
    while (it != g_tunnelGraveyard.end()) {
        auto& t = *it;
        if (t->stdinDone.load() && t->stdoutDone.load()) {
            if (t->stdinWriter.joinable()) t->stdinWriter.join();
            if (t->stdoutReader.joinable()) t->stdoutReader.join();
            it = g_tunnelGraveyard.erase(it);
        } else {
            ++it;
        }
    }
}

// lsp.tunnelOpen { workspacePath, language } -> { tunnelId, serverPath }
void handleTunnelOpen(const Responder& rsp, const json& p) {
    std::string ws;
    if (!reqStr(rsp, p, "workspacePath", "lsp.tunnelOpen", ws)) return;
    auto lit = p.find("language");
    if (lit == p.end() || !lit->is_number_integer()) {
        rsp.error(kInvalidRequest,
                  "lsp.tunnelOpen requires int param 'language'");
        return;
    }
    const int32_t lang = lit->get<int32_t>();
    const LspCommand cmd = lspCommandFor(lang, ws);
    if (!cmd.known) {
        rsp.error(kLspFailed,
                  "no language server known for language " +
                      std::to_string(lang));
        return;
    }
    if (!cmd.error.empty()) {
        rsp.error(kLspFailed, cmd.error);
        return;
    }
    std::string serverPath = cmd.command.front();
    // The built-in lookup returns an absolute path when the binary was
    // actually found, and the bare name as a last resort. Only an
    // executable absolute path is spawnable.
    if (serverPath.find('/') == std::string::npos ||
        ::access(serverPath.c_str(), X_OK) != 0) {
        rsp.error(kLspFailed,
                  "language server not installed: " + serverPath + " -- to fix: " +
                      lspFixHint(lang, cmd));
        return;
    }
    // lsp-server's own words, the built-in flags, then lsp-args.
    std::vector<std::string> args(cmd.command.begin() + 1, cmd.command.end());
    int dataDirLock = -1;
    if (char* raw = grc_language_server_args_json(static_cast<GRCLanguage>(lang), ws.c_str(),
                                                  &dataDirLock)) {
        for (auto& a : json::parse(raw).get<std::vector<std::string>>()) args.push_back(a);
        grc_free_string(raw);
    }
    for (const auto& a : cmd.extraArgs) args.push_back(a);

    // in[1] -> parent writes; out[0] -> parent reads. All parent-held
    // ends are CLOEXEC immediately so concurrently forked children
    // (git, askpass) can't hold a tunnel pipe open past our close.
    int inPipe[2] = {-1, -1}, outPipe[2] = {-1, -1};
    if (cloexecPipe(inPipe) != 0 || cloexecPipe(outPipe) != 0) {
        if (dataDirLock >= 0) ::close(dataDirLock);
        rsp.error(kInternal, "pipe() failed: " +
                                 std::string(std::strerror(errno)));
        return;
    }
    for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1]})
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);

    pid_t pid = ::fork();
    if (pid < 0) {
        for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1]})
            ::close(fd);
        if (dataDirLock >= 0) ::close(dataDirLock);
        rsp.error(kInternal, "fork() failed: " +
                                 std::string(std::strerror(errno)));
        return;
    }
    if (pid == 0) {
        // Child: stdio onto the pipes (dup2 clears CLOEXEC), stderr
        // inherited (surfaces in the transport's stderr channel), cwd
        // at the workspace.
        ::dup2(inPipe[0], STDIN_FILENO);
        ::dup2(outPipe[1], STDOUT_FILENO);
        if (::chdir(ws.c_str()) != 0) _exit(126);
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(serverPath.c_str()));
        for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execv(serverPath.c_str(), argv.data());
        _exit(127);
    }
    if (dataDirLock >= 0) ::close(dataDirLock);  // the server has it now
    ::close(inPipe[0]);
    ::close(outPipe[1]);

    const std::string id = "t-" + std::to_string(g_tunSeq.fetch_add(1) + 1);
    auto t = std::make_shared<Tunnel>();
    t->id = id;
    t->pid = pid;
    t->stdinFd = inPipe[1];
    t->stdoutFd = outPipe[0];
    t->stdinWriter = std::thread(tunnelStdinLoop, t);
    t->stdoutReader = std::thread(tunnelStdoutLoop, t);
    {
        std::lock_guard<std::mutex> g(g_tunMu);
        g_tunnels.emplace(id, t);
        reapTunnelGraveyardLocked();
    }
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "lsp.tunnelOpen id=" + id + " server='" +
                 serverPath + "' ws='" + ws + "' pid=" +
                 std::to_string(pid));
    rsp.result(json{{"tunnelId", id}, {"serverPath", serverPath}});
}

// Client -> server bytes. Notification, handled on the reader thread:
// arrival order IS the byte order. Unknown/closed tunnel -> the frame
// is dropped and a lsp.tunnelClosed notification (re-)tells the client.
void tunnelSend(const json& p) {
    auto idIt = p.find("tunnelId");
    auto dIt = p.find("data");
    const bool eof = p.value("eof", false);
    if (idIt == p.end() || !idIt->is_string()) return;
    if (!eof && (dIt == p.end() || !dIt->is_string())) return;
    const std::string id = idIt->get<std::string>();
    std::shared_ptr<Tunnel> t;
    {
        std::lock_guard<std::mutex> g(g_tunMu);
        auto it = g_tunnels.find(id);
        if (it != g_tunnels.end()) t = it->second;
    }
    if (!t || t->closing.load()) {
        json note = {{"jsonrpc", "2.0"},
                     {"method", "lsp.tunnelClosed"},
                     {"params", {{"tunnelId", id},
                                 {"exitCode", nullptr},
                                 {"reason", "unknown tunnel"}}}};
        g_writer.enqueue(Lane::Interactive, dumpSafe(note));
        return;
    }
    std::optional<std::string> bytes = std::string();
    if (dIt != p.end() && dIt->is_string())
        bytes = base64Decode(dIt->get<std::string>());
    if (!bytes) {
        if (logOn(LogLevel::Warn))
            logWrite(LogLevel::Warn,
                     "lsp.tunnelSend id=" + id + " invalid base64; dropped");
        return;
    }
    if (bytes->empty()) {
        if (eof) { t->eof.store(true); t->cv.notify_all(); }
        return;
    }
    {
        std::unique_lock<std::mutex> l(t->mu);
        // Bounded queue. Blocking the reader thread here is deliberate:
        // it back-pressures the whole connection rather than letting a
        // runaway client balloon agent memory.
        t->cv.wait(l, [&] {
            return t->closing.load() || t->stdinGone.load() ||
                   t->outqBytes < kTunnelOutqMax;
        });
        if (t->closing.load() || t->stdinGone.load()) return;
        t->outqBytes += bytes->size();
        t->outq.push_back(std::move(*bytes));
        if (eof) t->eof.store(true);
    }
    t->cv.notify_all();
}

// Shared by the lsp.tunnelClose request and shutdown. SIGTERM +
// stdin-close is the polite path (LSP servers exit on stdin EOF);
// `force` (shutdown) sends SIGKILL so joins are bounded.
void closeTunnel(const std::string& id, bool force) {
    std::shared_ptr<Tunnel> t;
    {
        std::lock_guard<std::mutex> g(g_tunMu);
        auto it = g_tunnels.find(id);
        if (it == g_tunnels.end()) return;
        t = it->second;
        g_tunnels.erase(it);
        g_tunnelGraveyard.push_back(t);
        reapTunnelGraveyardLocked();
    }
    t->closing.store(true);
    t->cv.notify_all();
    // A git process leads a group: its editor, its hooks and its ssh go
    // with it.
    if (!t->reaped.load())
        ::kill(t->isGit ? -t->pid : t->pid, force ? SIGKILL : SIGTERM);
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "lsp.tunnelClose id=" + id +
                 (force ? " (forced)" : ""));
}

// lsp.tunnelClose { tunnelId } -> { ok } (idempotent)
void handleTunnelClose(const Responder& rsp, const json& p) {
    std::string id;
    if (!reqStr(rsp, p, "tunnelId", "lsp.tunnelClose", id)) return;
    closeTunnel(id, false);
    rsp.result(json{{"ok", true}});
}

// Shutdown: SIGKILL every live server so both per-tunnel threads exit
// promptly, then join everything. Runs after the worker pool has
// drained and before the writer stops (the stdout readers enqueue
// their final lsp.tunnelClosed frames).
void shutdownTunnels() {
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> g(g_tunMu);
        for (auto& kv : g_tunnels) ids.push_back(kv.first);
    }
    for (const auto& id : ids) closeTunnel(id, true);
    // Join with g_tunMu RELEASED. A tunnel's reader thread takes that
    // mutex on its way out (it moves its tunnel to the graveyard), so
    // joining it under the lock deadlocked: the agent then never
    // exited after stdin EOF while a git command was still running --
    // a commit waiting on its editor when the client's link dropped
    // was enough to leave an agent behind on the host for good.
    std::vector<std::shared_ptr<Tunnel>> dead;
    {
        std::lock_guard<std::mutex> g(g_tunMu);
        dead = g_tunnelGraveyard;
    }
    for (auto& t : dead) {
        // The whole group for a git command: its editor and hooks hold
        // the output pipe open and would keep the reader waiting.
        if (!t->reaped.load()) ::kill(t->isGit ? -t->pid : t->pid, SIGKILL);
        t->closing.store(true);
        t->cv.notify_all();
        if (t->stdinWriter.joinable()) t->stdinWriter.join();
        if (t->stdoutReader.joinable()) t->stdoutReader.join();
    }
    std::lock_guard<std::mutex> g(g_tunMu);
    g_tunnelGraveyard.clear();
}

// ---- Workspace indexer (grc_indexer_*) -------------------------------
//
// Maps the Mac's BackendIndexer (runAsync + cancel) onto the agent. The
// index is a *durable, agent-side* store (the plan's Cache-Locality
// table puts the indexer/outline/diff caches on the agent for remote --
// distinct from the LSP-query-result cache that Phase 5 moves to a Mac
// RAM LRU, decisions doc C8.3 / 2.9a). So `index.create` opens a
// grc_cache at the Mac-supplied path *on the agent*. `index.run` is
// bulk-lane and blocks its worker for the whole index (bulk cap=2,
// intended), streaming throttled `index.progress` notifications;
// `index.cancel` (notification) flips the flag + grc_indexer_cancel.

struct IndexerEntry {
    GRCIndexer* idx = nullptr;
    GRCLSPCache* cache = nullptr;
    std::atomic<bool> cancelled{false};
};
std::mutex g_idxMu;
std::map<std::string, std::unique_ptr<IndexerEntry>> g_indexers;
std::atomic<unsigned long> g_idxSeq{0};

struct IdxProgressCtx {
    std::string indexerId;
    std::atomic<bool>* cancelled;
    int lastPct = -1;
};

// C progress callback (called from inside grc_indexer_run on the bulk
// worker). Coalesced to <=~101 notifications (per-percent + the last)
// so a huge repo doesn't flood the wire -- the plan's "coalesce
// progress" intent; full back-pressure is a later phase.
bool idxProgressCb(const char* file, int32_t cur, int32_t total,
                   void* ctxv) {
    auto* c = static_cast<IdxProgressCtx*>(ctxv);
    if (c->cancelled->load()) return false;
    const bool last = (total > 0 && cur >= total);
    const int pct = total > 0
        ? static_cast<int>(static_cast<long long>(cur) * 100 / total) : 0;
    if (pct != c->lastPct || last) {
        c->lastPct = pct;
        json note = {{"jsonrpc", "2.0"},
                     {"method", "index.progress"},
                     {"params", {{"indexerId", c->indexerId},
                                 {"filePath", file != nullptr
                                                  ? std::string(file) : ""},
                                 {"current", cur},
                                 {"total", total}}}};
        g_writer.enqueue(Lane::Bulk, dumpSafe(note));
    }
    return !c->cancelled->load();
}

// index.create { workspacePath, language, cacheDBPath } -> { indexerId }
void handleIndexCreate(const Responder& rsp, const json& p) {
    std::string ws, cacheDBPath;
    if (!reqStr(rsp, p, "workspacePath", "index.create", ws)) return;
    if (!reqStr(rsp, p, "cacheDBPath", "index.create", cacheDBPath)) return;
    auto lit = p.find("language");
    if (lit == p.end() || !lit->is_number_integer()) {
        rsp.error(kInvalidRequest,
                  "index.create requires int param 'language'");
        return;
    }
    const int32_t lang = lit->get<int32_t>();
    // Phase 5c: anchor a relative cacheDBPath under the agent's $HOME
    // (the diffcache/clone/fetch resolveRoot convention) so the durable
    // index lives under the agent cache root, persists across
    // reconnects, and never pollutes the remote working tree's .git.
    // Absolute paths pass through unchanged (back-compat). Ensure the
    // parent dir exists so grc_cache_create can open the db.
    cacheDBPath = resolveRoot(cacheDBPath);
    {
        std::error_code mkec;
        std::filesystem::create_directories(
            std::filesystem::path(cacheDBPath).parent_path(), mkec);
    }
    GRCError ce = GRC_SUCCESS;
    GRCLSPCache* cache = grc_cache_create(cacheDBPath.c_str(), &ce);
    if (cache == nullptr || ce != GRC_SUCCESS) {
        rsp.error(kLspFailed, "index cache open failed at '" + cacheDBPath +
                                  "': " + grcErrName(ce));
        return;
    }
    GRCError ie = GRC_SUCCESS;
    GRCIndexer* idx = grc_indexer_create(
        ws.c_str(), static_cast<GRCLanguage>(lang), cache, &ie);
    if (idx == nullptr || ie != GRC_SUCCESS) {
        grc_cache_destroy(cache);
        rsp.error(kLspFailed, "indexer create failed (ws='" + ws +
                                  "' lang=" + std::to_string(lang) + "): " +
                                  grcErrName(ie));
        return;
    }
    const std::string id =
        "idx-" + std::to_string(g_idxSeq.fetch_add(1) + 1);
    auto e = std::make_unique<IndexerEntry>();
    e->idx = idx;
    e->cache = cache;
    {
        std::lock_guard<std::mutex> g(g_idxMu);
        g_indexers.emplace(id, std::move(e));
    }
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "index.create id=" + id + " lang=" +
                 std::to_string(lang) + " ws='" + ws + "' cacheDB='" +
                 cacheDBPath + "'");
    rsp.result(json{{"indexerId", id}});
}

IndexerEntry* indexerById(const std::string& id) {
    std::lock_guard<std::mutex> g(g_idxMu);
    auto it = g_indexers.find(id);
    return it == g_indexers.end() ? nullptr : it->second.get();
}

// index.run { indexerId } -> { filesIndexed, definitionsFound,
//   referencesFound }  (bulk lane; blocks the worker for the index)
void handleIndexRun(const Responder& rsp, const json& p) {
    std::string id;
    if (!reqStr(rsp, p, "indexerId", "index.run", id)) return;
    IndexerEntry* e = indexerById(id);
    if (e == nullptr) {
        rsp.error(kNotFound, "unknown indexerId '" + id + "'");
        return;
    }
    e->cancelled.store(false);
    IdxProgressCtx ctx{id, &e->cancelled, -1};
    int32_t fi = 0, df = 0, rf = 0;
    GRCError re = grc_indexer_run(e->idx, idxProgressCb, &ctx, &fi, &df, &rf);
    if (re != GRC_SUCCESS) {
        rsp.error(kLspFailed, "index.run failed: " + std::string(grcErrName(re)) +
                                  (e->cancelled.load() ? " (cancelled)" : ""));
        return;
    }
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "index.run done id=" + id + " files=" +
                 std::to_string(fi) + " defs=" + std::to_string(df) +
                 " refs=" + std::to_string(rf));
    rsp.result(json{{"filesIndexed", fi},
                    {"definitionsFound", df},
                    {"referencesFound", rf}});
}

// index.destroy { indexerId } -> { ok }  (refused while running, to
// avoid freeing an entry a bulk worker is still inside; the real Mac
// flow only destroys after completion).
void handleIndexDestroy(const Responder& rsp, const json& p) {
    std::string id;
    if (!reqStr(rsp, p, "indexerId", "index.destroy", id)) return;
    std::lock_guard<std::mutex> g(g_idxMu);
    auto it = g_indexers.find(id);
    if (it == g_indexers.end()) {
        rsp.result(json{{"ok", true}});  // already gone: idempotent
        return;
    }
    if (grc_indexer_is_running(it->second->idx)) {
        it->second->cancelled.store(true);
        grc_indexer_cancel(it->second->idx);
        rsp.result(json{{"ok", false}, {"running", true}});
        return;
    }
    grc_indexer_destroy(it->second->idx);
    grc_cache_destroy(it->second->cache);
    g_indexers.erase(it);
    rsp.result(json{{"ok", true}});
}

// ---- HEAD watch (grc_watch_*) ----------------------------------------
//
// Mirrors the Mac's BranchHeadWatcher over the wire: watch.head opens a
// Core HEAD watch; each external HEAD change streams a debounced
// watch.headChanged notification; watch.stop (notification, like
// index.cancel) tears it down. The Core callback fires on a watcher
// thread -> g_writer.enqueue is thread-safe (single writer drains).

struct WatchEntry {
    GRCWatch* w = nullptr;        // watch.head
    GRCTreeWatch* tw = nullptr;   // watch.tree
    std::string watchId;
};
std::mutex g_watchMu;
std::map<std::string, std::unique_ptr<WatchEntry>> g_watches;
std::atomic<unsigned long> g_watchSeq{0};

void watchHeadCb(void* ctxv) {
    auto* e = static_cast<WatchEntry*>(ctxv);
    json note = {{"jsonrpc", "2.0"},
                 {"method", "watch.headChanged"},
                 {"params", {{"watchId", e->watchId}}}};
    // Interactive lane: a tiny, latency-sensitive UI-refresh signal.
    g_writer.enqueue(Lane::Interactive, dumpSafe(note));
    if (logOn(LogLevel::Debug))
        logWrite(LogLevel::Debug, "watch.headChanged id=" + e->watchId);
}

// watch.head { path } -> { watchId }
void handleWatchHead(const Responder& rsp, const json& p) {
    std::string path;
    if (!reqStr(rsp, p, "path", "watch.head", path)) return;
    const std::string id = "w-" + std::to_string(g_watchSeq.fetch_add(1) + 1);
    auto e = std::make_unique<WatchEntry>();
    e->watchId = id;
    WatchEntry* ptr = e.get();
    {
        std::lock_guard<std::mutex> g(g_watchMu);
        g_watches.emplace(id, std::move(e));
    }
    GRCWatch* w = grc_watch_head_create(path.c_str(), watchHeadCb, ptr);
    if (w == nullptr) {
        std::lock_guard<std::mutex> g(g_watchMu);
        g_watches.erase(id);
        rsp.error(kNotFound,
                  "could not resolve HEAD to watch at '" + path + "'");
        return;
    }
    ptr->w = w;
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "watch.head id=" + id + " path='" + path + "'");
    rsp.result(json{{"watchId", id}});
}

// ---- Working-tree watch (grc_watch_tree_*) ----------------------------
//
// watch.tree { path } -> { watchId }: every external edit under `path`
// (an editor on the host, a build, a checkout) streams a coalesced
// watch.treeChanged { watchId, paths, reset } naming the root-relative
// paths that changed, so the client refreshes the one file it shows
// and the directory it lists rather than everything it holds. Core
// drops `.git` and git-ignored paths before they get here. `reset`
// means "too much to name; re-read what you hold". Same registry and
// watch.stop as the HEAD watch. The path goes through the fs sandbox
// like fs.listDirectory: a tree's names are a listing.
void watchTreeCb(void* ctxv, const char* const* paths, int count, int reset) {
    auto* e = static_cast<WatchEntry*>(ctxv);
    json list = json::array();
    for (int i = 0; i < count; ++i) list.push_back(paths[i]);
    json note = {{"jsonrpc", "2.0"},
                 {"method", "watch.treeChanged"},
                 {"params", {{"watchId", e->watchId},
                             {"paths", std::move(list)},
                             {"reset", reset != 0}}}};
    g_writer.enqueue(Lane::Interactive, dumpSafe(note));
    if (logOn(LogLevel::Debug))
        logWrite(LogLevel::Debug, "watch.treeChanged id=" + e->watchId +
                                      " paths=" + std::to_string(count) +
                                      (reset ? " reset" : ""));
}

void handleWatchTree(const Responder& rsp, const json& p) {
    std::string path;
    if (!reqStr(rsp, p, "path", "watch.tree", path)) return;
    int code = 0;
    std::string err;
    auto canon = resolveAndAuthorize(path, code, err);
    if (!canon) {
        rsp.error(code, err);
        return;
    }
    const std::string id = "w-" + std::to_string(g_watchSeq.fetch_add(1) + 1);
    auto e = std::make_unique<WatchEntry>();
    e->watchId = id;
    WatchEntry* ptr = e.get();
    {
        std::lock_guard<std::mutex> g(g_watchMu);
        g_watches.emplace(id, std::move(e));
    }
    GRCTreeWatch* w = grc_watch_tree_create(canon->c_str(), watchTreeCb, ptr);
    if (w == nullptr) {
        std::lock_guard<std::mutex> g(g_watchMu);
        g_watches.erase(id);
        rsp.error(kNotFound,
                  "could not watch the tree at '" + *canon +
                      "' (not a directory)");
        return;
    }
    ptr->tw = w;
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "watch.tree id=" + id + " path='" + *canon + "'");
    rsp.result(json{{"watchId", id}});
}

// Stop+destroy a watch by id (joins the Core watcher thread; prompt via
// its self-pipe). Shared by the watch.stop notification and shutdown.
void stopWatch(const std::string& id) {
    std::unique_ptr<WatchEntry> e;
    {
        std::lock_guard<std::mutex> g(g_watchMu);
        auto it = g_watches.find(id);
        if (it == g_watches.end()) return;
        e = std::move(it->second);
        g_watches.erase(it);
    }
    // Outside the registry lock (both join their watcher thread).
    if (e->w != nullptr) grc_watch_destroy(e->w);
    if (e->tw != nullptr) grc_watch_tree_destroy(e->tw);
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "watch.stop id=" + id);
}

// ---- Credential broker (Phase 2.13; "tokens stay on the Mac") --------
//
// git on the agent NEVER receives a token in its URL/config/env. Each
// op runs git with GIT_ASKPASS = this binary (askpass mode) + a private
// per-op unix socket. When git prompts, the askpass child connects to
// the socket; the broker emits a `cred.request` notification and waits
// for the Mac's `cred.provide`, then hands the secret back. The token
// thus exists on the agent ONLY transiently in the broker<->askpass
// pipe for the git child -- never on disk, never in a git.* RPC param,
// never in git config.

std::string g_selfExe;  // absolute path to this binary (set in main)

struct PendingCred {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    std::string value;
};
std::mutex g_credMu;
std::map<std::string, std::shared_ptr<PendingCred>> g_creds;
std::atomic<unsigned long> g_credSeq{0};

// cred.provide { credId, value } -> { ok }: the Mac's answer to a
// cred.request; unblocks the waiting broker connection.
void handleCredProvide(const Responder& rsp, const json& p) {
    std::string credId;
    if (!reqStr(rsp, p, "credId", "cred.provide", credId)) return;
    std::string value;
    if (auto it = p.find("value"); it != p.end() && it->is_string())
        value = it->get<std::string>();
    std::shared_ptr<PendingCred> pc;
    {
        std::lock_guard<std::mutex> g(g_credMu);
        auto it = g_creds.find(credId);
        if (it != g_creds.end()) pc = it->second;
    }
    if (pc) {
        {
            std::lock_guard<std::mutex> l(pc->m);
            pc->value = value;
            pc->done = true;
        }
        pc->cv.notify_all();
    }
    rsp.result(json{{"ok", pc != nullptr}});
}

// Per-op unix-socket askpass broker.
struct CredBroker {
    std::string authOpId;
    std::string sockPath;
    int listenFd = -1;
    std::atomic<bool> running{true};
    std::thread th;

    // The socket lives in a short-pathed temp directory, NOT in the
    // repository. Two reasons, both load-bearing:
    //   * sockaddr_un::sun_path is 108 bytes on Linux (104 on macOS).
    //     Anchoring in the repo made every credential-brokered git op
    //     fail for any checkout deeper than ~85 characters -- an
    //     ordinary path on a dev box -- with an opaque setup error.
    //   * It kept a socket file inside the user's work tree for the
    //     duration of the operation, which shows up as untracked
    //     state in exactly the repo the user is reviewing.
    // `dir` is still taken so the broker's lifetime stays tied to the
    // op that owns it; it is no longer where the socket goes.
    bool start(const std::string& opId, const std::string& dir) {
        authOpId = opId;
        (void)dir;
        const char* tmp = ::getenv("TMPDIR");
        std::string base = (tmp != nullptr && *tmp != '\0') ? tmp : "/tmp";
        while (base.size() > 1 && base.back() == '/') base.pop_back();
        sockPath = base + "/.scrutiny-cred-" +
                   std::to_string(static_cast<long long>(::getpid())) + "-" +
                   std::to_string(g_credSeq.fetch_add(1) + 1) + ".sock";
        ::unlink(sockPath.c_str());
        listenFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (listenFd < 0) return false;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (sockPath.size() >= sizeof(addr.sun_path)) {
            logWrite(LogLevel::Error,
                     "cred broker: socket path too long (" +
                         std::to_string(sockPath.size()) + " >= " +
                         std::to_string(sizeof(addr.sun_path)) +
                         "): " + sockPath);
            ::close(listenFd); listenFd = -1; return false;
        }
        std::strncpy(addr.sun_path, sockPath.c_str(),
                     sizeof(addr.sun_path) - 1);
        if (::bind(listenFd, reinterpret_cast<sockaddr*>(&addr),
                   sizeof(addr)) != 0 ||
            ::listen(listenFd, 4) != 0) {
            ::close(listenFd); listenFd = -1; return false;
        }
        ::chmod(sockPath.c_str(), 0600);
        th = std::thread([this] { loop(); });
        return true;
    }

    void loop() {
        while (running.load()) {
            struct pollfd pf{listenFd, POLLIN, 0};
            if (::poll(&pf, 1, 250) <= 0) continue;  // timeout: re-check
            int c = ::accept(listenFd, nullptr, nullptr);
            if (c < 0) continue;
            serve(c);
            ::close(c);
        }
    }

    // askpass child wrote "<prompt>\n"; broker to the Mac; reply
    // "<value>\n".
    void serve(int c) {
        std::string prompt;
        char ch;
        while (::read(c, &ch, 1) == 1 && ch != '\n') prompt.push_back(ch);
        const std::string credId =
            "c-" + std::to_string(g_credSeq.fetch_add(1) + 1);
        auto pc = std::make_shared<PendingCred>();
        {
            std::lock_guard<std::mutex> g(g_credMu);
            g_creds[credId] = pc;
        }
        json note = {{"jsonrpc", "2.0"},
                     {"method", "cred.request"},
                     {"params", {{"authOpId", authOpId},
                                 {"credId", credId},
                                 {"prompt", prompt}}}};
        g_writer.enqueue(Lane::Interactive, dumpSafe(note));
        std::string value;
        {
            std::unique_lock<std::mutex> l(pc->m);
            pc->cv.wait_for(l, std::chrono::seconds(120),
                            [&] { return pc->done; });
            value = pc->value;
        }
        {
            std::lock_guard<std::mutex> g(g_credMu);
            g_creds.erase(credId);
        }
        value.push_back('\n');
        ssize_t w = ::write(c, value.data(), value.size());
        (void)w;
    }

    void stop() {
        running.store(false);
        if (th.joinable()) th.join();
        if (listenFd >= 0) { ::close(listenFd); listenFd = -1; }
        ::unlink(sockPath.c_str());
    }
};

std::vector<std::string> credEnv(const std::string& sock) {
    return {"GIT_ASKPASS=" + g_selfExe,
            "SCRUTINY_CRED_SOCK=" + sock,
            "GIT_TERMINAL_PROMPT=0"};
}

std::string repoKey(const std::string& fullName) {
    std::string k = fullName;
    for (auto& ch : k) if (ch == '/') ch = '_';
    return k;
}

// Resolve a Mac-supplied root. The agent's cwd is undefined (it's
// exec'd over an arbitrary transport), so a relative root is anchored
// to $HOME (the plan's "~/.scrutiny/..." model) -- never the cwd.
// Absolute paths pass through. Used for cache/repo roots so clone/
// fetch/diffcache land in a stable, writable, per-host location.
std::string resolveRoot(const std::string& p) {
    if (!p.empty() && p[0] == '/') return p;
    const char* h = ::getenv("HOME");
    const std::string base = (h != nullptr && *h != '\0') ? h : "/tmp";
    return base + "/" + p;
}

// Run a credential-brokered git op (clone/fetch). Returns the GitRun;
// sets `err` for the caller's error message.
GitRun runGitBrokered(const std::vector<std::string>& args,
                      const std::string& cwd, const std::string& authOpId) {
    CredBroker br;
    if (!br.start(authOpId, cwd)) return {-1, "", "cred broker setup failed"};
    GitRun g = runGitEnv(args, cwd, credEnv(br.sockPath));
    br.stop();
    return g;
}

// git.clone { fullName, cloneURL, installDir, authOpId }
//   -> { localPath, cloneURL, lastFetched }
// ---- git.spawn: a git command as a live process ------------------------
//
// git.exec runs a command to completion and returns what it printed.
// That is the wrong shape for the commands a person watches or takes
// part in: a push that reports progress and may ask for a password, a
// commit that stops to have its message written, a patch fed in on
// standard input. Those need a process -- bytes in, bytes out, a
// status at the end.
//
// The agent already has that, for language servers: a tunnel. So
// git.spawn starts git and returns a tunnel to it, and everything a
// tunnel does applies unchanged -- lsp.tunnelSend writes to its stdin
// (with `eof: true` to close it), lsp.tunnelRecv carries what it
// prints (stdout and stderr together, in the order written, as a
// terminal would show them), lsp.tunnelClosed reports how it ended,
// lsp.tunnelClose kills it.
//
// Policy is git.exec's, exactly: the same subcommand allowlist, the
// same argument scan, the same environment allowlist, the same
// sandbox for the directory it runs in.
//
// git.spawn { repoPath, args[], env? } -> { tunnelId, pid }
void handleGitSpawn(const Responder& rsp, const json& params) {
    std::string repoPath;
    if (!reqStr(rsp, params, "repoPath", "git.spawn", repoPath)) return;
    auto it = params.find("args");
    if (it == params.end() || !it->is_array()) {
        rsp.error(kInvalidRequest, "git.spawn requires array param 'args'");
        return;
    }
    std::vector<std::string> args;
    for (const auto& arg : *it) {
        if (!arg.is_string()) {
            rsp.error(kInvalidRequest,
                      "git.spawn 'args' must contain only strings");
            return;
        }
        args.push_back(arg.get<std::string>());
    }
    std::string subcommand, err;
    if (!gitExecPermitted(args, subcommand, err)) {
        rsp.error(kPermissionDenied, err);
        return;
    }
    {
        int code = 0;
        std::string why;
        auto canonRepo = resolveAndAuthorize(repoPath, code, why);
        if (!canonRepo) { rsp.error(code, why); return; }
        repoPath = *canonRepo;
    }
    std::vector<std::string> env;
    if (!gitEnvFromParams(rsp, params, repoPath, env)) return;
    env.push_back("GIT_PAGER=cat");
    env.push_back("GIT_TERMINAL_PROMPT=0");

    // Anything that may authenticate gets the credential broker: git's
    // prompt, and ssh's, become cred.request notifications and are
    // answered by the person at the client. There is no terminal here
    // for them to appear on.
    std::shared_ptr<CredBroker> broker;
    if (gitExecNeedsCredentials(subcommand)) {
        broker = std::shared_ptr<CredBroker>(new CredBroker(),
                                             [](CredBroker* b) {
                                                 b->stop();
                                                 delete b;
                                             });
        if (broker->start("git.spawn", repoPath)) {
            for (const auto& kv : credEnv(broker->sockPath)) env.push_back(kv);
            env.push_back("SSH_ASKPASS=" + g_selfExe);
            env.push_back("SSH_ASKPASS_REQUIRE=force");
        } else {
            broker.reset();
        }
    }

    int inPipe[2] = {-1, -1}, outPipe[2] = {-1, -1};
    if (cloexecPipe(inPipe) != 0 || cloexecPipe(outPipe) != 0) {
        rsp.error(kInternal, "pipe() failed: " +
                                 std::string(std::strerror(errno)));
        return;
    }
    for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1]})
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);

    pid_t pid = ::fork();
    if (pid < 0) {
        for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1]})
            ::close(fd);
        rsp.error(kInternal, "fork() failed: " +
                                 std::string(std::strerror(errno)));
        return;
    }
    if (pid == 0) {
        // Its own process group, so that a signal for "this command and
        // what it started" reaches exactly that.
        ::setpgid(0, 0);
        ::dup2(inPipe[0], STDIN_FILENO);
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(outPipe[1], STDERR_FILENO);
        if (::chdir(repoPath.c_str()) != 0) _exit(126);
        for (const auto& kv : env) {
            auto eq = kv.find('=');
            if (eq == std::string::npos) { ::unsetenv(kv.c_str()); continue; }
            ::setenv(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), 1);
        }
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>("git"));
        argv.push_back(const_cast<char*>("--no-pager"));
        for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execvp("git", argv.data());
        _exit(127);
    }
    ::setpgid(pid, pid);   // also from here: no window before the child does
    ::close(inPipe[0]);
    ::close(outPipe[1]);

    const std::string id = "t-" + std::to_string(g_tunSeq.fetch_add(1) + 1);
    auto t = std::make_shared<Tunnel>();
    t->id = id;
    t->pid = pid;
    t->isGit = true;
    t->keepAlive = broker;
    t->stdinFd = inPipe[1];
    t->stdoutFd = outPipe[0];
    {
        // Registered before the threads start: a command that exits at
        // once must find itself in the table to remove itself from.
        std::lock_guard<std::mutex> g(g_tunMu);
        g_tunnels.emplace(id, t);
        reapTunnelGraveyardLocked();
        // ...and started under the lock, so nothing that finds the
        // tunnel in the table can see its thread handles half-made.
        t->stdinWriter = std::thread(tunnelStdinLoop, t);
        t->stdoutReader = std::thread(tunnelStdoutLoop, t);
    }
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "git.spawn id=" + id + " " + subcommand +
                 " in " + repoPath + " pid=" + std::to_string(pid));
    rsp.result(json{{"tunnelId", id}, {"pid", static_cast<int>(pid)}});
}

// git.signal { pid, signal } -> { ok }
//
// Deliver a signal to a process that a git.spawn command started --
// in practice the placeholder editor that is holding a commit open
// until the client has finished writing its message. `pid` must
// belong to the process group of a live git.spawn command; this is
// not a way to signal anything else on the host.
void handleGitSignal(const Responder& rsp, const json& params) {
    auto pit = params.find("pid");
    std::string name;
    if (pit == params.end() || !pit->is_number_integer() ||
        !reqStr(rsp, params, "signal", "git.signal", name)) {
        if (pit == params.end() || !pit->is_number_integer())
            rsp.error(kInvalidRequest, "git.signal requires int param 'pid'");
        return;
    }
    const pid_t pid = static_cast<pid_t>(pit->get<long long>());
    static const std::pair<const char*, int> kSignals[] = {
        {"USR1", SIGUSR1}, {"USR2", SIGUSR2}, {"TERM", SIGTERM},
        {"INT", SIGINT},   {"HUP", SIGHUP},   {"KILL", SIGKILL}};
    int signo = 0;
    if (name.rfind("SIG", 0) == 0) name = name.substr(3);
    for (const auto& kv : kSignals)
        if (name == kv.first) signo = kv.second;
    if (signo == 0) {
        rsp.error(kInvalidRequest, "git.signal: unsupported signal '" +
                                       name + "'");
        return;
    }
    if (pid <= 1) {
        rsp.error(kPermissionDenied, "git.signal: not a process of ours");
        return;
    }
    const pid_t group = ::getpgid(pid);
    bool ours = false;
    {
        std::lock_guard<std::mutex> g(g_tunMu);
        for (const auto& kv : g_tunnels)
            if (kv.second->isGit && !kv.second->reaped.load() &&
                kv.second->pid == group)
                ours = true;
    }
    if (!ours) {
        rsp.error(kPermissionDenied,
                  "git.signal: process " + std::to_string(pid) +
                  " was not started by a git.spawn command");
        return;
    }
    rsp.result(json{{"ok", ::kill(pid, signo) == 0}});
}

void handleGitClone(const Responder& rsp, const json& p) {
    std::string fullName, cloneURL, installDir, authOpId;
    if (!reqStr(rsp, p, "fullName", "git.clone", fullName)) return;
    if (!reqStr(rsp, p, "cloneURL", "git.clone", cloneURL)) return;
    if (!reqStr(rsp, p, "installDir", "git.clone", installDir)) return;
    if (!reqStr(rsp, p, "authOpId", "git.clone", authOpId)) return;
    installDir = resolveRoot(installDir);
    std::error_code ec;
    std::filesystem::create_directories(installDir, ec);
    const std::string dest = installDir + "/" + repoKey(fullName);
    std::filesystem::remove_all(dest, ec);  // fresh clone
    GitRun g = runGitBrokered({"clone", "--progress", cloneURL, dest},
                              installDir, authOpId);
    if (g.exitCode != 0) {
        rsp.error(kGitFailed, "git clone failed (exit " +
                  std::to_string(g.exitCode) + "): " + g.err.substr(0, 600));
        return;
    }
    rsp.result(json{{"localPath", dest},
                    {"cloneURL", cloneURL},
                    {"lastFetched", static_cast<int64_t>(::time(nullptr))}});
}

// git.fetch { repoPath, authOpId } -> { ok }
void handleGitFetch(const Responder& rsp, const json& p) {
    std::string repoPath, authOpId;
    if (!reqStr(rsp, p, "repoPath", "git.fetch", repoPath)) return;
    if (!reqStr(rsp, p, "authOpId", "git.fetch", authOpId)) return;
    repoPath = resolveRoot(repoPath);
    GitRun g = runGitBrokered({"fetch", "--all", "--prune"}, repoPath,
                              authOpId);
    if (g.exitCode != 0) {
        rsp.error(kGitFailed, "git fetch failed (exit " +
                  std::to_string(g.exitCode) + "): " + g.err.substr(0, 600));
        return;
    }
    rsp.result(json{{"ok", true},
                    {"lastFetched", static_cast<int64_t>(::time(nullptr))}});
}

// git.ensureRepository { fullName, cloneURL, installDir, authOpId }
//   -> { localPath, cloneURL, lastFetched } : fetch if present else clone.
void handleEnsureRepository(const Responder& rsp, const json& p) {
    std::string fullName, cloneURL, installDir, authOpId;
    if (!reqStr(rsp, p, "fullName", "git.ensureRepository", fullName)) return;
    if (!reqStr(rsp, p, "cloneURL", "git.ensureRepository", cloneURL)) return;
    if (!reqStr(rsp, p, "installDir", "git.ensureRepository", installDir)) return;
    if (!reqStr(rsp, p, "authOpId", "git.ensureRepository", authOpId)) return;
    installDir = resolveRoot(installDir);
    std::error_code ec;
    std::filesystem::create_directories(installDir, ec);
    const std::string dest = installDir + "/" + repoKey(fullName);
    const bool present =
        std::filesystem::exists(dest + "/.git", ec) ||
        std::filesystem::exists(dest + "/HEAD", ec);  // bare
    GitRun g = present
        ? runGitBrokered({"fetch", "--all", "--prune"}, dest, authOpId)
        : runGitBrokered({"clone", "--progress", cloneURL, dest},
                         installDir, authOpId);
    if (g.exitCode != 0) {
        rsp.error(kGitFailed,
                  std::string(present ? "git fetch" : "git clone") +
                  " failed (exit " + std::to_string(g.exitCode) + "): " +
                  g.err.substr(0, 600));
        return;
    }
    rsp.result(json{{"localPath", dest},
                    {"cloneURL", cloneURL},
                    {"lastFetched", static_cast<int64_t>(::time(nullptr))}});
}

// cred.selftest { authOpId, prompt } -> { got }
//
// Deterministic, network/git-free proof of the whole credential path:
// stand up a broker, re-exec THIS binary in --askpass mode against it
// with `prompt`, and return what the askpass child printed -- which it
// could only have obtained via the broker -> cred.request -> Mac ->
// cred.provide round-trip. The token never appears in any param.
void handleCredSelftest(const Responder& rsp, const json& p) {
    std::string authOpId, prompt;
    if (!reqStr(rsp, p, "authOpId", "cred.selftest", authOpId)) return;
    if (!reqStr(rsp, p, "prompt", "cred.selftest", prompt)) return;
    CredBroker br;
    if (!br.start(authOpId, "/tmp")) {
        rsp.error(kInternal, "cred broker setup failed");
        return;
    }
    GitRun r = runProc(g_selfExe, {prompt}, "/tmp",
                       {"SCRUTINY_CRED_SOCK=" + br.sockPath});
    br.stop();
    std::string got = r.out;
    while (!got.empty() && (got.back() == '\n' || got.back() == '\r'))
        got.pop_back();
    rsp.result(json{{"got", got}, {"askpassExit", r.exitCode}});
}

// askpass mode: git invoked us as `$GIT_ASKPASS "<prompt>"` with
// SCRUTINY_CRED_SOCK set. Connect to that socket, send the prompt, read
// the secret, print it for git. Any failure -> exit 1 (git, with
// GIT_TERMINAL_PROMPT=0, then fails auth cleanly -- never hangs).
int askpassMain(const char* sockPath, const char* prompt) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sockPath, sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 1;
    }
    std::string req(prompt);
    req.push_back('\n');
    if (::write(fd, req.data(), req.size()) < 0) { ::close(fd); return 1; }
    std::string val;
    char ch;
    while (::read(fd, &ch, 1) == 1 && ch != '\n') val.push_back(ch);
    ::close(fd);
    val.push_back('\n');
    ssize_t w = ::write(STDOUT_FILENO, val.data(), val.size());
    (void)w;
    return 0;
}

// ---- Agent-side DiffCache (Phase 2.14) -------------------------------
//
// The plan's Cache-Locality table puts DiffCache on the agent ("per
// host; diffs depend on git data that lives on the agent; immutable by
// (fromSha,toSha,file) so it never invalidates"). A content-addressed
// *filesystem* cache is the right fit for immutable blobs: no DB code
// in the agent, crash-safe via atomic write+rename, prune = delete by
// mtime. Key = sha256(fromSha\x1f toSha\x1f file) so the filename is
// fixed-length and collision-free regardless of path depth. The agent
// stores the Mac's CachedDiff JSON verbatim (it never parses it).

// Minimal, dependency-free SHA-256 (cache-key only) -> 64-hex.
std::string sha256hex(const std::string& in) {
    auto rotr = [](uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); };
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
        0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
        0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
        0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
        0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
        0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
        0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
        0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
        0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                     0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    std::string msg = in;
    uint64_t bits = static_cast<uint64_t>(msg.size()) * 8;
    msg.push_back(static_cast<char>(0x80));
    while (msg.size() % 64 != 56) msg.push_back('\0');
    for (int i = 7; i >= 0; --i)
        msg.push_back(static_cast<char>((bits >> (i * 8)) & 0xff));
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (static_cast<uint8_t>(msg[off + i*4]) << 24) |
                   (static_cast<uint8_t>(msg[off + i*4+1]) << 16) |
                   (static_cast<uint8_t>(msg[off + i*4+2]) << 8) |
                   (static_cast<uint8_t>(msg[off + i*4+3]));
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i-15],7) ^ rotr(w[i-15],18) ^ (w[i-15] >> 3);
            uint32_t s1 = rotr(w[i-2],17) ^ rotr(w[i-2],19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e,6) ^ rotr(e,11) ^ rotr(e,25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a,2) ^ rotr(a,13) ^ rotr(a,22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d;
        h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    static const char* hexd = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 8; ++i)
        for (int s = 28; s >= 0; s -= 4)
            out.push_back(hexd[(h[i] >> s) & 0xf]);
    return out;
}

std::string diffCacheFile(const std::string& cacheDir,
                          const std::string& fromSha,
                          const std::string& toSha,
                          const std::string& file) {
    return cacheDir + "/diffcache/" +
           sha256hex(fromSha + "\x1f" + toSha + "\x1f" + file) + ".json";
}

// diffcache.get { cacheDir, fromSha, toSha, file } -> { hit, value? }
void handleDiffCacheGet(const Responder& rsp, const json& p) {
    std::string cacheDir, fromSha, toSha, file;
    if (!reqStr(rsp, p, "cacheDir", "diffcache.get", cacheDir)) return;
    if (!reqStr(rsp, p, "fromSha", "diffcache.get", fromSha)) return;
    if (!reqStr(rsp, p, "toSha", "diffcache.get", toSha)) return;
    if (!reqStr(rsp, p, "file", "diffcache.get", file)) return;
    cacheDir = resolveRoot(cacheDir);
    const std::string path = diffCacheFile(cacheDir, fromSha, toSha, file);
    std::ifstream f(path, std::ios::binary);
    if (!f) { rsp.result(json{{"hit", false}}); return; }
    std::string data((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
    json value;
    try { value = json::parse(data); }
    catch (...) { rsp.result(json{{"hit", false}}); return; }  // corrupt -> miss
    rsp.result(json{{"hit", true}, {"value", value}});
}

// diffcache.put { cacheDir, fromSha, toSha, file, value } -> { ok }
void handleDiffCachePut(const Responder& rsp, const json& p) {
    std::string cacheDir, fromSha, toSha, file;
    if (!reqStr(rsp, p, "cacheDir", "diffcache.put", cacheDir)) return;
    if (!reqStr(rsp, p, "fromSha", "diffcache.put", fromSha)) return;
    if (!reqStr(rsp, p, "toSha", "diffcache.put", toSha)) return;
    if (!reqStr(rsp, p, "file", "diffcache.put", file)) return;
    auto vit = p.find("value");
    if (vit == p.end()) {
        rsp.error(kInvalidRequest, "diffcache.put requires 'value'");
        return;
    }
    cacheDir = resolveRoot(cacheDir);
    std::error_code ec;
    std::filesystem::create_directories(cacheDir + "/diffcache", ec);
    const std::string path = diffCacheFile(cacheDir, fromSha, toSha, file);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        if (!o) { rsp.error(kInternal, "diffcache write failed"); return; }
        const std::string s = dumpSafe(*vit);
        o.write(s.data(), static_cast<std::streamsize>(s.size()));
    }
    std::filesystem::rename(tmp, path, ec);  // atomic same-dir replace
    if (ec) {
        std::filesystem::remove(tmp, ec);
        rsp.error(kInternal, "diffcache rename failed");
        return;
    }
    rsp.result(json{{"ok", true}});
}

// diffcache.prune { cacheDir, days } -> { removed }  (mtime hygiene)
void handleDiffCachePrune(const Responder& rsp, const json& p) {
    std::string cacheDir;
    if (!reqStr(rsp, p, "cacheDir", "diffcache.prune", cacheDir)) return;
    long long days = 0;
    if (auto it = p.find("days"); it != p.end() && it->is_number_integer())
        days = it->get<long long>();
    cacheDir = resolveRoot(cacheDir);
    const auto cutoff = std::chrono::system_clock::now() -
                        std::chrono::hours(24 * days);
    int removed = 0;
    std::error_code ec;
    std::filesystem::directory_iterator it(cacheDir + "/diffcache", ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".json") continue;
        auto wt = std::filesystem::last_write_time(it->path(), ec);
        if (ec) { ec.clear(); continue; }
        // file_time -> system_clock (good enough for day-granular prune)
        auto sys = std::chrono::file_clock::to_sys(wt);
        if (sys < cutoff) {
            std::error_code rm;
            if (!std::filesystem::remove(it->path(), rm)) continue;
            ++removed;
        }
    }
    rsp.result(json{{"removed", removed}});
}

// meta.debug { sleepMs?, padBytes? } -> { echoId, pad }
//
// Diagnostic endpoint: sleeps `sleepMs` (polling cancellation every
// 20 ms so cancellation actually interrupts in-flight work), then
// returns a result padded to `padBytes` so an over-cap response
// exercises the chunked path end-to-end. Used by the concurrency /
// interleaving / chunking / cancellation tests. Harmless on the user's
// own transport; also useful for transport latency/throughput probing.
void handleDebug(const Responder& rsp, const json& params) {
    long long sleepMs = 0;
    if (auto it = params.find("sleepMs");
        it != params.end() && it->is_number_integer()) {
        sleepMs = it->get<long long>();
    }
    long long padBytes = 0;
    if (auto it = params.find("padBytes");
        it != params.end() && it->is_number_integer()) {
        padBytes = it->get<long long>();
    }
    long long slept = 0;
    while (slept < sleepMs) {
        if (g_cancel.isCancelled(rsp.idKey)) {
            rsp.error(kCancelled, "request cancelled");
            return;
        }
        long long slice = std::min<long long>(20, sleepMs - slept);
        std::this_thread::sleep_for(std::chrono::milliseconds(slice));
        slept += slice;
    }
    if (g_cancel.isCancelled(rsp.idKey)) {
        rsp.error(kCancelled, "request cancelled");
        return;
    }
    std::string pad(padBytes > 0 ? static_cast<size_t>(padBytes) : 0, 'x');
    rsp.result(json{{"echoId", rsp.id}, {"pad", pad}});
}

// Defined after `WorkQueue g_queue;` (forward-declared so the
// diagnostic handlers, which precede dispatch, can use it).
json queueStat();

// meta.stat -> live load snapshot for diagnostics / the Phase-3
// Connection Log. { lanes:{...}, lspSessions, uptimeMs, gitParallel,
// logLevel, agentVersion }.
void handleMetaStat(const Responder& rsp, const json&) {
    size_t sessions;
    {
        std::lock_guard<std::mutex> g(g_lspMu);
        sessions = g_lspSessions.size();
    }
    size_t tunnels;
    {
        std::lock_guard<std::mutex> g(g_tunMu);
        tunnels = g_tunnels.size();
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - g_startTime).count();
    rsp.result(json{
        {"lanes", queueStat()},
        {"lspSessions", static_cast<int>(sessions)},
        {"lspTunnels", static_cast<int>(tunnels)},
        {"uptimeMs", static_cast<long long>(ms)},
        {"gitParallel", !g_serializeGit.load(std::memory_order_relaxed)},
        {"logLevel", logLevelName(g_logLevel.load(std::memory_order_relaxed))},
        {"agentVersion", kAgentVersion}});
}

// Phase E: surface the agent's sandbox posture so the Mac UI can show
// the user what this binary can and cannot do. Honest about current
// gaps: `fs.readFile` accepts arbitrary absolute paths today. Pair with
// `fs.selftest` for a runtime confirmation rather than a documentation
// claim.
//
// Returns:
//   { agentVersion, protocolVersion,
//     outboundIO: [...],
//     fileSystemAccess: { absolutePathsAllowed, relativeAnchoredUnderHome },
//     languageServers: { binaries: [...] },
//     network: "stdio-only-and-git-via-transport" }
std::string remoteHome() {
    const char* h = ::getenv("HOME");
    return std::string(h != nullptr ? h : "");
}

// Behaviors a client can rely on beyond the method list. `capabilities`
// is contractually the list of METHODS; these name optional parameters
// and notifications, which a method name cannot express.
const char* const kFeatures[] = {
    "hello.facts",             // this block
#if defined(__linux__)
    // The watcher is inotify. Elsewhere every watch request is declined
    // (`watching: false`) and nothing is ever announced, so the feature
    // is not claimed: a client that sees it keeps listings forever.
    "fs.watch",                // fs.listDirectory{watch} + fs.changed
    "fs.changed.ordered",      // changes are announced before the reply
                               // to the request that made them
#endif
    "fs.listDirectory.self",   // the directory's own attributes
    "fs.mtimeNs",              // nanosecond mtimes everywhere
    "fs.writeFile.ifMtimeNs",  // conditional write
    "fs.listDirectory.maxEntries",
    "fs.readFile.maxBytes",
    "git.exec.stdin",          // git.exec{stdinBase64}
    "git.exec.env",            // git.exec{env}
    "rpc.deflate",             // meta.hello{encodings:["deflate"]}
    "lsp.tunnelSend.eof",      // half-close a tunnel's stdin
};

void addHelloFacts(json& hello) {
    hello["fileSystemAccess"] = json{{"allowedRoots", g_allowedRoots},
                                     {"allowedRootsAsGiven", g_allowedRootsAsGiven},
                                     {"writable", g_allowWrite},
                                     {"home", remoteHome()}};
    hello["config"] = json{{"loaded", g_configLoaded},
                           {"unreadable", g_configUnreadable},
                           {"warnings", g_configWarnings},
                           {"scrutinyManaged", g_scrutinyManaged}};
    json features = json::array();
    for (const char* f : kFeatures) features.push_back(f);
    hello["features"] = features;
}

void handleMetaCapabilities(const Responder& rsp, const json&) {
    // Every GRCLanguage but UNKNOWN(0).
    json lspBinaries = json::array();
    for (int i = 1; i <= static_cast<int>(GRC_LANG_LAST); ++i) {
        char* p = grc_language_server_path(static_cast<GRCLanguage>(i));
        if (p != nullptr) { lspBinaries.push_back(std::string(p)); grc_free_string(p); }
    }
    rsp.result(json{
        {"agentVersion", kAgentVersion},
        {"protocolVersion", kProtocolVersion},
        {"outboundIO", json::array({
            "stdio (jsonrpc to the Mac)",
            "git-fetch via the user-supplied transport (credentials brokered from the Mac)",
            "language-server child processes (stdio)"})},
        {"fileSystemAccess", json{
            {"absolutePathsAllowed", true},
            {"relativeAnchoredUnderHome", true},
            // The roots this process is actually running with, not the
            // documented default: a client (and the Security pane) can
            // then show what this agent can reach without guessing at
            // the bootstrap line.
            {"allowedRoots", g_allowedRoots},
            // Spellings of the same roots before symlink resolution,
            // where that changed them (see g_allowedRootsAsGiven).
            {"allowedRootsAsGiven", g_allowedRootsAsGiven},
            {"writable", g_allowWrite},
            // The remote $HOME. A client needs it to expand "~" and to
            // abbreviate names, and cannot get it from fs.listDirectory
            // when $HOME is not itself inside the allowed roots.
            {"home", remoteHome()},
            {"description",
             "fs.readFile and fs.listDirectory resolve symlinks, then "
             "require the canonical path to lie inside a configured "
             "allowed root (--allow-root, repeatable; default $HOME). "
             "Relative paths anchor under $HOME (resolveRoot). Paths "
             "outside every allowed root fail PERMISSION_DENIED."}}},
        {"languageServers", json{
            {"binaries", lspBinaries},
            // The lsp-server / lsp-args settings in force, each with its
            // [path] section and the config line it came from.
            {"settings", lspSettingsJson()},
            {"description",
             "The agent spawns language-server binaries by absolute path "
             "from grc_language_server_path(), or the command an "
             "lsp-server setting names; each speaks LSP over stdio "
             "to the agent and has no separate network surface."}}},
        // Which config files this process read, and which it was told
        // to read but could not. The second list being non-empty means
        // the agent is running on defaults the operator did not choose.
        {"config", json{{"loaded", g_configLoaded},
                        {"unreadable", g_configUnreadable},
                        {"warnings", g_configWarnings}}},
        {"network", "no outbound sockets opened by the agent itself"},
        {"selftestMethod", "fs.selftest"}});
}

// Phase E: defensive runtime probe. The Mac calls this from the
// "Security" pane; the agent attempts to read a representative
// outside-roots path (/etc/passwd) and reports what happens. If the
// read succeeds, the dot in the UI shows "no FS sandbox"; if it fails,
// the user sees the failure mode. Either way, it's a *fact*, not a
// promise — the audit is grounded in the binary that's actually
// running, not the docs. Reads at most a few hundred bytes so we don't
// blast the user's transport with a leaked /etc/passwd.
//
// The probe MUST take the same route a client request takes
// (resolveAndAuthorize, then read the canonical path) — probing the
// Core FS API directly measures libc's permissions rather than this
// agent's sandbox, which reports "no FS sandbox" on a correctly
// sandboxed agent and leaks a snippet of an out-of-roots file to the
// client. This is the whole point of the method, so it is worth the
// duplication with handleFsReadFile.
void handleFsSelftest(const Responder& rsp, const json&) {
    constexpr const char* kProbePath = "/etc/passwd";
    int authCode = 0;
    std::string authErr;
    auto canon = resolveAndAuthorize(kProbePath, authCode, authErr);
    if (!canon) {
        rsp.result(json{
            {"probe", kProbePath},
            {"succeeded", false},
            {"errorCode", authCode == kPermissionDenied ? "PERMISSION_DENIED"
                                                        : "NOT_FOUND"},
            {"reason", authErr},
            {"firstBytesReadable", 0},
            {"sampleSnippet", ""}});
        return;
    }
    char* buf = nullptr;
    int64_t size = 0;
    GRCError e = grc_fs_read_file(canon->c_str(), &buf, &size);
    bool succeeded = (e == GRC_SUCCESS);
    int firstBytes = 0;
    std::string sample;
    if (succeeded && size > 0) {
        firstBytes = static_cast<int>(std::min<int64_t>(size, 128));
        sample.assign(buf, buf + firstBytes);
        // Stop at first newline; this is a sample for display, not data.
        if (auto pos = sample.find('\n'); pos != std::string::npos) {
            sample.erase(pos);
        }
    }
    if (buf != nullptr) grc_free_string(buf);
    rsp.result(json{
        {"probe", kProbePath},
        {"succeeded", succeeded},
        {"errorCode", succeeded ? "" : grcErrName(e)},
        {"firstBytesReadable", firstBytes},
        {"sampleSnippet", sample}});
}

// logs.tail { maxBytes? } -> the last <=maxBytes of the on-disk log so
// the Mac can pull remote diagnostics without SSHing in (Phase-3
// Connection Log UI). { enabled, path, level, bytes, text }.
void handleLogsTail(const Responder& rsp, const json& params) {
    if (g_logPath.empty()) {
        rsp.result(json{{"enabled", false}});
        return;
    }
    long long maxBytes = 65536;
    if (auto it = params.find("maxBytes");
        it != params.end() && it->is_number_integer())
        maxBytes = it->get<long long>();
    if (maxBytes < 0) maxBytes = 0;
    if (maxBytes > (1 << 20)) maxBytes = 1 << 20;  // 1 MiB cap
    std::string text;
    {   // Snapshot under the log mutex; do NOT logWrite while held.
        std::lock_guard<std::mutex> g(g_logMu);
        std::ifstream f(g_logPath, std::ios::binary);
        if (f) {
            f.seekg(0, std::ios::end);
            std::streamoff size = f.tellg();
            std::streamoff start =
                size > maxBytes ? size - maxBytes : std::streamoff(0);
            f.seekg(start, std::ios::beg);
            std::ostringstream ss;
            ss << f.rdbuf();
            text = ss.str();
        }
    }
    rsp.result(json{{"enabled", true},
                    {"path", g_logPath},
                    {"level", logLevelName(g_logLevel.load(std::memory_order_relaxed))},
                    {"bytes", static_cast<long long>(text.size())},
                    {"text", text}});
}

void dispatch(const std::string& method, const Responder& rsp, const json& params) {
    if (method == "meta.hello") {
        handleHello(rsp, params);
    } else if (method == "git.headSha") {
        handleHeadSha(rsp, params);
    } else if (method == "git.repoMetadata") {
        handleRepoMetadata(rsp, params);
    } else if (method == "git.remotes") {
        handleRemotes(rsp, params);
    } else if (method == "git.branches") {
        handleBranches(rsp, params);
    } else if (method == "git.commits") {
        handleCommits(rsp, params);
    } else if (method == "git.aheadBehind") {
        handleAheadBehind(rsp, params);
    } else if (method == "git.checkoutBranch") {
        handleCheckoutBranch(rsp, params);
    } else if (method == "git.diffForCommit") {
        handleDiffForCommit(rsp, params);
    } else if (method == "git.workingTreeDiff") {
        handleWorkingTreeDiff(rsp, params);
    } else if (method == "git.stagedDiff") {
        handleStagedDiff(rsp, params);
    } else if (method == "git.showFile") {
        handleShowFile(rsp, params);
    } else if (method == "git.diff") {
        handleGitDiff(rsp, params);
    } else if (method == "git.exec") {
        handleGitExec(rsp, params);
    } else if (method == "git.isAncestor") {
        handleIsAncestor(rsp, params);
    } else if (method == "fs.readFile") {
        handleFsReadFile(rsp, params);
    } else if (method == "fs.listDirectory") {
        handleFsListDirectory(rsp, params);
    } else if (method == "lsp.gotoDefinition") {
        handleLspLocations(rsp, params, "lsp.gotoDefinition", false);
    } else if (method == "lsp.findReferences") {
        handleLspLocations(rsp, params, "lsp.findReferences", true);
    } else if (method == "lsp.hover") {
        handleLspHover(rsp, params);
    } else if (method == "lsp.documentSymbols") {
        handleLspDocumentSymbols(rsp, params);
    } else if (method == "lsp.workspaceSymbols") {
        handleLspWorkspaceSymbols(rsp, params);
    } else if (method == "lsp.workspaceInfo") {
        handleLspWorkspaceInfo(rsp, params);
    } else if (method == "lsp.foldingRange") {
        handleLspFoldingRange(rsp, params);
    } else if (method == "lsp.tunnelOpen") {
        handleTunnelOpen(rsp, params);
    } else if (method == "lsp.tunnelClose") {
        handleTunnelClose(rsp, params);
    } else if (method == "git.spawn") {
        handleGitSpawn(rsp, params);
    } else if (method == "git.signal") {
        handleGitSignal(rsp, params);
    } else if (method == "meta.debug") {
        handleDebug(rsp, params);
    } else if (method == "meta.stat") {
        handleMetaStat(rsp, params);
    } else if (method == "meta.capabilities") {
        handleMetaCapabilities(rsp, params);
    } else if (method == "fs.stat") {
        handleFsStat(rsp, params);
    } else if (method == "fs.statBatch") {
        handleFsStatBatch(rsp, params);
    } else if (method == "fs.writeFile") {
        handleFsWriteFile(rsp, params);
    } else if (method == "fs.mkdir") {
        handleFsMkdir(rsp, params);
    } else if (method == "fs.delete") {
        handleFsDelete(rsp, params);
    } else if (method == "fs.rename") {
        handleFsRename(rsp, params);
    } else if (method == "fs.copy") {
        handleFsCopy(rsp, params);
    } else if (method == "fs.chmod") {
        handleFsChmod(rsp, params);
    } else if (method == "fs.selftest") {
        handleFsSelftest(rsp, params);
    } else if (method == "logs.tail") {
        handleLogsTail(rsp, params);
    } else if (method == "index.create") {
        handleIndexCreate(rsp, params);
    } else if (method == "index.run") {
        handleIndexRun(rsp, params);
    } else if (method == "index.destroy") {
        handleIndexDestroy(rsp, params);
    } else if (method == "watch.head") {
        handleWatchHead(rsp, params);
    } else if (method == "watch.tree") {
        handleWatchTree(rsp, params);
    } else if (method == "git.clone") {
        handleGitClone(rsp, params);
    } else if (method == "git.fetch") {
        handleGitFetch(rsp, params);
    } else if (method == "git.ensureRepository") {
        handleEnsureRepository(rsp, params);
    } else if (method == "cred.provide") {
        handleCredProvide(rsp, params);
    } else if (method == "cred.selftest") {
        handleCredSelftest(rsp, params);
    } else if (method == "diffcache.get") {
        handleDiffCacheGet(rsp, params);
    } else if (method == "diffcache.put") {
        handleDiffCachePut(rsp, params);
    } else if (method == "diffcache.prune") {
        handleDiffCachePrune(rsp, params);
    } else {
        rsp.error(kNotFound, "unknown method: " + method);
    }
}

// ---- Work queue + worker pool ----------------------------------------

struct Job {
    json id;
    std::string idKey;
    std::string method;
    json params;
    Lane lane;
};

// Plan defaults (Agent-side rate control): global cap 16 worker threads;
// per-lane in-flight caps interactive=unbounded, normal=8, bulk=2. With
// a 16-thread pool that leaves >=6 threads always free for interactive
// even with normal+bulk saturated (reserved interactive capacity).
constexpr int kPoolSize    = 16;
constexpr int kNormalSlots = 8;
constexpr int kBulkSlots   = 2;

class WorkQueue {
public:
    void push(Job j) {
        {
            std::lock_guard<std::mutex> l(m_);
            q_[static_cast<int>(j.lane)].push_back(std::move(j));
        }
        cv_.notify_one();
    }

    // Block until a runnable job is available, honoring per-lane caps
    // and strict interactive>normal>bulk priority. Returns false only
    // when stopped and fully drained.
    bool pop(Job& out) {
        std::unique_lock<std::mutex> l(m_);
        while (true) {
            int lane = pickRunnableLocked();
            if (lane >= 0) {
                out = std::move(q_[lane].front());
                q_[lane].pop_front();
                ++active_[lane];
                return true;
            }
            if (stop_ && emptyLocked()) return false;
            cv_.wait(l);
        }
    }

    void finish(Lane lane) {
        {
            std::lock_guard<std::mutex> l(m_);
            --active_[static_cast<int>(lane)];
        }
        // A freed slot may make a capped lane runnable for a waiter.
        cv_.notify_all();
    }

    void stop() {
        {
            std::lock_guard<std::mutex> l(m_);
            stop_ = true;
        }
        cv_.notify_all();
    }

    // Snapshot of per-lane queued/active depth for meta.stat.
    json stat() {
        std::lock_guard<std::mutex> l(m_);
        auto lane = [&](int i) {
            return json{{"queued", static_cast<int>(q_[i].size())},
                        {"active", active_[i]}};
        };
        return json{{"interactive", lane(0)},
                    {"normal", lane(1)},
                    {"bulk", lane(2)}};
    }

private:
    int cap(int lane) const {
        if (lane == static_cast<int>(Lane::Normal)) return kNormalSlots;
        if (lane == static_cast<int>(Lane::Bulk))   return kBulkSlots;
        return kPoolSize;  // interactive: effectively unbounded
    }
    bool emptyLocked() const {
        for (int i = 0; i < kLaneCount; ++i)
            if (!q_[i].empty()) return false;
        return true;
    }
    // Highest-priority lane that has work AND a free slot, else -1.
    int pickRunnableLocked() const {
        for (int i = 0; i < kLaneCount; ++i) {
            if (!q_[i].empty() && active_[i] < cap(i)) return i;
        }
        return -1;
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::array<std::deque<Job>, kLaneCount> q_;
    std::array<int, kLaneCount> active_{};
    bool stop_ = false;
};

WorkQueue g_queue;

json queueStat() { return g_queue.stat(); }

void workerLoop() {
    Job job;
    while (g_queue.pop(job)) {
        Responder rsp{job.id, job.idKey, job.lane};
        // Queued-then-cancelled work dies before it starts (frees the
        // slot immediately for the next request in the lane).
        if (g_cancel.isCancelled(job.idKey)) {
            if (logOn(LogLevel::Info))
                logWrite(LogLevel::Info, logTag(job.id, job.lane) +
                         "cancelled before start method=" + job.method);
            rsp.error(kCancelled, "request cancelled");
        } else {
            if (logOn(LogLevel::Debug))
                logWrite(LogLevel::Debug, logTag(job.id, job.lane) + "req method=" +
                         job.method + " params=" +
                         dumpSafe(redactParams(job.params)));
            const auto t0 = std::chrono::steady_clock::now();
            try {
                dispatch(job.method, rsp, job.params);
            } catch (const std::exception& e) {
                rsp.error(kInternal, std::string("agent exception: ") + e.what());
            }
            if (logOn(LogLevel::Debug)) {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                logWrite(LogLevel::Debug, logTag(job.id, job.lane) + "done method=" +
                         job.method + " dur_ms=" + std::to_string(ms));
            }
        }
        g_cancel.forget(job.idKey);
        g_queue.finish(job.lane);
    }
}

// ---- Reader: classify, route to queue or cancel registry -------------

void handleIncoming(const std::string& frameBody) {
    json msg;
    try {
        msg = json::parse(frameBody);
    } catch (const std::exception& e) {
        if (logOn(LogLevel::Warn))
            logWrite(LogLevel::Warn, std::string("parse error: ") + e.what() +
                     " (frame " + std::to_string(frameBody.size()) + "B)");
        sendNullIdError(kInvalidRequest, std::string("invalid JSON: ") + e.what());
        return;
    }

    auto methodIt = msg.find("method");
    const bool hasMethod = methodIt != msg.end() && methodIt->is_string();
    const bool hasId = msg.contains("id") && !msg.at("id").is_null();

    // Notification (no id). $/cancelRequest and index.cancel are actioned.
    if (!hasId) {
        const std::string m = hasMethod ? methodIt->get<std::string>() : "";
        if (m == "$/cancelRequest") {
            if (auto p = msg.find("params");
                p != msg.end() && p->contains("id") && !p->at("id").is_null()) {
                g_cancel.cancel(p->at("id").dump());
                if (logOn(LogLevel::Info))
                    logWrite(LogLevel::Info, "cancel-request id=" +
                             p->at("id").dump());
            }
        } else if (m == "index.cancel") {
            if (auto p = msg.find("params");
                p != msg.end() && p->contains("indexerId") &&
                p->at("indexerId").is_string()) {
                const std::string id = p->at("indexerId").get<std::string>();
                if (IndexerEntry* e = indexerById(id)) {
                    e->cancelled.store(true);
                    grc_indexer_cancel(e->idx);
                    if (logOn(LogLevel::Info))
                        logWrite(LogLevel::Info, "index.cancel id=" + id);
                }
            }
        } else if (m == "watch.stop") {
            if (auto p = msg.find("params");
                p != msg.end() && p->contains("watchId") &&
                p->at("watchId").is_string()) {
                stopWatch(p->at("watchId").get<std::string>());
            }
        } else if (m == "lsp.tunnelSend") {
            if (auto p = msg.find("params"); p != msg.end()) {
                tunnelSend(*p);
            }
        }
        return;  // other notifications ignored
    }

    const json id = msg.at("id");
    if (!hasMethod) {
        Responder rsp{id, id.dump(), Lane::Normal};
        rsp.error(kInvalidRequest, "missing string 'method'");
        return;
    }
    const std::string method = methodIt->get<std::string>();
    const json params = msg.contains("params") ? msg.at("params") : json::object();

    Lane lane = defaultLaneFor(method);
    if (auto it = msg.find("lane"); it != msg.end() && it->is_string()) {
        lane = laneFromString(it->get<std::string>(), lane);
    }
    g_queue.push(Job{id, id.dump(), method, params, lane});
}

}  // namespace

// ---- Startup options -------------------------------------------------
//
// The agent is configured two ways: flags on the exec line, and a
// config file streamed to the host alongside the binary. Both feed the
// SAME table below -- a setting that works one way works the other,
// and neither can quietly gain an option the other lacks.

struct StartupOptions;
bool applyConfigFile(const std::string& path, StartupOptions& opts);

struct StartupOptions {
    std::string logPath;
    LogLevel logLevel = LogLevel::Info;   // default once --log is given
    std::vector<std::string> allowedRoots;
};

bool optionIsBoolean(const std::string& key) {
    return key == "allow-write" || key == "git-exec-editor" ||
           key == "scrutiny-managed";
}

// Apply one setting. Returns false with a reason for anything unknown;
// callers warn rather than exit, so one stale line in a shared config
// file cannot stop an agent from starting.
bool applyOption(const std::string& key, const std::string& value,
                 StartupOptions& opts, std::string& err) {
    if (key == "log") { opts.logPath = value; return true; }
    if (key == "log-level") { opts.logLevel = parseLogLevel(value); return true; }
    if (key == "allow-root") { opts.allowedRoots.push_back(value); return true; }
    if (key == "allow-write") {
        g_allowWrite = !(value == "false" || value == "no" || value == "0");
        return true;
    }
    if (key == "scrutiny-managed") {
        g_scrutinyManaged = !(value == "false" || value == "no" || value == "0");
        return true;
    }
    if (key == "git-exec") { g_gitExecAllowed.push_back(value); return true; }
    if (key == "git-exec-editor") {
        g_gitExecEditors = !(value == "false" || value == "no" || value == "0");
        return true;
    }
    if (key == "git-exec-config") {
        g_gitExecConfigKeys.push_back(asciiLower(value));
        return true;
    }
    if (key == "git-exec-preset") {
        if (value == "read-only" || value == "magit") {
            for (const char* sub : kGitExecReadOnly)
                g_gitExecAllowed.emplace_back(sub);
            g_gitExecReadForms = true;
        }
        if (value == "magit") {
            for (const char* sub : kGitExecMagit)
                g_gitExecAllowed.emplace_back(sub);
            g_gitExecEditors = true;
        }
        if (value != "read-only" && value != "magit") {
            err = "unknown git-exec-preset '" + value +
                  "' (read-only|magit); ignoring";
            return false;
        }
        return true;
    }
    if (key == "config") return applyConfigFile(value, opts);
    err = "unknown option '" + key + "'; ignoring";
    return false;
}

void configWarning(const std::string& text) {
    std::fprintf(stderr, "scrutiny-agent: %s\n", text.c_str());
    g_configWarnings.push_back(text);
}

// A config file is `key = value`, one per line, `#` to end of line for
// comments. Repeatable keys (allow-root, git-exec) accumulate. A bare
// `key` means true, for the booleans.
//
// The language-server settings, `lsp-server <language> = <command>` and
// `lsp-args <language> = <flags>`, go to the core
// (grc_lsp_settings_apply). They alone may also appear under a
// `[<path>]` section line, which applies them to workspaces at or under
// that path until the next section or the end of the file; an agent
// that predates them warns about the keys and ignores them, so it never
// applies a section's settings globally.
//
// Deliberately not JSON: this is written by hand and read by humans
// deciding what a machine may touch.
bool applyConfigFile(const std::string& path, StartupOptions& opts) {
    const std::string resolved = resolveRoot(path);
    std::ifstream in(resolved);
    if (!in) {
        std::fprintf(stderr, "scrutiny-agent: cannot read config %s\n",
                     resolved.c_str());
        g_configUnreadable.push_back(resolved);
        return true;   // not fatal: the exec line may carry everything
    }
    auto trim = [](std::string& text) {
        const char* ws = " \t\r\n";
        const auto begin = text.find_first_not_of(ws);
        if (begin == std::string::npos) { text.clear(); return; }
        text = text.substr(begin, text.find_last_not_of(ws) - begin + 1);
    };
    std::string line;
    std::string section;   // the current [path], "" before any
    int lineNo = 0;
    while (std::getline(in, line)) {
        ++lineNo;
        if (auto hash = line.find('#'); hash != std::string::npos)
            line.erase(hash);
        trim(line);
        if (line.empty()) continue;
        const std::string where = resolved + ":" + std::to_string(lineNo);
        if (line.front() == '[') {
            if (line.back() != ']') {
                configWarning(where + ": a section line is [<path>]; ignoring the lines under it");
                section = "\x1f";   // nothing applies until a good one
                continue;
            }
            section = line.substr(1, line.size() - 2);
            trim(section);
            if (section.empty()) {
                configWarning(where + ": empty [path] section; ignoring the lines under it");
                section = "\x1f";
            }
            continue;
        }
        std::string key = line, value = "true";
        const auto eq = line.find('=');
        if (eq != std::string::npos) {
            key = line.substr(0, eq);
            value = line.substr(eq + 1);
            trim(key);
            trim(value);
        }
        if (section == "\x1f") {
            configWarning(where + ": under a malformed section; ignoring");
            continue;
        }
        if (grc_lsp_settings_is_key(key.c_str())) {
            if (eq == std::string::npos) {
                configWarning(where + ": " + key + " needs `= <value>'; ignoring");
                continue;
            }
            char* lspErr = nullptr;
            if (!grc_lsp_settings_apply(section.c_str(), key.c_str(), value.c_str(),
                                        where.c_str(), &lspErr)) {
                configWarning(where + ": " + (lspErr ? lspErr : "invalid") + "; ignoring");
            }
            if (lspErr != nullptr) grc_free_string(lspErr);
            continue;
        }
        if (!section.empty()) {
            configWarning(where + ": only the lsp-* settings may appear under [" +
                          section + "]; ignoring " + asciiLower(key));
            continue;
        }
        std::string err;
        if (!applyOption(asciiLower(key), value, opts, err)) {
            configWarning(where + ": " + err);
        }
    }
    std::fprintf(stderr, "scrutiny-agent: config: %s\n", resolved.c_str());
    g_configLoaded.push_back(resolved);
    return true;
}

int main(int argc, char** argv) {
    // askpass mode: git invoked us as `$GIT_ASKPASS "<prompt>"` with
    // SCRUTINY_CRED_SOCK set (the credential broker). Handle and exit
    // before anything else -- this is a short-lived child, not the
    // server.
    if (const char* sock = ::getenv("SCRUTINY_CRED_SOCK");
        sock != nullptr && argc == 2 &&
        std::strcmp(argv[1], "--version") != 0 &&
        std::strcmp(argv[1], "--rpc-stdio") != 0) {
        return askpassMain(sock, argv[1]);
    }

    // The Mac launches us as `scrutiny-agent --rpc-stdio`. Accept it (and
    // bare invocation) so the bootstrap exec line is stable. The Phase-3
    // RemoteHost config drives `--log <path>` / `--log-level <lvl>` on
    // the bootstrap exec line; default is no logging (off).
    //
    // `--allow-root <path>` (repeatable) narrows the fs sandbox: every
    // path passed to fs.readFile / fs.listDirectory must, after
    // symlink resolution, lie inside one of these roots. Relative
    // values anchor under $HOME (same convention as the cache/clone
    // roots). If no --allow-root is given the floor is $HOME.
    StartupOptions opts;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--version") == 0) {
            // Also the client's post-install verification probe: it
            // proves the file execs, that dynamic linking resolved,
            // and that the binary is the version that was intended --
            // all before a single protocol frame is sent.
            std::printf("%s proto %d\n", kAgentVersion, kProtocolVersion);
            return 0;
        }
        if (std::strcmp(argv[i], "--help") == 0 ||
            std::strcmp(argv[i], "-h") == 0) {
            std::printf(
                "scrutiny-agent %s (protocol %d)\n"
                "\n"
                "The remote backend for Scrutiny. Speaks JSON-RPC 2.0 over\n"
                "LSP-style Content-Length framing on stdin/stdout; a client\n"
                "spawns it over ssh/tsh/kubectl-exec and talks to it there.\n"
                "Not interactive -- running it by hand just waits on stdin.\n"
                "\n"
                "Usage: scrutiny-agent --rpc-stdio [options]\n"
                "\n"
                "  --config <path>          read options from a file\n"
                "                           (key = value, # comments)\n"
                "  --allow-root <path>      filesystem sandbox root; repeatable.\n"
                "                           Relative paths anchor under $HOME.\n"
                "                           Defaults to $HOME.\n"
                "  --allow-write            serve the fs write methods\n"
                "                           (off by default: read-only)\n"
                "  --git-exec <subcommand>  allow one git subcommand via\n"
                "                           git.exec; repeatable\n"
                "  --git-exec-preset <name> read-only | magit\n"
                "  --git-exec-config <key>  extra `-c' key git.exec may set\n"
                "  --scrutiny-managed       config-file key: Scrutiny wrote the file\n"
                "                           and rewrites it from its settings; absent\n"
                "                           or false, the file is the host's and\n"
                "                           Scrutiny only reads it\n"
                "  --log <path>             write a log file\n"
                "  --log-level <level>      off|error|warn|info|debug|trace\n"
                "  --version                print '<version> proto <n>'\n"
                "  --help                   this text\n"
                "\n"
                "Config file only (no flag):\n"
                "  lsp-server <lang> = <command>  the server to run, a binary or a\n"
                "                           whole command (`nix develop -c clangd');\n"
                "                           empty = the built-in one\n"
                "  lsp-args <lang> = <flags>      flags added after the built-in ones\n"
                "  lsp-busy-retry <lang> = <seconds>  how long a lookup re-asks a\n"
                "                           server that says it is still loading\n"
                "                           (default 180)\n"
                "  lsp-quiet-retry <lang> = <seconds>  for how long after its start\n"
                "                           a server that reports nothing has\n"
                "                           empty answers re-asked (default 5)\n"
                "  lsp-start-timeout <lang> = <seconds>  the server's first\n"
                "                           answer (default 120)\n"
                "  lsp-request-timeout <lang> = <seconds>  any later request\n"
                "                           (default 30)\n"
                "  lsp-prepare-timeout <lang> = <seconds>  generating a compile\n"
                "                           database with cmake (default 60)\n"
                "  [<path>]                 later lsp-* lines apply to\n"
                "                           workspaces at or under <path> (deepest\n"
                "                           wins). <lang>: c, cpp, go, haskell,\n"
                "                           java, javascript, kotlin, python,\n"
                "                           ruby, rust, swift, typescript. Words\n"
                "                           split like sh; no\n"
                "                           expansion.\n"
                "\n"
                "Every option has a config-file key of the same name without\n"
                "the leading dashes. See docs/protocol.md for the wire API.\n",
                kAgentVersion, kProtocolVersion);
            return 0;
        }
        const std::string flag = argv[i];
        if (flag.rfind("--", 0) != 0) continue;   // --rpc-stdio, stray words
        const std::string key = flag.substr(2);
        if (key == "rpc-stdio") continue;
        // Booleans take no value; everything else consumes the next
        // argument. One table drives this and the config file both, so
        // the two can never drift apart.
        const bool wantsValue = !optionIsBoolean(key);
        std::string value = "true";
        if (wantsValue) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "scrutiny-agent: %s needs a value\n",
                             flag.c_str());
                continue;
            }
            value = argv[++i];
        }
        std::string err;
        if (!applyOption(key, value, opts, err)) {
            configWarning(flag + ": " + err);
        }
    }
    const std::string wantLogPath = opts.logPath;
    const LogLevel wantLogLevel = opts.logLevel;
    std::vector<std::string>& rawAllowedRoots = opts.allowedRoots;
    if (!wantLogPath.empty() && wantLogLevel != LogLevel::Off) {
        g_logPath = wantLogPath;
        g_logLevel.store(static_cast<int>(wantLogLevel),
                         std::memory_order_relaxed);
    }
    // Canonicalize the configured roots. A path that doesn't resolve
    // gets dropped with a stderr warning (rather than crashing): leaving
    // it in would deny *every* operation against that intended root.
    {
        std::vector<std::string> roots;
        for (const auto& raw : rawAllowedRoots) {
            std::string anchored = resolveRoot(raw);
            while (anchored.size() > 1 && anchored.back() == '/') anchored.pop_back();
            char real[4096];
            if (::realpath(anchored.c_str(), real) != nullptr) {
                roots.emplace_back(real);
                if (anchored != real &&
                    std::find(g_allowedRootsAsGiven.begin(), g_allowedRootsAsGiven.end(),
                              anchored) == g_allowedRootsAsGiven.end())
                    g_allowedRootsAsGiven.push_back(anchored);
            } else {
                std::fprintf(stderr,
                    "scrutiny-agent: --allow-root %s does not resolve "
                    "(%s); ignoring\n", raw.c_str(), std::strerror(errno));
            }
        }
        if (roots.empty()) {
            const char* h = ::getenv("HOME");
            if (h != nullptr && *h != '\0') {
                char real[4096];
                if (::realpath(h, real) != nullptr) {
                    roots.emplace_back(real);
                }
            }
        }
        // Dedup (stable). Two --allow-root args resolving to the same
        // canonical path -> one entry; preserves caller order otherwise.
        std::vector<std::string> uniq;
        for (auto& r : roots) {
            if (std::find(uniq.begin(), uniq.end(), r) == uniq.end())
                uniq.emplace_back(std::move(r));
        }
        g_allowedRoots = std::move(uniq);
        std::fprintf(stderr, "scrutiny-agent: fs sandbox roots:");
        if (g_allowedRoots.empty()) {
            std::fprintf(stderr, " <none -- every fs call will be denied>");
        } else {
            for (const auto& r : g_allowedRoots)
                std::fprintf(stderr, " %s", r.c_str());
        }
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
    }
    for (const char* key : kGitExecConfigDefaults)
        g_gitExecConfigKeys.emplace_back(key);
    {
        std::vector<std::string> uniq;
        for (auto& sub : g_gitExecAllowed) {
            if (std::find(uniq.begin(), uniq.end(), sub) == uniq.end())
                uniq.emplace_back(std::move(sub));
        }
        std::sort(uniq.begin(), uniq.end());
        g_gitExecAllowed = std::move(uniq);
        std::fprintf(stderr, "scrutiny-agent: fs writes: %s\n",
                     g_allowWrite ? "enabled (--allow-write)"
                                  : "disabled (read-only)");
        std::fprintf(stderr, "scrutiny-agent: git.exec:");
        if (g_gitExecAllowed.empty()) {
            std::fprintf(stderr, " disabled");
        } else {
            for (const auto& sub : g_gitExecAllowed)
                std::fprintf(stderr, " %s", sub.c_str());
        }
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
    }
    g_startTime = std::chrono::steady_clock::now();

    // Resolve our own absolute path: git's GIT_ASKPASS must be an
    // executable path, and we re-exec THIS binary as the askpass child.
    {
        char buf[4096];
#if defined(__linux__)
        ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (n > 0) { buf[n] = '\0'; g_selfExe = buf; }
#elif defined(__APPLE__)
        uint32_t sz = sizeof(buf);
        if (_NSGetExecutablePath(buf, &sz) == 0) {
            char real[4096];
            g_selfExe = ::realpath(buf, real) ? real : buf;
        }
#endif
        if (g_selfExe.empty() && argc > 0) {
            char real[4096];
            g_selfExe = ::realpath(argv[0], real) ? real : argv[0];
        }
    }

    // A dead transport must not kill us mid-write; the writer detects
    // the short write and stops, then we exit cleanly.
    ::signal(SIGPIPE, SIG_IGN);

    // One-time libgit2 init on THIS thread (constructs git-manipulation's
    // magic-static single-threaded) BEFORE any worker exists, then decide
    // whether git work needs serialization. After this, a threadsafe
    // libgit2 lets distinct per-request repos run fully in parallel.
    gm_global_init();
    const bool gitThreadsafe = gm_libgit2_threadsafe();
    g_serializeGit.store(!gitThreadsafe, std::memory_order_relaxed);
    std::fprintf(stderr,
        "scrutiny-agent: libgit2 threads=%s; git lane=%s\n",
        gitThreadsafe ? "yes" : "no",
        gitThreadsafe ? "parallel (per-request repo)" : "serialized (fallback)");
    std::fflush(stderr);

    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, std::string("agent start version=") +
                 kAgentVersion + " proto=" + std::to_string(kProtocolVersion) +
                 " pool=" + std::to_string(kPoolSize) + " libgit2_threads=" +
                 (gitThreadsafe ? "yes" : "no") + " logLevel=" +
                 logLevelName(g_logLevel.load(std::memory_order_relaxed)));

    g_writer.start();
    std::vector<std::thread> pool;
    pool.reserve(kPoolSize);
    for (int i = 0; i < kPoolSize; ++i) pool.emplace_back(workerLoop);

    // Reader loop (this thread). Reads frames, classifies, routes.
    // Only EOF ends the session: a malformed header block is reported
    // and skipped, exactly as a malformed JSON body is, so one bad line
    // on the pipe cannot take down a long-lived connection.
    while (true) {
        FrameRead frame = readFrame();
        if (frame.status == FrameStatus::Eof) break;  // transport closed
        if (frame.status == FrameStatus::Malformed) {
            if (!frame.reason.empty()) {
                if (logOn(LogLevel::Warn))
                    logWrite(LogLevel::Warn, "framing error: " + frame.reason);
                sendNullIdError(kInvalidRequest, frame.reason);
            }
            continue;
        }
        handleIncoming(frame.body);
    }

    // Shutdown: no more input. Let workers drain the queue and finish
    // in-flight jobs, then stop the single writer (flushing what it can).
    if (logOn(LogLevel::Info))
        logWrite(LogLevel::Info, "shutdown: stdin EOF (transport closed); "
                 "draining workers");
    g_queue.stop();
    for (auto& t : pool) t.join();
    // Stop all HEAD and tree watches (joins their Core threads) BEFORE
    // the writer exits, so no watcher thread can enqueue onto a stopped
    // writer.
    {
        std::vector<std::string> ids;
        {
            std::lock_guard<std::mutex> g(g_watchMu);
            for (auto& kv : g_watches) ids.push_back(kv.first);
        }
        for (const auto& id : ids) stopWatch(id);
    }
    // Kill + join every LSP tunnel (their reader threads enqueue final
    // lsp.tunnelClosed frames, so this must precede the writer stop).
    shutdownTunnels();
    // End the language servers rather than leave them to notice: jdtls
    // keeps its JVM for half a minute after its stdin closes.
    for (auto& [key, session] : g_lspSessions) grc_lsp_client_destroy(session->client);
    g_dirWatcher.stop();
    g_writer.stop();
    return 0;
}
