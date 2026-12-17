"""`lsp-server` / `lsp-args`: which language server runs, with what flags.

Set in the agent's config file, globally or under a `[<path>]` section
for workspaces at or under that path. Checked against a stand-in server
that records the command line it was started with, so no real language
server is needed.
"""
import json
import os
import sys

import pytest

from scrutiny import LSP_FAILED

GO = 5

FAKE_SERVER = r'''#!%s -I
import json, os, sys
with open(os.environ["FAKE_LSP_LOG"], "a") as f:
    f.write(json.dumps(sys.argv) + "\n")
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
def servers(tmp_path):
    """Two stand-in servers, a log of their command lines, a config writer."""
    bindir = tmp_path / "bin"
    bindir.mkdir()
    paths = []
    for name in ("server-a", "server-b"):
        p = bindir / name
        p.write_text(FAKE_SERVER)
        p.chmod(0o755)
        paths.append(str(p))
    log = tmp_path / "started.jsonl"

    class Servers:
        a, b = paths
        env = {"FAKE_LSP_LOG": str(log)}

        @staticmethod
        def started():
            if not log.exists():
                return []
            return [json.loads(line) for line in log.read_text().splitlines()]

        @staticmethod
        def config(body):
            conf = tmp_path / "agent.conf"
            conf.write_text("allow-root = %s\n%s" % (tmp_path, body))
            return str(conf)

    return Servers


def workspace_dir(tmp_path, *parts):
    d = tmp_path.joinpath("ws", *parts)
    d.mkdir(parents=True, exist_ok=True)
    return str(d)


def info(agent, ws):
    return agent.call("lsp.workspaceInfo", {"workspacePath": ws, "language": GO}, timeout=30)


def test_command_and_flags_wrap_the_builtin_ones(agent_factory, servers, tmp_path):
    conf = servers.config("lsp-server go = %s --lead 'two words'\n"
                          "lsp-args   go = --tail -j=4   # comment\n" % servers.a)
    agent = agent_factory(["--config", conf], env=servers.env)
    ws = workspace_dir(tmp_path, "plain")
    got = info(agent, ws)
    assert got["serverCommand"] == [servers.a, "--lead", "two words", "--tail", "-j=4"]
    assert got["serverSettings"]["commandOrigin"] == conf + ":2"
    assert got["serverSettings"]["argsOrigin"] == conf + ":3"
    assert any("lsp-server go (%s:2)" % conf in n for n in got["notes"])
    assert servers.started() == [[servers.a, "--lead", "two words", "--tail", "-j=4"]]
    assert agent.hello["config"]["warnings"] == []


def test_a_path_section_overrides_for_workspaces_under_it(agent_factory, servers, tmp_path):
    special = workspace_dir(tmp_path, "special")
    conf = servers.config("lsp-server go = %s\n"
                          "lsp-args go = --global\n"
                          "[%s]\n"
                          "lsp-server go = %s\n" % (servers.a, special, servers.b))
    agent = agent_factory(["--config", conf], env=servers.env)
    under = workspace_dir(tmp_path, "special", "nested")
    assert info(agent, under)["serverCommand"] == [servers.b, "--global"]
    assert info(agent, workspace_dir(tmp_path, "special-not"))["serverCommand"] == [
        servers.a, "--global"], "a sibling sharing a name prefix is not under the section"
    settings = agent.call("meta.capabilities")["languageServers"]["settings"]
    assert {(s["section"], s["setting"], s["language"]) for s in settings} == {
        (None, "lsp-server", "go"), (None, "lsp-args", "go"), (special, "lsp-server", "go")}


def test_a_missing_configured_binary_fails_and_names_the_setting(agent_factory, servers, tmp_path):
    conf = servers.config("lsp-server go = %s/nope\n" % tmp_path)
    agent = agent_factory(["--config", conf], env=servers.env)
    ws = workspace_dir(tmp_path, "plain")
    err = agent.call_expect_error("lsp.workspaceInfo", {"workspacePath": ws, "language": GO})
    assert err.code == LSP_FAILED
    assert "lsp-server go (%s:2)" % conf in str(err)
    assert servers.started() == [], "no fallback to the built-in server"
    # Definitions still answer, from the text search, saying why.
    path = os.path.join(ws, "a.go")
    with open(path, "w") as f:
        f.write("package a\nfunc Foo() {}\nfunc bar() { Foo() }\n")
    got = agent.call("lsp.gotoDefinition", {
        "workspacePath": ws, "language": GO, "filePath": path,
        "fileContent": open(path).read(), "line": 2, "character": 13}, timeout=30)
    assert got["source"] == "text"
    assert "lsp-server go (%s:2)" % conf in got["note"]


def test_the_tunnel_runs_the_configured_command(agent_factory, servers, tmp_path):
    conf = servers.config("lsp-server go = %s --lead\nlsp-args go = --tail\n" % servers.a)
    agent = agent_factory(["--config", conf], env=servers.env)
    tunnel = agent.tunnel_open(workspace_dir(tmp_path, "plain"), GO)
    assert tunnel.server_path == servers.a
    tunnel.send_lsp({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
    tunnel.wait_response(1)     # the server is running, and has logged its argv
    tunnel.close()
    assert servers.started() == [[servers.a, "--lead", "--tail"]]


def test_a_tunnel_to_a_missing_configured_binary_fails(agent_factory, servers, tmp_path):
    conf = servers.config("lsp-server go = %s/nope\n" % tmp_path)
    agent = agent_factory(["--config", conf], env=servers.env)
    err = agent.call_expect_error("lsp.tunnelOpen", {
        "workspacePath": workspace_dir(tmp_path, "plain"), "language": GO})
    assert err.code == LSP_FAILED
    assert "lsp-server go (%s:2)" % conf in str(err)


def test_bad_lines_are_reported_not_applied(agent_factory, servers, tmp_path):
    special = workspace_dir(tmp_path, "special")
    conf = servers.config("lsp-server kotlin = /x\n"
                          "lsp-args go\n"
                          "lsp-server go = 'unterminated\n"
                          "[%s]\n"
                          "allow-write\n"
                          "[unclosed\n"
                          "lsp-server go = %s\n" % (special, servers.a))
    agent = agent_factory(["--config", conf], env=servers.env)
    warnings = agent.hello["config"]["warnings"]
    assert [w.split(": ", 1)[0] for w in warnings] == [
        "%s:%d" % (conf, n) for n in (2, 3, 4, 6, 7, 8)], warnings
    assert "kotlin" in warnings[0]
    assert "allow-write" in warnings[3] and "only lsp-server and lsp-args" in warnings[3]
    assert agent.hello["fileSystemAccess"]["writable"] is False, \
        "a non-LSP key under a section is not applied at all"
    assert agent.call("meta.capabilities")["config"]["warnings"] == warnings
    assert agent.call("meta.capabilities")["languageServers"]["settings"] == [], \
        "nothing under the malformed section applied"


def test_unknown_flags_are_reported_too(agent_factory):
    agent = agent_factory(["--no-such-flag", "x"])
    assert any("no-such-flag" in w for w in agent.hello["config"]["warnings"])
