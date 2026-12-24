"""Kotlin, Ruby and Haskell: which server the agent starts, and how.

Each has two servers in common use that start differently
(kotlin-language-server / kotlin-lsp --stdio, ruby-lsp / solargraph
stdio) or a flag without which it does not speak LSP
(haskell-language-server --lsp). Checked against stand-ins that record
their command line, so none of the real servers is needed; and with no
server at all, the error says what to install and definitions come from
the text search.
"""
import json
import os
import sys

import pytest

from scrutiny import LSP_FAILED

KOTLIN, RUBY, HASKELL = 10, 11, 12

REAL_SERVERS = ("kotlin-language-server", "kotlin-lsp", "ruby-lsp", "solargraph",
                "haskell-language-server-wrapper", "haskell-language-server")

FAKE_SERVER = r'''#!%s -I
import json, os, sys
with open(os.environ["FAKE_LSP_LOG"], "a") as f:
    f.write(json.dumps([os.path.basename(sys.argv[0])] + sys.argv[1:]) + "\n")
def send(**m):
    body = json.dumps(dict(m, jsonrpc="2.0")).encode()
    sys.stdout.buffer.write(b"Content-Length: %%d\r\n\r\n" %% len(body) + body)
    sys.stdout.buffer.flush()
while True:
    n = 0
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            sys.exit(0)
        if not line.strip():
            break
        if line.lower().startswith(b"content-length"):
            n = int(line.split(b":")[1])
    m = json.loads(sys.stdin.buffer.read(n))
    if m.get("method") == "initialize":
        send(id=m["id"], result={"capabilities": {}})
    elif "id" in m and "method" in m:
        send(id=m["id"], result=None)
''' % sys.executable


@pytest.fixture
def host(tmp_path):
    """A host whose PATH and HOME hold only what a test installs."""
    for d in ("/usr/local/bin", "/usr/bin", "/opt/homebrew/bin"):
        for name in REAL_SERVERS:
            if os.access(os.path.join(d, name), os.X_OK):
                pytest.skip("%s/%s is installed where the agent always looks" % (d, name))
    home = tmp_path / "home"
    bindir = tmp_path / "bin"
    home.mkdir()
    bindir.mkdir()
    log = tmp_path / "started.jsonl"

    class Host:
        env = {"FAKE_LSP_LOG": str(log), "PATH": "%s:/usr/bin:/bin" % bindir, "HOME": str(home)}
        args = ["--allow-root", str(tmp_path)]

        @staticmethod
        def install(name, directory=bindir):
            directory.mkdir(parents=True, exist_ok=True)
            p = directory / name
            p.write_text(FAKE_SERVER)
            p.chmod(0o755)
            return str(p)

        @staticmethod
        def started():
            if not log.exists():
                return []
            return [json.loads(line) for line in log.read_text().splitlines()]

        @staticmethod
        def workspace(name, files=None):
            d = tmp_path / "ws" / name
            d.mkdir(parents=True, exist_ok=True)
            for rel, body in (files or {}).items():
                f = d / rel
                f.parent.mkdir(parents=True, exist_ok=True)
                f.write_text(body)
            return str(d)

        ghcup = home / ".ghcup" / "bin"

    return Host


def info(agent, ws, language):
    return agent.call("lsp.workspaceInfo", {"workspacePath": ws, "language": language}, timeout=30)


def test_kotlin_prefers_kotlin_language_server_and_knows_kotlin_lsp(agent_factory, host):
    jetbrains = host.install("kotlin-lsp")
    agent = agent_factory(host.args, env=host.env)
    loose = host.workspace("loose")
    got = info(agent, loose, KOTLIN)
    assert got["serverCommand"] == [jetbrains, "--stdio"]
    assert not got["crossFileCapable"] and "build.gradle" in got["notes"][0]

    fwcd = host.install("kotlin-language-server")
    gradle = host.workspace("gradle", {"build.gradle.kts": ""})
    got = info(agent, gradle, KOTLIN)
    assert got["serverCommand"] == [fwcd]
    assert got["crossFileCapable"] and got["source"] == "package"
    assert host.started() == [["kotlin-lsp", "--stdio"], ["kotlin-language-server"]]


def test_ruby_prefers_ruby_lsp_and_starts_solargraph_with_stdio(agent_factory, host):
    solargraph = host.install("solargraph")
    agent = agent_factory(host.args, env=host.env)
    got = info(agent, host.workspace("one"), RUBY)
    assert got["serverCommand"] == [solargraph, "stdio"]
    assert got["crossFileCapable"] and got["notes"] == []

    ruby_lsp = host.install("ruby-lsp")
    assert info(agent, host.workspace("two"), RUBY)["serverCommand"] == [ruby_lsp]


