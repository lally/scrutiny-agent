"""Java (jdtls), against a stand-in that has the real server's habits.

jdtls answers while it is still importing the project (with whatever it
knows so far), says `language/status` ServiceReady when it is done,
does not lock its data directory, and outlives a closed stdin. Each of
those needs something from the agent, and none needs a JVM to test.
"""
import os
import signal
import sys
import time

import pytest

JAVA = 9
SOURCE = "class A { int f() { return 1; } }\n"

FAKE_JDTLS = r'''#!%s -I
import json, os, sys, threading, time
home = os.environ["FAKE_JDTLS_DIR"]
data = sys.argv[sys.argv.index("-data") + 1]
with open(os.path.join(home, "started"), "a") as f:
    f.write("%%d %%s\n" %% (os.getpid(), data))
if os.path.exists(os.path.join(home, "broken")):
    sys.exit("jdtls requires at least Java 21")
ready = threading.Event()
lock = threading.Lock()
def send(**m):
    body = json.dumps(dict(m, jsonrpc="2.0")).encode()
    with lock:
        sys.stdout.buffer.write(b"Content-Length: %%d\r\n\r\n" %% len(body) + body)
        sys.stdout.buffer.flush()
def status(kind):
    send(method="language/status", params={"type": kind, "message": kind})
def importing():
    status("Starting")
    time.sleep(1.5)
    ready.set()
    status("ServiceReady")
while True:
    n = 0
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            time.sleep(60)      # the JVM lingers
            sys.exit(0)
        if not line.strip():
            break
        if line.lower().startswith(b"content-length"):
            n = int(line.split(b":")[1])
    m = json.loads(sys.stdin.buffer.read(n))
    if m.get("method") == "initialize":
        send(id=m["id"], result={"capabilities": {}})
        threading.Thread(target=importing, daemon=True).start()
    elif m.get("method") == "textDocument/didChange":
        with open(os.path.join(home, "changes"), "a") as f:
            f.write("%%d\n" %% m["params"]["textDocument"]["version"])
    elif m.get("method") == "textDocument/references":
        uri = m["params"]["textDocument"]["uri"]
        count = 5 if ready.is_set() else 2
        send(id=m["id"], result=[{"uri": uri, "range": {
            "start": {"line": i, "character": 0}, "end": {"line": i, "character": 1}}}
            for i in range(count)])
    elif "id" in m and "method" in m:
        send(id=m["id"], result=None)
''' % sys.executable


@pytest.fixture
def java(agent_factory, tmp_path, workspace):
    bindir = tmp_path / "bin"
    bindir.mkdir()
    server = bindir / "jdtls"
    server.write_text(FAKE_JDTLS)
    server.chmod(0o755)
    path = workspace.write("A.java", SOURCE)

    class Java:
        directory = tmp_path

        def agent(self):
            env = dict(os.environ, PATH="%s:%s" % (bindir, os.environ["PATH"]),
                       FAKE_JDTLS_DIR=str(tmp_path), XDG_CACHE_HOME=str(tmp_path / "cache"))
            return agent_factory(["--allow-root", workspace.path], env=env)

        def references(self, agent, timeout=60, source=SOURCE):
            return agent.call("lsp.findReferences", {
                "workspacePath": workspace.path, "language": JAVA, "filePath": path,
                "fileContent": source, "line": 0, "character": 14,
                "includeDeclaration": True}, timeout=timeout)

        def started(self):
            """[(pid, data directory)] of every server started so far."""
            lines = (tmp_path / "started").read_text().splitlines()
            return [(int(pid), data) for pid, data in (line.split(" ", 1) for line in lines)]

    instance = Java()
    yield instance
    if (tmp_path / "started").exists():
        for pid, _ in instance.started():
            if alive(pid):
                os.kill(pid, signal.SIGKILL)


def alive(pid):
    try:
        with open("/proc/%d/stat" % pid) as handle:
            return handle.read().rsplit(")", 1)[1].split()[0] != "Z"
    except FileNotFoundError:
        if os.path.isdir("/proc/self"):
            return False
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def wait_gone(pid, timeout=10):
    deadline = time.monotonic() + timeout
    while alive(pid) and time.monotonic() < deadline:
        time.sleep(0.05)
    return not alive(pid)


def test_a_query_waits_for_the_project_import(java):
    answer = java.references(java.agent())
    assert answer["source"] == "server"
    assert len(answer["locations"]) == 5, "not the partial answer given during the import"


def test_the_server_ends_with_the_connection(java):
    agent = java.agent()
    java.references(agent)
    (pid, _data), = java.started()
    assert alive(pid)
    agent.proc.stdin.close()
    assert wait_gone(pid)
    assert agent.proc.wait(10) == 0


def test_servers_of_one_clone_never_share_a_data_directory(java):
    first, second = java.agent(), java.agent()
    java.references(first)
    java.references(second)
    (pid, one), (_pid, two) = java.started()
    assert one != two
    # The lock belongs to the server: it holds while the server lingers
    # after a lost connection, and goes when the server does.
    os.kill(first.proc.pid, signal.SIGKILL)
    first.proc.wait()
    assert alive(pid)
    java.references(java.agent())
    assert java.started()[2][1] not in (one, two)
    os.kill(pid, signal.SIGKILL)
    assert wait_gone(pid)
    java.references(java.agent())
    assert java.started()[3][1] == one


def test_a_server_that_died_is_replaced(java):
    agent = java.agent()
    java.references(agent)
    (pid, data), = java.started()
    os.kill(pid, signal.SIGKILL)
    assert wait_gone(pid)
    time.sleep(0.2)
    began = time.monotonic()
    assert len(java.references(agent)["locations"]) == 5
    assert time.monotonic() - began < 10, "not a 30 s request timeout"
    assert [d for _pid, d in java.started()] == [data, data], "and it gets its warm directory back"


def test_a_server_that_cannot_start_is_reported_at_once(java):
    (java.directory / "broken").write_text("")
    agent = java.agent()
    began = time.monotonic()
    answer = java.references(agent)
    assert answer["source"] == "text" and "jdtls" in answer["note"]
    assert time.monotonic() - began < 10
    (java.directory / "broken").unlink()
    assert java.references(agent)["source"] == "server", "and a retry works once it is fixed"


def test_the_tunnel_gets_a_directory_of_its_own(java, workspace):
    agent = java.agent()
    java.references(agent)
    agent.call("lsp.tunnelOpen", {"workspacePath": workspace.path, "language": JAVA})
    deadline = time.monotonic() + 10
    while len(java.started()) < 2 and time.monotonic() < deadline:
        time.sleep(0.05)
    (_a, one), (_b, two) = java.started()
    assert one != two


def test_only_an_edit_is_sent_as_a_change(java):
    agent = java.agent()
    java.references(agent)
    java.references(agent)
    java.references(agent, source=SOURCE + "class B {}\n")
    java.references(agent, source=SOURCE + "class B {}\n")
    java.references(agent)
    assert (java.directory / "changes").read_text().split() == ["2", "3"]
