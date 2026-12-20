"""The PS4 server (ps4/ember_ps4.c), built for this computer and checked against server.py's database
and protocol. Run:  python tests/test_ps4_server.py

Needs a C compiler and ps4/deps (make -C ps4 deps); skips otherwise. The handover part also needs pyftpdlib.
"""

import asyncio
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
sys.path.insert(0, os.path.join(ROOT, "tests"))

import server  # noqa: E402
from test_server import C, free_port  # noqa: E402

PS4 = os.path.join(ROOT, "ps4")
DEPS = os.path.join(PS4, "deps")


def build():
    if not all(os.path.exists(os.path.join(DEPS, f)) for f in ("cJSON.c", "sqlite3.c")) or not shutil.which("cc"):
        return None
    subprocess.run(["make", "-s", "-f", "Makefile.host", "DEPS=deps"], cwd=PS4, check=True)
    return os.path.join(PS4, "ember_ps4_host")


def make_db(path):
    """A database exactly as the PC server leaves it, with one account made on the PC."""
    store = server.Store(path)
    salt = os.urandom(16)
    store.create_user("alice", salt, server.hash_password("secret", salt))
    store.set_setting("signup", "open")
    store.set_setting("filter_words", "darn")
    store.db.close()


async def scenario(port):
    a = await C(port).open()
    a.send(t="login", user="alice", **{"pass": "wrong"})
    fail = await a.wait_for("login_fail")
    assert "Wrong password" in fail["reason"], fail
    ok = await a.login("alice")                       # hash made by Python's hashlib.scrypt
    assert not ok["registered"] and "#general" in ok["rooms"] and ok["server"].startswith("ps4"), ok

    b = await C(port).open()
    ok = await b.login("bob")                         # made on the PS4
    assert ok["registered"]
    await a.wait_for("user_join", name="bob")

    a.send(t="msg", room="#general", text="  hi from the ps4 darn  ")
    m = await b.wait_for("msg")
    assert m["user"] == "alice" and m["text"] == "hi from the ps4 d***", m
    await a.wait_for("msg")

    b.send(t="history", room="#general")
    h = await b.wait_for("history")
    assert [x["text"] for x in h["messages"]] == ["hi from the ps4 d***"], h

    b.send(t="dm", to="alice", text="psst")
    d = await a.wait_for("dm")
    assert d["from"] == "bob" and d["to"] == "alice" and d["text"] == "psst", d
    a.send(t="dm_history", **{"with": "bob"})
    assert [x["text"] for x in (await a.wait_for("dm_history"))["messages"]] == ["psst"]

    a.send(t="typing", conv="@bob")
    t = await b.wait_for("typing")
    assert t["conv"] == "@alice", t

    a.send(t="voice_data", d="xx")                    # sent by the app on its own: no error
    a.send(t="react", mid=1, emoji="x")
    e = await a.wait_for("error")
    assert "PS4" in e["msg"], e

    a.send(t="msg", room="#nope", text="x")
    assert "No room" in (await a.wait_for("error"))["msg"]
    a.send(t="msg", room="#general", text="x" * 2001)
    assert "too long" in (await a.wait_for("error"))["msg"]

    a2 = await C(port).open()                         # same account again: the old one is kicked
    await a2.login("alice")
    await a.wait_for("kicked")
    b.w.close()
    await a2.wait_for("user_leave", name="bob")
    a2.w.close()


def check_client_finds_ps4(port):
    """The app tries this PC, then the PS4, before SERVER_HOST."""
    try:
        import campfire_client as cc
    except ImportError:                               # no PyQt6 here
        return
    cc.PS4_HOST, cc.PS4_PORT = "127.0.0.1", port
    conn = cc.Connection("127.0.0.2", free_port(), try_local=True)     # nothing on this PC's port
    for host, p, timeout, local in conn._candidates():
        found = conn._probe(host, p, timeout, local)
        if found:
            assert (host, p) == ("127.0.0.1", port) and found[2]["server"].startswith("ps4"), (host, p)
            found[0].close()
            return
    raise AssertionError("the app didn't find the PS4 server")