def test_haskell_is_found_in_ghcups_directory_and_told_to_speak_lsp(agent_factory, host):
    wrapper = host.install("haskell-language-server-wrapper", host.ghcup)
    agent = agent_factory(host.args, env=host.env)
    got = info(agent, host.workspace("loose"), HASKELL)
    assert got["serverCommand"] == [wrapper, "--lsp"]
    assert not got["crossFileCapable"] and "hie.yaml" in got["notes"][0]
    cabal = host.workspace("pkg", {"shapes.cabal": "", "src/Shapes.hs": ""})
    got = info(agent, cabal, HASKELL)
    assert got["crossFileCapable"] and got["source"] == "package"
    assert host.started() == [["haskell-language-server-wrapper", "--lsp"]] * 2


def test_a_configured_server_replaces_the_builtin_and_its_own_arguments(agent_factory, host, tmp_path):
    host.install("solargraph")
    mine = host.install("my-ruby-server")
    conf = tmp_path / "agent.conf"
    conf.write_text("allow-root = %s\n"
                    "lsp-server rb = %s --mine\n"
                    "lsp-args haskell = --debug\n"
                    "lsp-server kt = %s\n" % (tmp_path, mine, mine))
    hls = host.install("haskell-language-server-wrapper")
    agent = agent_factory(["--config", str(conf)], env=host.env)
    assert agent.hello["config"]["warnings"] == []
    assert info(agent, host.workspace("r"), RUBY)["serverCommand"] == [mine, "--mine"], \
        "solargraph's stdio word belongs to solargraph"
    assert info(agent, host.workspace("h"), HASKELL)["serverCommand"] == [hls, "--lsp", "--debug"]
    assert info(agent, host.workspace("k"), KOTLIN)["serverCommand"] == [mine]


@pytest.mark.parametrize("language,rel,source,name,hint", [
    (KOTLIN, "src/Widget.kt", "data class Widget(val id: Int)\n\nfun make(): Widget = Widget(1)\n",
     "Widget", "kotlin-language-server"),
    (RUBY, "lib/widget.rb", "class Widget\n  def make\n    Widget.new\n  end\nend\n",
     "Widget", "gem install ruby-lsp"),
    (HASKELL, "src/Shapes.hs", "module Shapes where\n\ndata Widget = Widget Int\n\nmake :: Widget\nmake = Widget 1\n",
     "Widget", "ghcup install hls"),
])
def test_without_a_server_the_error_says_what_to_install_and_text_search_answers(
        agent_factory, host, language, rel, source, name, hint):
    agent = agent_factory(host.args, env=host.env)
    ws = host.workspace("proj", {rel: source})
    with pytest.raises(Exception) as err:
        agent.call("lsp.documentSymbols", {
            "workspacePath": ws, "language": language, "filePath": rel, "fileContent": source},
            timeout=30)
    assert err.value.code == LSP_FAILED
    assert hint in str(err.value)

    # The use on the last line that has one; its declaration is line 0 or 2.
    lines = source.splitlines()
    use = max(i for i, l in enumerate(lines) if name in l)
    got = agent.call("lsp.gotoDefinition", {
        "workspacePath": ws, "language": language, "filePath": rel, "fileContent": source,
        "line": use, "character": lines[use].rindex(name) + 1}, timeout=30)
    assert got["source"] == "text"
    assert hint in got["note"]
    declared = next(i for i, l in enumerate(lines) if name in l)
    first = got["locations"][0]
    assert first["uri"].endswith("/" + rel)
    assert first["range"]["start"]["line"] == declared


# Stand-ins for the ways a server can be slow, one per time setting.
ASKED = '''        if m["method"] == "textDocument/definition":
            with open(os.environ["FAKE_LSP_LOG"] + ".asked", "a") as f:
                f.write("x")
'''
INIT = '''        send(id=m["id"], result={"capabilities": {}})
'''
ANSWER = '''        send(id=m["id"], result=None)
'''
CAPABLE = '''        send(id=m["id"], result={"capabilities": {"definitionProvider": True}})
'''
# Says it is busy (a progress item it never closes) and answers every
# lookup with nothing: haskell-language-server while Cabal builds.
BUSY_SERVER = FAKE_SERVER.replace(INIT, CAPABLE + '''        send(id="p1", method="window/workDoneProgress/create", params={"token": "setup"})
        send(method="$/progress", params={"token": "setup", "value": {"kind": "begin", "title": "Setting up"}})
''').replace(ANSWER, ANSWER + ASKED)
# Reports nothing and answers every lookup with nothing.
QUIET_SERVER = FAKE_SERVER.replace(INIT, CAPABLE).replace(ANSWER, ANSWER + ASKED)
# Never answers a definition request.
DEAF_SERVER = FAKE_SERVER.replace(INIT, CAPABLE).replace(ANSWER, '''        if m["method"] != "textDocument/definition":
            send(id=m["id"], result=None)
''' + ASKED)
# Never answers at all.
MUTE_SERVER = FAKE_SERVER.replace(INIT, "        pass\n")

