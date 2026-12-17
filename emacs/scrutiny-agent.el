;;; scrutiny-agent.el --- Client for the scrutiny-agent remote backend  -*- lexical-binding: t; -*-

;; Author: Lally Singh
;; URL: https://github.com/five-rivers/scrutiny-agent
;; Version: 0.2.6
;; Package-Requires: ((emacs "29.1"))
;;
;; 29.1 is the PACKAGE's floor, because scrutiny-agent-ui.el uses
;; `defvar-keymap' and scrutiny-agent-eglot.el needs eglot, both 29.1.
;; This file on its own runs on 28.1.
;; Keywords: tools, processes

;; This file is part of scrutiny-agent (GPLv3).

;;; Commentary:

;; Connects Emacs to a scrutiny-agent running on a remote host over a
;; user-supplied stdio transport (ssh / ssh -J / tsh / kubectl exec /
;; a local shell).  One persistent, multiplexed JSON-RPC channel per
;; host carries everything -- which is the whole point on links where
;; connection establishment is expensive (Teleport, jump hosts).
;;
;; The wire protocol is docs/protocol.md in the scrutiny-agent repo:
;; JSON-RPC 2.0 over LSP-style Content-Length frames, plus three
;; agent-specific mechanisms this client implements: `rpc.chunk'
;; reassembly for over-cap responses, the cred.request/cred.provide
;; credential broker, and the lsp.tunnel* raw-LSP envelope (see
;; scrutiny-agent-eglot.el for the eglot integration built on it).
;;
;; Connecting bootstraps the agent binary if needed: the remote's
;; OS/arch is probed over the pipe, the matching release binary is
;; downloaded locally (or taken from :local-binary), streamed across
;; as base64 inside a quoted heredoc, hash-gated with sha256, and
;; exec'd.  No scp, no second channel.
;;
;; Minimal setup:
;;
;;   (setq scrutiny-agent-hosts
;;         '(("devbox" :transport "tsh ssh devbox sh")))
;;   M-x scrutiny-agent-connect
;;
;; See emacs/README.md for eglot wiring.

;;; Code:

(require 'cl-lib)
(require 'subr-x)

(defgroup scrutiny-agent nil
  "Client for the scrutiny-agent remote backend."
  :group 'tools
  :prefix "scrutiny-agent-")

(defcustom scrutiny-agent-hosts nil
  "Alist of remote hosts: (NAME . PLIST).
NAME is a string (matched against TRAMP host names by the eglot
integration).  PLIST keys:

  :transport     (required) shell command whose stdin/stdout reach a
                 POSIX shell on the remote, e.g. \"ssh devbox\",
                 \"tsh ssh devbox sh\", \"kubectl exec -i pod -- sh\", or
                 just \"sh\" for a local agent.  The shell must be on
                 pipes: Teleport gives a plain \"tsh ssh devbox\" a
                 terminal, which the bootstrap detects and refuses.
  :install-dir   remote directory for the agent binary and its config,
                 a shell expression (default
                 `scrutiny-agent-install-dir').
  :agent-args    list of extra agent argv strings, e.g.
                 (\"--allow-root\" \"src\" \"--log\" \"agent.log\").
  :local-binary  a locally built agent binary to stream instead of
                 downloading a release.  A string uses that file for
                 this host; an alist keyed by architecture --
                 ((\"x86_64\" . PATH) (\"aarch64\" . PATH)) -- picks by
                 the arch probed on the remote.
  :config        agent config file contents to install on this host,
                 overriding `scrutiny-agent-default-config'.  Nil
                 sends none."
  :type '(alist :key-type string :value-type plist))

(defcustom scrutiny-agent-binary-version "0.2.6"
  "Release version of the agent binary to bootstrap onto remotes."
  :type 'string)

(defvar scrutiny-agent-after-connect-hook nil
  "Hook run after a connection is established.
Each function is called with one argument: the host name (string).")

(defcustom scrutiny-agent-release-url-format
  "https://github.com/five-rivers/scrutiny-agent/releases/download/v%s/scrutiny-agent-%s-%s"
  "Format for release-asset URLs: version, version, arch."
  :type 'string)

(defcustom scrutiny-agent-download-releases t
  "Whether to fetch a missing agent binary from the published releases.
Nil keeps every connection offline: a binary must already be in
`scrutiny-agent-cache-directory' (put there by
`scripts/build-agents.sh') or named by `:local-binary'."
  :type 'boolean)

(defconst scrutiny-agent--source-directory
  (file-name-directory (or load-file-name buffer-file-name
                           (locate-library "scrutiny-agent") ""))
  "Directory this file was loaded from.
Captured at load time: a released package ships the agent binaries in
a `bin/' subdirectory beside the Lisp, and that is where an installed
package finds them without any network.")

(defcustom scrutiny-agent-bundled-binary-directory
  (and scrutiny-agent--source-directory
       (expand-file-name "bin" scrutiny-agent--source-directory))
  "Directory holding agent binaries shipped with this package.
Searched before `scrutiny-agent-cache-directory', so a package
installed from a release connects offline on the first try."
  :type '(choice (const :tag "None" nil) directory))

(defcustom scrutiny-agent-cache-directory
  (expand-file-name "scrutiny-agent" user-emacs-directory)
  "Directory caching downloaded agent binaries."
  :type 'directory)

(defcustom scrutiny-agent-credential-function
  (lambda (prompt) (read-passwd (format "scrutiny-agent %s " prompt)))
  "Function answering an agent `cred.request' PROMPT with a secret.
Called with the git prompt string (e.g. \"Password for ...\"); its
return value is sent back via `cred.provide'.  Returning an empty
string fails the underlying git operation."
  :type 'function)

(defvar scrutiny-agent-notification-functions nil
  "Abnormal hook run for every agent notification this client receives.
Each function is called with (CONN METHOD PARAMS).  The client
handles `rpc.chunk', `cred.request' and the `lsp.tunnel*' family
itself; those are dispatched first and are not offered here.  The
remaining ones -- `watch.headChanged', `watch.treeChanged',
`index.progress' -- are how the agent tells a client that remote
state moved, so a UI can react instead of polling.")

(defvar scrutiny-agent-notification-handlers nil
  "Alist of (METHOD . FUNCTION) for notifications with a dedicated consumer.
FUNCTION is called with (CONN PARAMS).  Unlike
`scrutiny-agent-notification-functions' these are dispatched without
being written to the log: `fs.changed' arrives whenever a watched
directory changes, and a log line apiece would bury everything else.")

(defvar scrutiny-agent-disconnect-functions nil
  "Abnormal hook run with the host NAME when its connection goes away.
Whatever a layer has cached on the strength of the connection being
up -- watched directory listings above all -- stops being true at
that moment, and this is where it finds out.")

(defconst scrutiny-agent-protocol-version 1)
(defconst scrutiny-agent--tunnel-chunk (* 32 1024)
  "Max raw bytes per lsp.tunnelSend notification (protocol convention).")

;; ---------------------------------------------------------------------
;; Connection object
;; ---------------------------------------------------------------------

(cl-defstruct (scrutiny-agent--conn (:constructor scrutiny-agent--conn-make))
  name process
  (buffer (string-to-unibyte ""))  ; unibyte read accumulator
  (next-id 0)
  (pending (make-hash-table :test #'eql))   ; id -> callback (RESULT ERR)
  (chunks (make-hash-table :test #'equal))  ; id-key -> reversed data list
  (tunnels (make-hash-table :test #'equal)) ; tunnelId -> tunnel struct
  (orphans (make-hash-table :test #'equal)) ; tunnelId -> early events
  capabilities agent-version frame-cap
  features                   ; optional behaviors, from meta.hello
  facts)                     ; fileSystemAccess plist from meta.hello, or nil

(defvar scrutiny-agent--connections (make-hash-table :test #'equal)
  "Live connections, keyed by host NAME.")

(defun scrutiny-agent--log (conn format &rest args)
  "Append a line to the host's log buffer (never hidden; always kept)."
  (let ((buf (get-buffer-create
              (format "*scrutiny-agent-log[%s]*"
                      (if conn (scrutiny-agent--conn-name conn) "?")))))
    (with-current-buffer buf
      (goto-char (point-max))
      (insert (format-time-string "%H:%M:%S ")
              (apply #'format format args) "\n"))))

;; ---------------------------------------------------------------------
;; Framing (pure; unit-tested)
;; ---------------------------------------------------------------------

(defun scrutiny-agent--frame (payload)
  "Wire bytes (unibyte) for one JSON-RPC PAYLOAD (a plist)."
  (let ((body (encode-coding-string (json-serialize payload) 'utf-8)))
    (concat (format "Content-Length: %d\r\n\r\n" (length body)) body)))

(defun scrutiny-agent--header-length (header)
  "The Content-Length declared in HEADER, or nil if it declares none.
Matched case-insensitively: the header spelling varies between LSP
implementations, and rejecting a frame over its capitalization would
end a session for a cosmetic reason."
  (let ((lines (split-string header "\r\n"))
        (found nil))
    (while (and lines (not found))
      (when (string-match "^[Cc]ontent-[Ll]ength: *\\([0-9]+\\)" (car lines))
        (setq found (string-to-number (match-string 1 (car lines)))))
      (setq lines (cdr lines)))
    found))

(defun scrutiny-agent--parse-frames (buffer)
  "Extract complete frames from unibyte BUFFER string.
Return (MESSAGES . REMAINING) where MESSAGES is a list of parsed
JSON plists in arrival order."
  (let (messages)
    ;; Tolerate stray newline bytes between the bootstrap dialogue and
    ;; the first frame (a trailing echo terminator can race the filter
    ;; swap). Anything else before a header is a hard error below.
    (setq buffer (string-trim-left buffer "[\r\n]+"))
    (catch 'done
      (while t
        (let ((hdr-end (string-search "\r\n\r\n" buffer)))
          (unless hdr-end (throw 'done nil))
          (let ((len (scrutiny-agent--header-length
                      (substring buffer 0 hdr-end))))
            (unless len
              ;; A header block without Content-Length is unrecoverable.
              (error "Scrutiny-agent: malformed frame header %S"
                     (substring buffer 0 hdr-end)))
            (when (< (length buffer) (+ hdr-end 4 len))
              (throw 'done nil))
            (let ((body (substring buffer (+ hdr-end 4) (+ hdr-end 4 len))))
              (setq buffer (substring buffer (+ hdr-end 4 len)))
              (push (json-parse-string (decode-coding-string body 'utf-8)
                                       :object-type 'plist
                                       :null-object nil
                                       :false-object :json-false)
                    messages))))))
    (cons (nreverse messages) buffer)))

(defun scrutiny-agent--split-bytes (bytes n)
  "Split unibyte string BYTES into a list of chunks of at most N bytes."
  (let (out (off 0) (len (length bytes)))
    (while (< off len)
      (push (substring bytes off (min len (+ off n))) out)
      (setq off (+ off n)))
    (nreverse out)))

;; ---------------------------------------------------------------------
;; rpc.chunk reassembly (pure; unit-tested)
;; ---------------------------------------------------------------------

(defun scrutiny-agent--chunk-key (id) (format "%s" id))

(defcustom scrutiny-agent-compress t
  "Whether to ask the agent to compress what it sends.

Nearly all of it is text -- JSON, source files, diffs, a language
server's completion lists -- which shrinks five to ten times, and
which the protocol otherwise makes a third LARGER by wrapping it in
base64.  On a link whose throughput is the constraint, that is the
difference between a completion popup arriving now and arriving
late.  Needs an Emacs built with zlib (nearly all are) and an agent
that offers it; otherwise it is simply not used."
  :type 'boolean)

(defun scrutiny-agent--inflate (bytes)
  "Decompress the zlib stream in unibyte string BYTES."
  (with-temp-buffer
    (set-buffer-multibyte nil)
    (insert bytes)
    (unless (zlib-decompress-region (point-min) (point-max))
      (error "Scrutiny-agent: could not decompress %d bytes" (length bytes)))
    (buffer-string)))

(defun scrutiny-agent--assemble-chunks (parts &optional encoding)
  "PARTS is a list of (SEQ . DATA) in any order; return the decoded
JSON-RPC envelope they carry, parsed as a plist.  ENCODING is the
`encoding' of the final envelope: \"deflate\" when the body was
compressed before it was chunked."
  (let* ((sorted (sort (copy-sequence parts)
                       (lambda (a b) (< (car a) (car b)))))
         (bytes (base64-decode-string (mapconcat #'cdr sorted ""))))
    (json-parse-string
     (decode-coding-string
      (if (equal encoding "deflate") (scrutiny-agent--inflate bytes) bytes)
      'utf-8)
     :object-type 'plist :null-object nil :false-object :json-false)))

;; ---------------------------------------------------------------------
;; Dispatch
;; ---------------------------------------------------------------------

(defun scrutiny-agent--filter (conn _proc output)
  (setf (scrutiny-agent--conn-buffer conn)
        (concat (scrutiny-agent--conn-buffer conn) output))
  (let* ((parsed (scrutiny-agent--parse-frames
                  (scrutiny-agent--conn-buffer conn))))
    (setf (scrutiny-agent--conn-buffer conn) (cdr parsed))
    (dolist (msg (car parsed))
      (scrutiny-agent--dispatch conn msg))))

(defun scrutiny-agent--dispatch (conn msg)
  (let ((method (plist-get msg :method))
        (id (plist-get msg :id)))
    (cond
     ;; Notifications and agent-side requests we answer.
     (method
      (pcase method
        ("rpc.chunk"
         (let* ((p (plist-get msg :params))
                (key (scrutiny-agent--chunk-key (plist-get p :id))))
           (push (cons (plist-get p :seq) (plist-get p :data))
                 (gethash key (scrutiny-agent--conn-chunks conn)))))
        ("cred.request"
         (scrutiny-agent--on-cred-request conn (plist-get msg :params)))
        ("lsp.tunnelRecv"
         (scrutiny-agent--on-tunnel-recv conn (plist-get msg :params)))
        ("lsp.tunnelClosed"
         (scrutiny-agent--on-tunnel-closed conn (plist-get msg :params)))
        ((guard (assoc method scrutiny-agent-notification-handlers))
         (condition-case err
             (funcall (cdr (assoc method scrutiny-agent-notification-handlers))
                      conn (plist-get msg :params))
           (error (scrutiny-agent--log
                   conn "handler for %s failed: %S" method err))))
        (_
         (scrutiny-agent--log conn "notification %s %S" method
                              (plist-get msg :params))
         ;; A handler that errors must not take down the reader.
         (condition-case err
             (run-hook-with-args 'scrutiny-agent-notification-functions
                                 conn method (plist-get msg :params))
           (error (scrutiny-agent--log
                   conn "notification handler for %s failed: %S"
                   method err))))))
     ;; Response.
     (id
      (let* ((result (plist-get msg :result))
             (err (plist-get msg :error))
             (cb (gethash id (scrutiny-agent--conn-pending conn))))
        (when (and (listp result) (eq (plist-get result :streamed) t))
          ;; Over-cap response: the real envelope arrived as chunks.
          (let* ((key (scrutiny-agent--chunk-key id))
                 (parts (gethash key (scrutiny-agent--conn-chunks conn)))
                 (envelope (scrutiny-agent--assemble-chunks
                            parts (plist-get result :encoding))))
            (remhash key (scrutiny-agent--conn-chunks conn))
            (setq result (plist-get envelope :result)
                  err (plist-get envelope :error))))
        (when cb
          (remhash id (scrutiny-agent--conn-pending conn))
          (funcall cb result err))))
     ;; Null-id error (agent rejected a malformed frame).
     (t (scrutiny-agent--log conn "null-id error: %S"
                             (plist-get msg :error))))))

(defun scrutiny-agent--send (conn payload)
  (process-send-string (scrutiny-agent--conn-process conn)
                       (scrutiny-agent--frame payload)))

(defun scrutiny-agent-notify (conn method params)
  "Send a notification to CONN."
  (scrutiny-agent--send conn (list :jsonrpc "2.0" :method method
                                   :params params)))

(defun scrutiny-agent-async-request (conn method params &optional callback)
  "Send request METHOD; CALLBACK gets (RESULT ERR).  Returns the id.

Plain `&optional' rather than a `cl-defun' keyword: Elsa cannot read
a `cl-defun' arglist, so every call to one is reported as a function
of unknown signature -- which was the single largest source of noise
in this package."
  (let ((id (cl-incf (scrutiny-agent--conn-next-id conn))))
    (puthash id (or callback #'ignore)
             (scrutiny-agent--conn-pending conn))
    (scrutiny-agent--send conn (list :jsonrpc "2.0" :id id :method method
                                     :params params))
    id))

;; A request and its answer are separate events, and on a slow link the
;; difference is everything: N questions asked one after another cost N
;; round trips, the same N asked together cost one.  The channel has
;; always been multiplexed; what was missing was a way for a caller to
;; send without waiting.  A FUTURE is that: `scrutiny-agent-send' returns
;; one immediately, `scrutiny-agent-await' blocks for its answer, and
;; any number may be in flight between the two.

(defun scrutiny-agent-send (conn method params &optional then)
  "Send request METHOD with PARAMS on CONN without waiting; return a future.
THEN, if non-nil, is called with (RESULT ERR) when the reply arrives,
before any waiter sees it -- the place to file the answer in a cache.
The future is a vector [DONE RESULT ERR METHOD ID]."
  (let ((future (vector nil nil nil method nil)))
    (aset future 4
          (scrutiny-agent-async-request
           conn method params
           (lambda (result err)
             (aset future 1 result)
             (aset future 2 err)
             (when then
               (condition-case e (funcall then result err)
                 (error (scrutiny-agent--log
                         conn "callback for %s failed: %S" method e))))
             (aset future 0 t))))
    future))

(defun scrutiny-agent-future-done-p (future)
  "Whether FUTURE has its answer."
  (aref future 0))

(defun scrutiny-agent-future-result (future)
  "FUTURE's result, or nil if it has none (yet, or because it failed)."
  (aref future 1))

(defun scrutiny-agent-future-error (future)
  "FUTURE's error plist (:code :message), or nil."
  (aref future 2))

(defun scrutiny-agent-await (conn future &optional timeout)
  "Block until FUTURE on CONN is answered and return its result.
TIMEOUT is in seconds, defaulting to 30.
Signals `scrutiny-agent-rpc-error' with (CODE MESSAGE) on an error
response, or a plain error on timeout/disconnect."
  (let* ((timeout (or timeout 30))
         (proc (scrutiny-agent--conn-process conn))
         (deadline (+ (float-time) timeout)))
    (while (and (not (aref future 0)) (process-live-p proc))
      (when (> (float-time) deadline)
        (error "Scrutiny-agent: timeout (%ss) waiting for %s"
               timeout (aref future 3)))
      (accept-process-output proc 0.05))
    (unless (aref future 0)
      (error "Scrutiny-agent: connection died during %s" (aref future 3)))
    (when (aref future 2)
      (signal 'scrutiny-agent-rpc-error
              (list (plist-get (aref future 2) :code)
                    (plist-get (aref future 2) :message))))
    (aref future 1)))

(defun scrutiny-agent-request (conn method params &optional timeout)
  "Send request METHOD with PARAMS and block for the result.
TIMEOUT is in seconds, defaulting to 30.
Signals `scrutiny-agent-rpc-error' with (CODE MESSAGE) on an error
response, or a plain error on timeout/disconnect."
  (scrutiny-agent-await conn (scrutiny-agent-send conn method params)
                        timeout))

(defun scrutiny-agent-feature-p (conn feature)
  "Whether CONN's agent advertises optional behavior FEATURE (a string)."
  (and (member feature (scrutiny-agent--conn-features conn)) t))

(define-error 'scrutiny-agent-rpc-error "Scrutiny-agent RPC error")

(defun scrutiny-agent-cancel (conn id)
  "Cancel in-flight request ID on CONN (wire-level $/cancelRequest)."
  (scrutiny-agent-notify conn "$/cancelRequest" (list :id id)))

(defun scrutiny-agent--on-cred-request (conn params)
  (let* ((prompt (or (plist-get params :prompt) ""))
         (value (condition-case e
                    (funcall scrutiny-agent-credential-function prompt)
                  (quit "")
                  (error (scrutiny-agent--log conn "cred function: %S" e)
                         ""))))
    (scrutiny-agent-async-request
     conn "cred.provide"
     (list :credId (plist-get params :credId) :value (or value "")))))

;; ---------------------------------------------------------------------
;; Bootstrap
;; ---------------------------------------------------------------------
;; Mirrors the documented bootstrap (docs/protocol.md, README): probe
;; OS/arch, hash-check the installed binary, stream the local copy as
;; base64 in a quoted heredoc on mismatch, verify sha256 remotely,
;; atomic-install, exec.  Every phase has a hard deadline and the whole
;; pre-exec transcript is kept in the host's log buffer.

(defconst scrutiny-agent-machine-aliases
  '(("x86_64" . "x86_64") ("amd64" . "x86_64") ("x64" . "x86_64")
    ("aarch64" . "aarch64") ("arm64" . "aarch64") ("armv8l" . "aarch64"))
  "`uname -m' spellings mapped to the architecture we name binaries by.
Different kernels and userlands disagree about what to call the same
machine -- amd64 and x86_64, arm64 and aarch64 -- so the raw string is
normalized before anything is selected with it.")

(defun scrutiny-agent--normalize-machine (uname-m)
  "The canonical architecture for a `uname -m' string, or nil."
  (cdr (assoc (downcase (or uname-m "")) scrutiny-agent-machine-aliases)))

(defun scrutiny-agent--arch-asset (uname-s uname-m)
  "Release-asset architecture for a remote reporting UNAME-S / UNAME-M.

Nil when no binary is published for that platform; the caller turns
that into an error naming what was found: `no binary is published
for this platform\' and `the binary is broken\' need different
answers."
  (when (string= uname-s "Linux")
    (scrutiny-agent--normalize-machine uname-m)))

(defun scrutiny-agent--probe-script ()
  "Shell command reporting the remote platform.

`uname -s' and `uname -m' only: both are POSIX, and both exist on
every system that could plausibly run this. Anything richer (`uname
-o', /etc/os-release, ldd --version) is GNU-specific or absent
somewhere that matters, and the verification step below establishes
empirically what a probe could only guess at -- whether the binary
we picked actually runs there."
  "echo __SCRA_PROBE__ $(uname -s) $(uname -m)")

(defun scrutiny-agent--verify-script (install-dir binary-name)
  "Shell command running the installed binary to prove it works.

`--version' is the no-op probe: it execs, exits 0, and prints the
identity, so one line answers three separate questions -- does the
file run at all (wrong architecture fails here with ENOEXEC), did
dynamic linking resolve (a missing libc or libsqlite3 fails here),
and is this the binary we think it is.

Output is flattened to one line and prefixed with the exit status,
so the client gets the failure reason rather than a timeout twenty
seconds later at the handshake."
  (format (concat "D=\"%s\"; B=\"$D/%s\"; "
                  "V=$(\"$B\" --version 2>&1); R=$?; "
                  "echo \"__SCRA_VERIFY__ $R $(echo \"$V\" | tr '\\n' ' ')\"")
          install-dir binary-name))

(defun scrutiny-agent--parse-verify (line expected-version)
  "Interpret a `__SCRA_VERIFY__' LINE; nil when the binary is good.
The binary is good when it ran and reported EXPECTED-VERSION.
Returns a human-readable reason when it is not."
  (let* ((parts (split-string (string-trim line) " " t))
         (status (string-to-number (or (car parts) "1")))
         (output (string-join (cdr parts) " ")))
    (cond
     ((and (= status 0)
           (string-prefix-p (format "%s proto " expected-version) output))
      nil)
     ;; The shell's own words are more specific than anything inferred
     ;; from the status: 126 covers both `Permission denied' and `Exec
     ;; format error' (the wrong-architecture symptom), and 127 covers
     ;; both a missing file and a missing shared library.
     ((= status 126)
      (format "the binary could not be executed there -- wrong \
architecture, or not executable: %s" output))
     ((= status 127)
      (format "the binary could not be loaded -- the file, or a shared \
library it needs, is missing: %s" output))
     ((/= status 0)
      (format "the binary exited %d: %s" status
              (if (string-empty-p output) "(no output)" output)))
     (t
      (format "expected version %s, but the binary reports: %s"
              expected-version
              (if (string-empty-p output) "(nothing)" output))))))

(defun scrutiny-agent--bootstrap-script (install-dir binary-name expected-hash)
  "Shell command that reports the install state of BINARY-NAME.
Prints `__SCRA_ST__ OK' when the installed binary matches
EXPECTED-HASH, else `__SCRA_ST__ <got-or-MISSING> [hc] [gz]': `hc'
when `head -c' works there and `gz' when `gzip' does, which decide
how the binary is sent (see `scrutiny-agent--send-binary').  Asked
in the same round trip, and only when an install is due."
  (format (concat "D=\"%s\"; B=\"$D/%s\"; "
                  "if [ -x \"$B\" ]; then "
                  "H=$( (sha256sum \"$B\" 2>/dev/null || shasum -a 256 \"$B\") "
                  "| awk '{print $1}'); else H=MISSING; fi; "
                  "if [ \"$H\" = \"%s\" ]; then echo \"__SCRA_ST__ OK\"; "
                  "else T=; "
                  "[ \"$(printf abc | head -c 2 2>/dev/null)\" = ab ] && T=\"$T hc\"; "
                  "[ \"$(printf abc | gzip -c 2>/dev/null | gzip -dc 2>/dev/null)\" = abc ] "
                  "&& T=\"$T gz\"; "
                  "echo \"__SCRA_ST__ $H$T\"; fi")
          install-dir binary-name expected-hash))

(defun scrutiny-agent--receive-script (install-dir binary-name size gzip
                                                   expected-hash)
  "Shell line that receives exactly SIZE bytes into BINARY-NAME.
Prints `__SCRA_RECV__ OK' once the install directory exists and the
shell is about to read; the client sends the bytes only then.  The
shell has read this whole line and nothing after it (the client sent
nothing more), so `head -c' -- not the shell -- reads the bytes,
straight from the pipe and in large blocks.  A heredoc instead has
the shell parse every line of it: slow in bash, and silent while it
does, which costs Emacs a 20 ms stall each time the pipe fills.
GZIP non-nil means the bytes are gzip'd.  The install epilogue runs
on the same line, so nothing is sent after the bytes until it has
answered `__SCRA_INST__': a `head' that reads ahead of SIZE (stdio
buffering) finds nothing extra to take."
  (format (concat "D=\"%s\"; B=\"$D/%s\"; "
                  "if mkdir -p \"$D\"; then echo \"__SCRA_RECV__ OK\"; "
                  "head -c %d %s> \"$B.tmp\"; %s; "
                  "else echo \"__SCRA_RECV__ FAIL\"; fi")
          install-dir binary-name size (if gzip "| gzip -dc " "")
          (scrutiny-agent--install-epilogue install-dir binary-name
                                            expected-hash)))

(defvar scrutiny-agent--gzip-cache nil
  "(HASH . GZIPPED-BYTES) of the last binary compressed for sending.")

(defun scrutiny-agent--gzip-bytes (file hash)
  "FILE's bytes gzip'd by the local gzip, or nil when there is none.
Cached by HASH: compressing the agent takes about half a second,
installing it again (another host, a fresh install dir) should not."
  (if (equal (car scrutiny-agent--gzip-cache) hash)
      (cdr scrutiny-agent--gzip-cache)
    (when-let ((gzip (executable-find "gzip")))
      (with-temp-buffer
        (set-buffer-multibyte nil)
        (when (eq 0 (let ((coding-system-for-read 'binary))
                      (call-process gzip file t nil "-c" "-6")))
          (setq scrutiny-agent--gzip-cache (cons hash (buffer-string)))
          (cdr scrutiny-agent--gzip-cache))))))

(defun scrutiny-agent--send-bytes (proc bytes)
  "Write unibyte BYTES to PROC in 4 KiB pieces.
Emacs writes to a pipe without blocking; when the pipe is full it
waits up to 20 ms for any process output before retrying, and the
receiving end says nothing until it is done.  Larger writes hit that
far more often: 13 MB in one string takes seconds, in 4 KiB pieces a
fraction of one."
  (let ((off 0) (len (length bytes)))
    (while (< off len)
      (process-send-string proc (substring bytes off (min len (+ off 4096))))
      (setq off (+ off 4096)))))

(defun scrutiny-agent--send-binary (proc state name binary hash bname
                                         install-dir tools)
  "Install BINARY on the far end as BNAME, answering `__SCRA_INST__'.
TOOLS is what the install-state check found there (`hc', `gz').
With `head -c' the bytes go raw, or gzip'd when both ends have gzip:
5 MB instead of 18 MB of base64 for today's agent.  Without it, a
base64 heredoc, the shell reading every line."
  (if (member "hc" tools)
      (let* ((gz (and (member "gz" tools)
                      (scrutiny-agent--gzip-bytes binary hash)))
             (bytes (or gz (with-temp-buffer
                             (set-buffer-multibyte nil)
                             (insert-file-contents-literally binary)
                             (buffer-string)))))
        (message "scrutiny-agent[%s]: installing agent (%s, %.1f MB%s)..."
                 name bname (/ (length bytes) 1e6) (if gz " gzip'd" ""))
        (process-send-string
         proc (concat (scrutiny-agent--receive-script
                       install-dir bname (length bytes) gz hash)
                      "\n"))
        (unless (string= (scrutiny-agent--wait-line
                          proc state "__SCRA_RECV__" 30)
                         "OK")
          (error "Scrutiny-agent[%s]: cannot create %s on the host"
                 name install-dir))
        (scrutiny-agent--send-bytes proc bytes))
    (message "scrutiny-agent[%s]: installing agent (%s, base64)..." name bname)
    (process-send-string
     proc (concat (scrutiny-agent--install-script install-dir bname) "\n"))
    ;; 4 KiB base64 lines: comfortably inside every shell's heredoc
    ;; line handling.
    (let ((b64 (with-temp-buffer
                 (set-buffer-multibyte nil)
                 (insert-file-contents-literally binary)
                 (base64-encode-region (point-min) (point-max) t)
                 (buffer-string))))
      (dolist (chunk (scrutiny-agent--split-bytes b64 4096))
        (process-send-string proc chunk)
        (process-send-string proc "\n")))
    (process-send-string proc "__SCRB64__\n")
    (process-send-string
     proc (concat (scrutiny-agent--install-epilogue install-dir bname hash)
                  "\n"))))

(defun scrutiny-agent--install-script (install-dir binary-name)
  "Shell prologue for streaming BINARY-NAME: consumes a base64 heredoc
into a tmp file (the epilogue then hash-gates and installs it)."
  (format (concat "D=\"%s\"; B=\"$D/%s\"; mkdir -p \"$D\" && "
                  "base64 -d > \"$B.tmp\" <<'__SCRB64__'")
          install-dir binary-name))

(defun scrutiny-agent--install-epilogue (install-dir binary-name expected-hash)
  (format (concat "D=\"%s\"; B=\"$D/%s\"; "
                  "H=$( (sha256sum \"$B.tmp\" 2>/dev/null || "
                  "shasum -a 256 \"$B.tmp\") | awk '{print $1}'); "
                  "if [ \"$H\" = \"%s\" ]; then chmod +x \"$B.tmp\" && "
                  "mv \"$B.tmp\" \"$B\" && echo \"__SCRA_INST__ OK\"; "
                  "else rm -f \"$B.tmp\"; echo \"__SCRA_INST__ $H\"; fi")
          install-dir binary-name expected-hash))

(defcustom scrutiny-agent-default-config
  "# scrutiny-agent, installed by Emacs.
#
# One `key = value' per line; `#' starts a comment. Repeatable keys
# (allow-root, git-exec) accumulate. Flags on the agent's exec line
# are applied too, and add to what is here.
#
# This file is the policy for THIS host: what the agent may read and
# write, and which git subcommands it may run. Emacs rewrites it on
# connect whenever it differs from `scrutiny-agent-default-config' (or
# the host's :config), so change that rather than this file.

# Filesystem sandbox. Relative paths anchor under $HOME. Nothing
# outside these is readable or writable, whatever a client asks for.
allow-root = src

# Let the agent write files, so saving does not fall back to TRAMP.
# Remove this line for a strictly read-only agent.
allow-write

# Let magit drive git over the connection. `read-only' restricts this
# to subcommands that cannot modify a repository.
git-exec-preset = magit

log-level = info
"
  "Default agent config streamed to a host that has none.

Written to `<install-dir>/<scrutiny-agent-config-name>' during
bootstrap and passed to the agent as `--config'.  Nil sends nothing,
leaving the host's existing file (or the exec line alone) in charge.

The Scrutiny Mac app keeps its own config, `scrutiny-agent.conf', in
the same install dir, so each client runs the agent with its own
policy.  If `scrutiny-agent-config-name' is set to share the app's
file, a file that says `scrutiny-managed = true' is never overwritten:
the agent runs with it as is, this config (and a host's `:config') is
not applied, and a warning names what that file leaves off.

The point of a file rather than more `:agent-args' is that the policy
then lives on the server: it is reviewable there, it survives
reconnects, and every client that bootstraps into the same install
directory agrees about what the agent may touch.

A host's own `:config' overrides this, and `:agent-args' still
applies on top of whichever file is used."
  :type '(choice (const :tag "Send nothing" nil) string))

(defcustom scrutiny-agent-config-name "scrutiny-emacs.conf"
  "File name for the agent config inside the remote install directory.
The default is this client's own file beside the Scrutiny Mac app's
`scrutiny-agent.conf', so the two clients share the agent binary but
not their policy: Emacs gets file writes and magit's git commands
whatever the app's settings say.  Set it to \"scrutiny-agent.conf\" to
share the app's file instead; the app's file then wins (see
`scrutiny-agent-default-config').  Never name it `scrutiny-agent-*':
the app's Uninstall removes every such file from the install dir."
  :type 'string)

(defcustom scrutiny-agent-install-dir "$HOME/.scrutiny"
  "Remote directory for the agent binary and config, a shell expression.
A host's `:install-dir' overrides it.  The default is the Scrutiny Mac
app's, so a host both clients use holds one copy of each agent version.
Each client keeps its own config file there (see
`scrutiny-agent-config-name').
Earlier versions defaulted to \"$HOME/.scrutiny-agent\"; set this, or
a host's `:install-dir', to that to keep using an existing install."
  :type 'string)

(defconst scrutiny-agent--scrutiny-managed-test
  (concat "grep -i -E '^[[:space:]]*scrutiny-managed"
          "([[:space:]]*=.*|[[:space:]]*(#.*)?)$' \"$C\" 2>/dev/null"
          " | tail -n 1 | grep -q -v -E '=[[:space:]]*(false|no|0)[[:space:]]*(#.*)?$'")
  "Shell test: exit 0 when the config file `$C' is the Scrutiny app's.
True when its last `scrutiny-managed' line is, the way the agent reads
it: key case-insensitive, `#' comments, a bare key means true, only
false/no/0 are false.  The same pipeline as the app's
`AgentConfigFile.shellManagedTest', so both clients agree on whose
file it is.")

(defun scrutiny-agent--config-script (install-dir config-name expected-hash)
  "Shell command reporting whether the installed config matches.
Prints `__SCRA_CFG__ OK' when it does, `__SCRA_CFG__ SCRUTINY' when
the file is the Scrutiny app's (left alone), else
`__SCRA_CFG__ <hash>'."
  (format (concat "D=\"%s\"; C=\"$D/%s\"; "
                  "if [ -f \"$C\" ] && " scrutiny-agent--scrutiny-managed-test
                  "; then echo \"__SCRA_CFG__ SCRUTINY\"; else "
                  "if [ -f \"$C\" ]; then "
                  "H=$( (sha256sum \"$C\" 2>/dev/null || shasum -a 256 \"$C\") "
                  "| awk '{print $1}'); else H=MISSING; fi; "
                  "if [ \"$H\" = \"%s\" ]; then echo \"__SCRA_CFG__ OK\"; "
                  "else echo \"__SCRA_CFG__ $H\"; fi; fi")
          install-dir config-name expected-hash))

(defun scrutiny-agent--config-install-script (install-dir config-name)
  "Shell prologue consuming a base64 heredoc into the config file."
  (format (concat "D=\"%s\"; mkdir -p \"$D\" && "
                  "base64 -d > \"$D/%s\" <<'__SCRCFG64__'")
          install-dir config-name))

(defun scrutiny-agent--config-epilogue (install-dir config-name expected-hash)
  "Shell epilogue verifying the streamed config and reporting the result.
Also serves as the synchronization point: the exec line must not be
sent until the shell has finished consuming the heredoc, or it races
with it."
  (format (concat "D=\"%s\"; C=\"$D/%s\"; "
                  "H=$( (sha256sum \"$C\" 2>/dev/null || shasum -a 256 \"$C\") "
                  "| awk '{print $1}'); "
                  "if [ \"$H\" = \"%s\" ]; then echo \"__SCRA_CFGDONE__ OK\"; "
                  "else echo \"__SCRA_CFGDONE__ $H\"; fi")
          install-dir config-name expected-hash))

(defun scrutiny-agent--string-sha256 (text)
  (secure-hash 'sha256 (encode-coding-string text 'utf-8)))

(defun scrutiny-agent--file-sha256 (file)
  (with-temp-buffer
    (set-buffer-multibyte nil)
    (insert-file-contents-literally file)
    (secure-hash 'sha256 (current-buffer))))

(defun scrutiny-agent--local-binary (host-plist arch)
  "Path to the agent binary to stream to a host of architecture ARCH.

Looked for in this order, so a locally built binary always wins over
the network:

  1. `:local-binary' on the host.  A string is used as-is (one host,
     one binary).  An alist keyed by architecture -- ((\"x86_64\" . PATH)
     (\"aarch64\" . PATH)) -- selects by ARCH, which is how one Emacs
     drives both an x86 server and an ARM one.
  2. `scrutiny-agent-bundled-binary-directory' -- the `bin/' shipped
     inside a released package, so an install connects offline.
  3. `scrutiny-agent-cache-directory', by the release file name.
     `scripts/build-agents.sh' installs both architectures there.
  4. The published release for ARCH, downloaded once and cached
     alongside (3).

Errors with something actionable when none of them produce a file --
this is the step that fails first on a new machine."
  (let* ((local (plist-get host-plist :local-binary))
         (explicit (cond ((stringp local) local)
                         ((consp local) (cdr (assoc arch local))))))
    (cond
     (explicit
      (let ((path (expand-file-name explicit)))
        (unless (file-exists-p path)
          (error "Scrutiny-agent: :local-binary %s does not exist" path))
        path))
     (t
      (let* ((ver scrutiny-agent-binary-version)
             (name (format "scrutiny-agent-%s-%s" ver arch))
             (bundled (and scrutiny-agent-bundled-binary-directory
                           (expand-file-name
                            name scrutiny-agent-bundled-binary-directory)))
             (cached (expand-file-name name
                                       scrutiny-agent-cache-directory)))
        (cond
         ((and bundled (file-exists-p bundled)) bundled)
         ((file-exists-p cached) cached)
         (scrutiny-agent-download-releases
          (let ((url (format scrutiny-agent-release-url-format
                             ver ver arch)))
            (make-directory scrutiny-agent-cache-directory t)
            (message "scrutiny-agent: downloading %s..." url)
            (condition-case err
                (url-copy-file url cached)
              (error
               (error "Scrutiny-agent: no binary for %s.  Build one with \
scripts/build-agents.sh, or set :local-binary.  (Download of %s failed: %s)"
                      arch url (error-message-string err))))
            cached))
         (t
          (error "Scrutiny-agent: no local binary for %s.  Expected %s; \
build it with scripts/build-agents.sh --arch %s"
                 arch cached
                 (if (equal arch "aarch64") "arm64" "amd64")))))))))

(defun scrutiny-agent-installed-binaries ()
  "Alist of (ARCH . PATH) for locally available agent binaries.
Whatever ships inside the package, plus whatever
`scripts/build-agents.sh' installed or a connect downloaded.  Earlier
directories win, matching the lookup order in
`scrutiny-agent--local-binary'."
  (let ((prefix (format "scrutiny-agent-%s-" scrutiny-agent-binary-version))
        found)
    (dolist (dir (list scrutiny-agent-bundled-binary-directory
                       scrutiny-agent-cache-directory))
      (when (and dir (file-directory-p dir))
        (dolist (file (directory-files dir))
          (when (and (string-prefix-p prefix file)
                     (not (string-suffix-p ".sha256" file))
                     (not (assoc (substring file (length prefix)) found)))
            (push (cons (substring file (length prefix))
                        (expand-file-name file dir))
                  found)))))
    (nreverse found)))

(defun scrutiny-agent--terminal-error (name transport)
  "The error for a transport that handed the remote shell a terminal."
  (error "Scrutiny-agent[%s]: the transport `%s' gave the remote shell a \
terminal, which echoes everything sent to it; the bootstrap and the \
protocol cannot run over one.  Teleport does this for a plain `tsh ssh \
HOST' (even with --no-tty): give it an explicit command, e.g. `%s sh'"
         name transport transport))

(defun scrutiny-agent--wait-line (proc state marker timeout &optional echo-of)
  "Wait until STATE's transcript contains a line starting with MARKER;
return the rest of that line.  STATE is a cons cell whose car
accumulates raw pre-exec output.

ECHO-OF, when given, is text that was just sent to the remote.  A
transport that allocated a terminal echoes it back, prefixed by a
prompt and terminated by CR LF, so the marker never starts a line
and the wait would run to its deadline.  Seeing the echo is a
diagnosis, not a timeout: fail at once, naming the fix."
  (let ((deadline (+ (float-time) timeout)))
    (catch 'got
      (while t
        (when (and echo-of (string-search echo-of (car state)))
          (throw 'got 'terminal))
        (dolist (line (split-string (car state) "\n"))
          (when (string-prefix-p marker line)
            (throw 'got (string-trim (substring line (length marker))))))
        (when (> (float-time) deadline)
          (error "Scrutiny-agent bootstrap: timed out waiting for %s; transcript:\n%s"
                 marker (car state)))
        (unless (process-live-p proc)
          (error "Scrutiny-agent bootstrap: transport died; transcript:\n%s"
                 (car state)))
        (accept-process-output proc 0.1)))))

(defun scrutiny-agent--install-config (proc state host-plist name install-dir)
  "Install the agent config on the far end; return its path, or nil.

Nil when the host asked for no config, in which case the exec line
carries the whole policy.  Hash-gated like the binary: an unchanged
config costs one echo rather than a transfer.  A file on the host
that differs from the config is replaced, so edits belong in the
client's config.  A file the Scrutiny app manages is never replaced:
its path is returned and the agent runs with it."
  (let ((config (if (plist-member host-plist :config)
                    (plist-get host-plist :config)
                  scrutiny-agent-default-config)))
    (if (or (null config) (string-empty-p config))
        nil
      (let ((chash (scrutiny-agent--string-sha256 config)))
        (process-send-string
         proc (concat (scrutiny-agent--config-script
                       install-dir scrutiny-agent-config-name chash)
                      "\n"))
        (pcase (scrutiny-agent--wait-line proc state "__SCRA_CFG__" 30)
          ("OK" nil)
          ("SCRUTINY"
           (message "scrutiny-agent[%s]: %s/%s is the Scrutiny app's config; using it as is"
                    name install-dir scrutiny-agent-config-name))
          (_
           (message "scrutiny-agent[%s]: installing config (%s)..."
                    name scrutiny-agent-config-name)
           (process-send-string
            proc (concat (scrutiny-agent--config-install-script
                          install-dir scrutiny-agent-config-name)
                         "\n"))
           (dolist (chunk (scrutiny-agent--split-bytes
                           (base64-encode-string
                            (encode-coding-string config 'utf-8) t)
                           4096))
             (process-send-string proc chunk)
             (process-send-string proc "\n"))
           (process-send-string proc "__SCRCFG64__\n")
           (process-send-string
            proc (concat (scrutiny-agent--config-epilogue
                          install-dir scrutiny-agent-config-name chash)
                         "\n"))
           (let ((done (scrutiny-agent--wait-line
			proc state "__SCRA_CFGDONE__" 60)))
             (unless (string= done "OK")
               (error "Scrutiny-agent: config install mismatch (got %s)"
                      done)))))
        (format "%s/%s" install-dir scrutiny-agent-config-name)))))

(defun scrutiny-agent--bootstrap (proc host-plist name)
  "Run the pre-exec bootstrap dialogue on PROC.  Returns when the
remote shell has exec'd the agent (the pipe then speaks JSON-RPC)."
  (let* ((state (cons "" nil))
         (install-dir (or (plist-get host-plist :install-dir)
                          scrutiny-agent-install-dir)))
    (set-process-filter proc (lambda (_p out)
                               (setcar state (concat (car state) out))))
    ;; 1. Probe OS/arch (marker survives login banners/motd noise).
    ;; The probe is also the terminal check: a PTY echoes the command
    ;; itself back, and that echo is recognised before anything else.
    (process-send-string proc (concat (scrutiny-agent--probe-script) "\n"))
    (let* ((probe (scrutiny-agent--wait-line proc state "__SCRA_PROBE__" 30
                                             (scrutiny-agent--probe-script)))
           (parts (if (eq probe 'terminal)
                      (scrutiny-agent--terminal-error
                       name (plist-get host-plist :transport))
                    (split-string probe)))
           (uname-s (nth 0 parts)) (uname-m (nth 1 parts))
           (arch (or (scrutiny-agent--arch-asset uname-s uname-m)
                     ;; A local binary can serve a platform we publish
                     ;; nothing for -- notably a Darwin remote, or an
                     ;; architecture built by hand.
                     (and (plist-get host-plist :local-binary)
                          (or (scrutiny-agent--normalize-machine uname-m)
                              uname-m))
                     (error "Scrutiny-agent[%s]: no agent binary for %s/%s.  \
Supported: Linux on x86_64 or aarch64.  Build one and point :local-binary \
at it if this platform is expected to work"
                            name uname-s uname-m)))
           (binary (scrutiny-agent--local-binary host-plist arch))
           (hash (scrutiny-agent--file-sha256 binary))
           (bname (format "scrutiny-agent-%s-%s"
                          scrutiny-agent-binary-version arch)))
      ;; 2. Hash-check what is installed.
      (process-send-string
       proc (concat (scrutiny-agent--bootstrap-script install-dir bname hash)
                    "\n"))
      (let* ((st (split-string (scrutiny-agent--wait-line
                                proc state "__SCRA_ST__" 30)))
             (tools (cdr st)))
        (unless (equal (car st) "OK")
          ;; 3. Send the binary (hash-gated install).
          (scrutiny-agent--send-binary proc state name binary hash bname
                                       install-dir tools)
          (let ((inst (scrutiny-agent--wait-line proc state "__SCRA_INST__" 120)))
            (unless (string= inst "OK")
              (error "Scrutiny-agent: install hash mismatch (got %s)" inst)))))
      ;; 4. Verify. Run the installed binary before trusting it: this
      ;; is where a wrong architecture, a failed dynamic link, or a
      ;; truncated transfer becomes a sentence the user can act on,
      ;; rather than a twenty-second timeout at the handshake with
      ;; nothing to show for it. Done on every connect, not just after
      ;; an install -- it costs one exec and catches a host whose
      ;; libraries moved under a previously working binary.
      (process-send-string
       proc (concat (scrutiny-agent--verify-script install-dir bname) "\n"))
      (let* ((line (scrutiny-agent--wait-line proc state "__SCRA_VERIFY__" 60))
             (problem (scrutiny-agent--parse-verify
                       line scrutiny-agent-binary-version)))
        (when problem
          (error "Scrutiny-agent[%s]: the agent binary does not run on \
%s/%s -- %s.  (Installed as %s/%s from %s.)"
                 name uname-s uname-m problem install-dir bname binary)))

      ;; 5. Config. Streamed the same way as the binary and gated the
      ;; same way, so an unchanged config costs one echo rather than a
      ;; transfer. The policy then lives on the server, where it can be
      ;; read and edited, instead of only on this client's exec line.
      ;;
      ;; The step RETURNS the installed path rather than assigning to an
      ;; outer variable: a value threaded through `let' is something a
      ;; reader and a static analyser can both follow, where an
      ;; assignment made inside a nested `when' is not. Elsa read the
      ;; old form as leaving `config-path' permanently nil and called
      ;; the `--config' argument below dead code.
      ;; 6. Exec, with a handover marker.
      ;;
      ;; The marker is not decoration: it closes a race that otherwise
      ;; loses the handshake intermittently. The shell is reading its
      ;; script from the same pipe the protocol will use, so anything
      ;; written before it has consumed the exec line may be swallowed
      ;; by its read-ahead and never reach the agent -- which then sits
      ;; waiting on stdin while the client times out on `meta.hello',
      ;; with the agent's own startup output in the log to prove it
      ;; started fine.
      ;;
      ;; Echoing on the same line means that when the marker appears
      ;; the shell has read exactly up to that newline and no further.
      ;; Everything after it is untouched in the pipe, and the agent
      ;; inherits it across the exec.
      (let ((config-path (scrutiny-agent--install-config
                          proc state host-plist name install-dir))
            (args (mapconcat #'shell-quote-argument
                             (plist-get host-plist :agent-args) " ")))
        (process-send-string
         proc (format "echo __SCRA_EXEC__; exec \"%s/%s\" --rpc-stdio%s %s\n"
                      install-dir bname
                      ;; Double-quoted, exactly like the binary beside
                      ;; it: INSTALL-DIR is a shell expression (the
                      ;; default is "$HOME/.scrutiny") and must be
                      ;; expanded by the remote shell.  Quoting it with
                      ;; `shell-quote-argument' escaped the `$', so the
                      ;; agent was handed a literal "$HOME/..." path,
                      ;; could not read it, and silently started with
                      ;; its defaults: read-only, no git.exec.
                      (if config-path
                          (format " --config \"%s\"" config-path)
                        "")
                      args))
        (scrutiny-agent--wait-line proc state "__SCRA_EXEC__" 30)))
    (car state)))

;; ---------------------------------------------------------------------
;; Connect / disconnect / commands
;; ---------------------------------------------------------------------

(defun scrutiny-agent-connection (name)
  "The live connection for host NAME, or nil."
  (let ((conn (gethash name scrutiny-agent--connections)))
    (when (and conn (process-live-p (scrutiny-agent--conn-process conn)))
      conn)))

;;;###autoload
(defun scrutiny-agent-connect (name)
  "Connect to configured host NAME (bootstrap + handshake); idempotent."
  (interactive (list (completing-read "scrutiny-agent host: "
                                      (mapcar #'car scrutiny-agent-hosts))))
  (or (scrutiny-agent-connection name)
      (let* ((plist (cdr (or (assoc name scrutiny-agent-hosts)
                             (error "Unknown scrutiny-agent host: %s" name))))
             (transport (or (plist-get plist :transport)
                            (error "Host %s has no :transport" name)))
             (stderr-buf (get-buffer-create
                          (format "*scrutiny-agent-stderr[%s]*" name)))
             (proc (make-process
                    :name (format "scrutiny-agent[%s]" name)
                    :command (list shell-file-name shell-command-switch
                                   transport)
                    :coding 'binary
                    :connection-type 'pipe
                    :noquery t
                    :stderr stderr-buf)))
        (let ((sp (get-buffer-process stderr-buf)))
	  (when sp
	    (set-process-query-on-exit-flag sp nil)))
        (condition-case err
            (scrutiny-agent--finish-connect proc plist name)
          (error
           ;; A bootstrap that fails must not leave the transport --
           ;; and whatever it started on the far end -- running. Every
           ;; failed connect would otherwise leak an ssh, and on a
           ;; Teleport link those are not cheap.
           (when (process-live-p proc) (delete-process proc))
           (remhash name scrutiny-agent--connections)
           (signal (car err) (cdr err)))))))

(defun scrutiny-agent--finish-connect (proc plist name)
  "Bootstrap PROC, handshake, and register the connection for NAME."
  (let ((transcript (scrutiny-agent--bootstrap proc plist name))
	(conn nil))
    (setq conn (scrutiny-agent--conn-make :name name :process proc))
    (scrutiny-agent--log conn "bootstrap transcript:\n%s" transcript)
    (set-process-filter
     proc (lambda (p out) (scrutiny-agent--filter conn p out)))
    (set-process-sentinel
     proc (lambda (p event)
            (scrutiny-agent--log conn "transport: %s" (string-trim event))
            (unless (process-live-p p)
              (scrutiny-agent--on-disconnect conn))))
    (let ((hello (scrutiny-agent-request
                  conn "meta.hello"
                  (nconc
                   (list :clientVersion "scrutiny-agent.el"
                         :supportedProtocolVersions
                         (vector scrutiny-agent-protocol-version)
                         :frameCap 131072)
                   (and scrutiny-agent-compress
                        (fboundp 'zlib-available-p)
                        (zlib-available-p)
                        (list :encodings ["deflate"]))))))
      (setf (scrutiny-agent--conn-capabilities conn)
            (append (plist-get hello :capabilities) nil)
            (scrutiny-agent--conn-agent-version conn)
            (plist-get hello :agentVersion)
            (scrutiny-agent--conn-frame-cap conn)
            (plist-get hello :frameCap)
            (scrutiny-agent--conn-features conn)
            (append (plist-get hello :features) nil)
            (scrutiny-agent--conn-facts conn)
            (plist-get hello :fileSystemAccess))
      (scrutiny-agent--check-config conn name hello))
    (puthash name conn scrutiny-agent--connections)
    (message "scrutiny-agent[%s]: connected (agent %s, %d capabilities)"
             name (scrutiny-agent--conn-agent-version conn)
             (length (scrutiny-agent--conn-capabilities conn)))
    (run-hook-with-args 'scrutiny-agent-after-connect-hook name)
    conn))

(defun scrutiny-agent--check-config (conn name hello)
  "Say so, loudly, if the agent could not read a config it was given.
The agent treats that as non-fatal and starts on its defaults --
read-only, no `git.exec' -- which leaves everything working and
everything slow, with nothing on screen to explain why."
  (let ((unreadable (append (plist-get (plist-get hello :config)
                                       :unreadable)
                            nil)))
    (when unreadable
      (scrutiny-agent--log conn "agent could not read config: %S" unreadable)
      (display-warning
       'scrutiny-agent
       (format "%s: the agent could not read its config (%s) and is running \
on defaults: %s, git.exec %s.  Saves and git will fall back to TRAMP."
               name (string-join unreadable ", ")
               (if (member "fs.writeFile"
                           (scrutiny-agent--conn-capabilities conn))
                   "writable" "READ-ONLY")
               (if (member "git.exec"
                           (scrutiny-agent--conn-capabilities conn))
                   "on" "OFF"))
       :warning))
    (let ((warnings (append (plist-get (plist-get hello :config) :warnings)
                            nil)))
      (when warnings
        (scrutiny-agent--log conn "config lines not applied: %S" warnings)
        (display-warning
         'scrutiny-agent
         (format "%s: the agent ignored %d config line%s:\n  %s"
                 name (length warnings) (if (cdr warnings) "s" "")
                 (string-join warnings "\n  "))
         :warning)))
    (when (eq (plist-get (plist-get hello :config) :scrutinyManaged) t)
      (scrutiny-agent--report-scrutiny-config conn name))))

(defun scrutiny-agent--report-scrutiny-config (conn name)
  "Say what the Scrutiny app's config, which the agent runs with, leaves off.
Its file is shared with the app and never overwritten, so this
client's own config is not applied; a host where that costs saves or
magit gets a warning naming both ways out."
  (let* ((caps (scrutiny-agent--conn-capabilities conn))
         (off (delq nil (list (unless (member "fs.writeFile" caps)
                                "file writes")
                              (unless (member "git.exec" caps)
                                "git.exec")))))
    (scrutiny-agent--log conn "running with the Scrutiny app's config; off: %S"
                         off)
    (when off
      (display-warning
       'scrutiny-agent
       (format "%s: the agent runs with the Scrutiny app's config file \
\(scrutiny-managed = true), which this client never overwrites, so \
`scrutiny-agent-default-config' is not applied here.  That file leaves \
%s off, so %s fall back to TRAMP.  Give this host its own \
`:install-dir', or leave `scrutiny-agent-config-name' at its default, \
to use this client's config there%s."
               name (string-join off " and ")
               (if (cdr off) "saves and git" (if (equal off '("git.exec")) "git commands" "saves"))
               (if (member "git.exec" off)
                   ", or set \"Git commands via agent\" to Full for the host \
in Scrutiny's Settings > Remote Hosts"
                 ""))
       :warning))))

(defun scrutiny-agent--on-disconnect (conn)
  "Fail all pending requests and tunnels; drop the registry entry."
  (maphash (lambda (_id cb)
             (funcall cb nil (list :code -1 :message "disconnected")))
           (scrutiny-agent--conn-pending conn))
  (clrhash (scrutiny-agent--conn-pending conn))
  (maphash (lambda (_tid tunnel)
             (let ((cb (scrutiny-agent-tunnel-on-closed tunnel))
                   (on-exit (scrutiny-agent-tunnel-on-exit tunnel)))
	       (when cb
		 (funcall cb "disconnected"))
               (when on-exit
                 (funcall on-exit 255 "disconnected"))))
           (scrutiny-agent--conn-tunnels conn))
  (clrhash (scrutiny-agent--conn-tunnels conn))
  (remhash (scrutiny-agent--conn-name conn) scrutiny-agent--connections)
  (run-hook-with-args 'scrutiny-agent-disconnect-functions
                      (scrutiny-agent--conn-name conn)))

;;;###autoload
(defun scrutiny-agent-disconnect (name)
  "Close the connection to host NAME (kills the transport)."
  (interactive (list (completing-read "Disconnect: "
                                      (hash-table-keys
                                       scrutiny-agent--connections))))
  (let ((conn (gethash name scrutiny-agent--connections)))
    (when conn
      (delete-process (scrutiny-agent--conn-process conn)))))

;;;###autoload
(defun scrutiny-agent-connection-status (name)
  "Show `meta.stat' for host NAME: agent load, uptime, session counts.

Named for the connection because the UI layer's
`scrutiny-agent-status' reports a *repository's* state -- two
different questions that must not share a symbol.
`scrutiny-agent-info' is the fuller version of this one."
  (interactive (list (completing-read "Host: "
                                      (hash-table-keys
                                       scrutiny-agent--connections))))
  (let* ((conn (or (scrutiny-agent-connection name)
                   (user-error "Not connected to %s" name)))
         (st (scrutiny-agent-request conn "meta.stat" nil)))
    (message "scrutiny-agent[%s] v%s up %.0fs lanes=%S lsp=%s tunnels=%s"
             name (plist-get st :agentVersion)
             (/ (or (plist-get st :uptimeMs) 0) 1000.0)
             (plist-get st :lanes)
             (plist-get st :lspSessions) (plist-get st :lspTunnels))))

;;;###autoload
(defun scrutiny-agent-show-logs (name)
  "Fetch and display the agent-side log tail for host NAME."
  (interactive (list (completing-read "Host: "
                                      (hash-table-keys
                                       scrutiny-agent--connections))))
  (let* ((conn (or (scrutiny-agent-connection name)
                   (user-error "Not connected to %s" name)))
         (r (scrutiny-agent-request conn "logs.tail" (list :maxBytes 65536)))
         (buf (get-buffer-create (format "*scrutiny-agent-remote-log[%s]*"
                                         name))))
    (if (not (eq (plist-get r :enabled) t))
        (message "scrutiny-agent[%s]: agent logging disabled (pass --log via :agent-args)" name)
      (with-current-buffer buf
        (erase-buffer)
        (insert (or (plist-get r :text) "")))
      (display-buffer buf))))

;; ---------------------------------------------------------------------
;; LSP tunnels (raw byte pipes to a remote language server)
;; ---------------------------------------------------------------------

(cl-defstruct scrutiny-agent-tunnel
  conn id server-path on-bytes on-closed on-exit)

;; A tunnel's first bytes can arrive in the same read as the reply that
;; announces the tunnel -- a `git rev-parse' has printed its answer and
;; exited before the client has learned its tunnel id.  Events for a
;; tunnel nobody has registered yet are therefore kept, briefly, and
;; handed over when it is.

(defun scrutiny-agent--orphan (conn id event)
  "Keep EVENT for tunnel ID on CONN until someone adopts the tunnel."
  (let ((orphans (scrutiny-agent--conn-orphans conn))
        (now (float-time)))
    ;; Anything unclaimed for half a minute never will be.
    (maphash (lambda (key value)
               (when (> (- now (car value)) 30) (remhash key orphans)))
             orphans)
    (let ((entry (or (gethash id orphans)
                     (puthash id (list now) orphans))))
      (nconc entry (list event)))))

(defun scrutiny-agent-tunnel-adopt (conn id &optional on-bytes on-closed
                                         on-exit server-path)
  "Register tunnel ID on CONN and return its `scrutiny-agent-tunnel'.
ON-BYTES is called with each unibyte chunk the far end writes;
ON-CLOSED with a reason string when it ends; ON-EXIT with its exit
code and that reason.  Whatever arrived for the tunnel before this
call is delivered first, in order."
  (let ((tunnel (make-scrutiny-agent-tunnel
                 :conn conn :id id :server-path server-path
                 :on-bytes on-bytes :on-closed on-closed :on-exit on-exit))
        (early (cdr (gethash id (scrutiny-agent--conn-orphans conn)))))
    (remhash id (scrutiny-agent--conn-orphans conn))
    (puthash id tunnel (scrutiny-agent--conn-tunnels conn))
    (dolist (event early)
      (if (stringp event)
          (when on-bytes (funcall on-bytes event))
        (scrutiny-agent--on-tunnel-closed conn event)))
    tunnel))

(defun scrutiny-agent-tunnel-open (conn workspace language
                                        &optional on-bytes on-closed)
  "Open an LSP tunnel on CONN for WORKSPACE (remote path) and LANGUAGE.
LANGUAGE is the protocol language int.  ON-BYTES is called with each
unibyte chunk
of server output; ON-CLOSED with a reason string when the server
exits.  Returns a `scrutiny-agent-tunnel'."
  (let ((r (scrutiny-agent-request
            conn "lsp.tunnelOpen"
            (list :workspacePath workspace :language language)
            60)))
    (scrutiny-agent-tunnel-adopt conn (plist-get r :tunnelId)
                                 on-bytes on-closed nil
                                 (plist-get r :serverPath))))

(defun scrutiny-agent-tunnel-send (tunnel bytes)
  "Send unibyte string BYTES to the process at the far end of TUNNEL."
  (dolist (chunk (scrutiny-agent--split-bytes
                  bytes scrutiny-agent--tunnel-chunk))
    (scrutiny-agent-notify (scrutiny-agent-tunnel-conn tunnel)
                           "lsp.tunnelSend"
                           (list :tunnelId (scrutiny-agent-tunnel-id tunnel)
                                 :data (base64-encode-string chunk t)))))

(defun scrutiny-agent-tunnel-eof (tunnel)
  "Close the standard input of the process at the far end of TUNNEL.
Everything sent before this is still delivered first."
  (scrutiny-agent-notify (scrutiny-agent-tunnel-conn tunnel)
                         "lsp.tunnelSend"
                         (list :tunnelId (scrutiny-agent-tunnel-id tunnel)
                               :eof t)))

(defun scrutiny-agent-tunnel-close (tunnel)
  "Close TUNNEL (idempotent).
The registration stays until the agent's `lsp.tunnelClosed'
notification confirms the server exited -- that is what fires
ON-CLOSED and unregisters (or `scrutiny-agent--on-disconnect' does,
if the transport dies first)."
  (let ((conn (scrutiny-agent-tunnel-conn tunnel)))
    (when (scrutiny-agent-connection (scrutiny-agent--conn-name conn))
      (scrutiny-agent-async-request
       conn "lsp.tunnelClose"
       (list :tunnelId (scrutiny-agent-tunnel-id tunnel))))))

(defun scrutiny-agent--on-tunnel-recv (conn params)
  (let* ((id (plist-get params :tunnelId))
         (tunnel (gethash id (scrutiny-agent--conn-tunnels conn)))
         (bytes (base64-decode-string (plist-get params :data))))
    (when (eq (plist-get params :z) t)
      (setq bytes (scrutiny-agent--inflate bytes)))
    (if tunnel
        (let ((cb (scrutiny-agent-tunnel-on-bytes tunnel)))
          (when cb (funcall cb bytes)))
      (scrutiny-agent--orphan conn id bytes))))

(defun scrutiny-agent--on-tunnel-closed (conn params)
  (let* ((tid (plist-get params :tunnelId))
         (tunnel (gethash tid (scrutiny-agent--conn-tunnels conn)))
         (reason (or (plist-get params :reason) "exit")))
    (cond
     (tunnel
      (remhash tid (scrutiny-agent--conn-tunnels conn))
      (let ((on-closed (scrutiny-agent-tunnel-on-closed tunnel))
            (on-exit (scrutiny-agent-tunnel-on-exit tunnel)))
        (when on-closed
          (funcall on-closed (format "%s (exit %s)" reason
                                     (plist-get params :exitCode))))
        (when on-exit
          (funcall on-exit (plist-get params :exitCode) reason))))
     ;; "unknown tunnel" is the agent answering a send, not a tunnel
     ;; ending; there is nothing to keep for later.
     ((not (equal reason "unknown tunnel"))
      (scrutiny-agent--orphan conn tid params)))))

(provide 'scrutiny-agent)
;;; scrutiny-agent.el ends here