def test_ps4_server():
    exe = build()
    if exe is None:
        print("skipped: no compiler or no ps4/deps")
        return
    tmp = tempfile.mkdtemp()
    import ps4_handover
    make_db(os.path.join(tmp, "pc.db"))
    ps4_handover.prepare_upload(os.path.join(tmp, "pc.db"), os.path.join(tmp, "campfire.db.incoming"))
    open(os.path.join(tmp, "go"), "w").close()       # as if the PC just handed over
    port = free_port()
    proc = subprocess.Popen([exe, tmp, str(port)])
    try:
        for _ in range(100):
            if os.path.exists(os.path.join(tmp, "snapshot.db")) and not os.path.exists(os.path.join(tmp, "go")):
                break
            time.sleep(0.1)
        time.sleep(0.3)
        assert not os.path.exists(os.path.join(tmp, "campfire.db.incoming"))
        asyncio.run(scenario(port))
        check_client_finds_ps4(port)

        # the PC can take the database back and read everything the PS4 wrote
        store = server.Store(os.path.join(tmp, "campfire.db"))
        bob = store.user_by_name("bob")
        assert bytes(bob["pwhash"]) == server.hash_password("secret", bytes(bob["salt"]))
        assert [m["text"] for m in store.history("#general")] == ["hi from the ps4 d***"]
        assert [m["text"] for m in store.history(server.dm_key(1, bob["id"]))] == ["psst"]
        store.db.close()
        snap = sqlite3.connect(os.path.join(tmp, "snapshot.db"))
        assert snap.execute("SELECT name FROM users WHERE id=1").fetchone()[0] == "alice"
        snap.close()
        log = open(os.path.join(tmp, "log.txt")).read()
        assert "running on port" in log, log
    finally:
        proc.terminate()
        proc.wait(5)
        shutil.rmtree(tmp, ignore_errors=True)
    print("ps4 server ok")


async def say_and_read(port, text=None):
    c = await C(port).open()
    await c.login("alice")
    if text:
        c.send(t="msg", room="#general", text=text)
        await c.wait_for("msg")
    c.send(t="history", room="#general")
    h = await c.wait_for("history")
    c.w.close()
    return [m["text"] for m in h["messages"]]


def test_handover():
    """PC -> PS4 -> PS4 switches off -> PC carries on with the PS4's chat (ps4_handover.py)."""
    exe = build()
    try:
        from pyftpdlib.authorizers import DummyAuthorizer
        from pyftpdlib.handlers import FTPHandler
        from pyftpdlib.servers import FTPServer
    except ImportError:
        exe = None
    if exe is None:
        print("skipped: no compiler, ps4/deps or pyftpdlib")
        return
    import threading
    import ps4_handover

    tmp = tempfile.mkdtemp()
    ps4_dir = os.path.join(tmp, "ps4", "data", "ember")       # GoldHEN's FTP shows the PS4's whole disk
    os.makedirs(ps4_dir)
    os.makedirs(os.path.join(tmp, "pc"))
    pc_db = os.path.join(tmp, "pc", "campfire.db")
    make_db(pc_db)
    auth = DummyAuthorizer()
    auth.add_anonymous(os.path.join(tmp, "ps4"), perm="elradfmw")
    handler = type("H", (FTPHandler,), {"authorizer": auth})
    ftp_port, ps4_port, pc_port = free_port(), free_port(), free_port()
    ftpd = FTPServer(("127.0.0.1", ftp_port), handler)
    threading.Thread(target=ftpd.serve_forever, kwargs={"handle_exit": False}, daemon=True).start()
    ps4 = subprocess.Popen([exe, ps4_dir, str(ps4_port)])
    h = ps4_handover.Handover("127.0.0.1", ps4_port, ftp_port, "/data/ember", pc_db,
                              ps4_handover.PcProcess(pc_db, [], pc_port))
    try:
        for _ in range(50):                                   # the PS4 app says it's waiting
            if os.path.exists(os.path.join(ps4_dir, "waiting")):
                break
            time.sleep(0.1)
        h.step()                                              # hand over
        assert h.hosting == "ps4"
        assert ps4_handover.hello("127.0.0.1", ps4_port)["server"].startswith("ps4")
        assert asyncio.run(say_and_read(ps4_port, "said on the ps4")) == ["said on the ps4"]
        time.sleep(22)                                        # the PS4 saves a snapshot every 20 s
        h.step()                                              # PC copies it
        ps4.terminate()
        ps4.wait(5)
        h.step()                                              # PS4 gone: PC hosts
        assert h.hosting == "pc"
        for _ in range(100):
            if ps4_handover.hello("127.0.0.1", pc_port, 0.5):
                break
            time.sleep(0.2)
        assert asyncio.run(say_and_read(pc_port)) == ["said on the ps4"]
        assert os.path.exists(pc_db + ".before-ps4")
    finally:
        h.stop_pc()
        if ps4.poll() is None:
            ps4.kill()
        ftpd.close_all()
        shutil.rmtree(tmp, ignore_errors=True)
    print("ps4 handover ok")


if __name__ == "__main__":
    test_ps4_server()
    test_handover()