SHAPES = "module Shapes where\n\narea :: Int -> Int\narea r = r * r\n\nmain = print (area 2)\n"


def slow_lookup(agent_factory, host, tmp_path, server, settings):
    """Install SERVER as the Haskell server, start an agent whose config
    holds SETTINGS, and ask for a definition. Returns (agent, workspace
    info taken after the lookup, answer, seconds it took, times asked)."""
    import time
    assert server != FAKE_SERVER
    p = host.ghcup / "haskell-language-server-wrapper"
    p.parent.mkdir(parents=True)
    p.write_text(server)
    p.chmod(0o755)
    ws = host.workspace("slow", {"hie.yaml": "cradle: {direct: {arguments: []}}\n", "src/Shapes.hs": SHAPES})
    conf = tmp_path / "agent.conf"
    conf.write_text("allow-root = %s\n%s" % (tmp_path, settings))
    agent = agent_factory(["--config", str(conf)], env=host.env)
    t = time.time()
    r = agent.call("lsp.gotoDefinition", {
        "workspacePath": ws, "language": HASKELL, "filePath": "src/Shapes.hs",
        "fileContent": SHAPES, "line": 5, "character": 15}, timeout=90)
    took = time.time() - t
    asked_file = str(tmp_path / "started.jsonl") + ".asked"
    asked = len(open(asked_file).read()) if os.path.exists(asked_file) else 0
    return agent, conf, ws, r, took, asked


def test_lsp_busy_retry_bounds_how_long_a_busy_server_is_asked(agent_factory, host, tmp_path):
    agent, conf, ws, r, took, asked = slow_lookup(
        agent_factory, host, tmp_path, BUSY_SERVER,
        "lsp-busy-retry haskell = 4\nlsp-busy-retry ruby = soon\nlsp-wait go = 9\n")
    warnings = agent.hello["config"]["warnings"]
    assert len(warnings) == 2, warnings
    assert "lsp-busy-retry ruby" in warnings[0] and "seconds" in warnings[0], warnings
    assert "lsp-wait" in warnings[1], "the name this replaced is refused, not read: %r" % warnings

    # Asked again and again for the configured four seconds (not the
    # built-in 180), then the text search answers.
    assert 3.5 <= took < 30, took
    assert r["source"] == "text" and r["locations"], r
    assert asked >= 3, asked
    got = info(agent, ws, HASKELL)
    assert got["serverSettings"]["times"] == {"lsp-busy-retry": {"seconds": 4, "origin": "%s:2" % conf}}
    assert any("lsp-busy-retry haskell is 4 s" in n and "180 s" in n for n in got["notes"]), got["notes"]


def test_lsp_quiet_retry_bounds_how_long_a_silent_server_is_asked(agent_factory, host, tmp_path):
    # Built-in: re-asked for five seconds after the server's start.
    # One second here, so the lookup is over well inside that.
    agent, conf, ws, r, took, asked = slow_lookup(
        agent_factory, host, tmp_path, QUIET_SERVER, "lsp-quiet-retry haskell = 1\n")
    assert agent.hello["config"]["warnings"] == []
    assert took < 4, took
    assert 1 <= asked <= 3, asked
    assert r["source"] == "text" and r["locations"], r
    assert info(agent, ws, HASKELL)["serverSettings"]["times"] == {
        "lsp-quiet-retry": {"seconds": 1, "origin": "%s:2" % conf}}


def test_without_lsp_quiet_retry_a_silent_server_is_asked_for_five_seconds(agent_factory, host, tmp_path):
    agent, conf, ws, r, took, asked = slow_lookup(agent_factory, host, tmp_path, QUIET_SERVER, "")
    assert 3.5 <= took < 20, took
    assert asked >= 4, asked
    assert r["source"] == "text", r
    assert info(agent, ws, HASKELL)["serverSettings"]["times"] == {}


def test_lsp_request_timeout_bounds_one_unanswered_request(agent_factory, host, tmp_path):
    # Built-in: 30 seconds. A request that is never answered is a
    # failure the caller is told about, not an empty answer: it is not
    # re-asked and the text search does not paper over it.
    import time
    t = time.time()
    with pytest.raises(Exception) as err:
        slow_lookup(agent_factory, host, tmp_path, DEAF_SERVER, "lsp-request-timeout haskell = 2\n")
    took = time.time() - t
    assert err.value.code == LSP_FAILED
    assert 1.5 <= took < 15, took
    assert len(open(str(tmp_path / "started.jsonl") + ".asked").read()) == 1


def test_lsp_start_timeout_bounds_a_server_that_never_answers(agent_factory, host, tmp_path):
    # Built-in: 120 seconds.
    agent, conf, ws, r, took, asked = slow_lookup(
        agent_factory, host, tmp_path, MUTE_SERVER, "lsp-start-timeout haskell = 2\n")
    assert 1.5 <= took < 15, took
    assert asked == 0
    assert r["source"] == "text" and r["locations"] and r["note"], r
