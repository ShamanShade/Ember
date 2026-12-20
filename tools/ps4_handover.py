"""Runs Ember on your PS4 when it's on, and on this PC when it isn't.

Use this instead of the Ember Server window on the PC (close that first). It:
  - starts the normal server here (server.py --nogui) whenever the PS4 server isn't running,
  - hands the chat over when you open Ember Server on the PS4: stops the server here and uploads
    campfire.db to the PS4 through GoldHEN's FTP server,
  - while the PS4 hosts, downloads its snapshot every few seconds, so when the PS4 switches off
    this PC carries on with at most ~20 seconds of chat missing.

    python tools/ps4_handover.py                     # PS4 address from campfire_config.PS4_HOST
    python tools/ps4_handover.py --ps4 192.168.1.50 -- --duckdns campfire-gh0st   (after --: server.py options)

Needs GoldHEN's FTP server on (GoldHEN settings > Server Settings > FTP server, port 2121).
"""

from __future__ import annotations

import argparse
import ftplib
import io
import json
import os
import shutil
import socket
import sqlite3
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)

from campfire_config import PS4_HOST, PS4_PORT, SERVER_PORT  # noqa: E402

CHECK_EVERY = 5          # seconds between looks at the PS4
HANDOVER_TIMEOUT = 60    # seconds for the PS4 to start serving after we hand over


def log(msg):
    print(time.strftime("%H:%M:%S"), msg, flush=True)


def hello(host, port, timeout=2.0):
    """The hello an Ember server sends straight away, or None."""
    try:
        with socket.create_connection((host, port), timeout=timeout) as s:
            s.settimeout(timeout)
            first = json.loads(s.makefile("rb").readline(65536))
            return first if isinstance(first, dict) and first.get("t") == "hello" else None
    except (OSError, ValueError):
        return None


def prepare_upload(db, out):
    """A copy of db for the PS4: consistent (includes the -wal file) and in rollback-journal mode,
    because the PS4 build of SQLite has no WAL support."""
    src = sqlite3.connect(db)
    dst = sqlite3.connect(out)
    src.backup(dst)
    dst.execute("PRAGMA journal_mode=DELETE")
    dst.close()
    src.close()


class Handover:
    def __init__(self, ps4, ps4_port, ftp_port, ps4_dir, db, server_args, pc_port):
        self.ps4, self.ps4_port, self.ftp_port, self.dir = ps4, ps4_port, ftp_port, ps4_dir.rstrip("/")
        self.db, self.server_args, self.pc_port = db, server_args, pc_port
        self.proc: subprocess.Popen | None = None
        self.synced = None            # (size, mtime) of campfire.db right after we last synced it
        self.state_file = db + ".ps4sync"
        try:
            with open(self.state_file) as f:
                self.synced = tuple(json.load(f))
        except (OSError, ValueError):
            pass

    # -- the server on this PC
    def pc_running(self):
        return self.proc is not None and self.proc.poll() is None

    def start_pc(self):
        if self.pc_running():
            return
        if hello("127.0.0.1", self.pc_port, 1):
            log(f"Another Ember server is already running on this PC (port {self.pc_port}) - close the "
                "Ember Server window, this tool runs the server itself")
            return
        log("PS4 isn't hosting: starting the server on this PC")
        cmd = [sys.executable, os.path.join(ROOT, "server.py"), "--nogui", "--db", self.db,
               "--port", str(self.pc_port), *self.server_args]
        self.proc = subprocess.Popen(cmd, cwd=ROOT)

    def stop_pc(self):
        if not self.pc_running():
            return
        log("Stopping the server on this PC")
        self.proc.terminate()
        try:
            self.proc.wait(15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.proc = None

    # -- the PS4
    def ftp(self):
        f = ftplib.FTP()
        f.connect(self.ps4, self.ftp_port, timeout=10)
        f.login()
        return f

    def ps4_file(self, f, name):
        buf = io.BytesIO()
        try:
            f.retrbinary(f"RETR {self.dir}/{name}", buf.write)
            return buf.getvalue()
        except ftplib.error_perm:
            return None

    def mark_synced(self):
        st = os.stat(self.db)
        self.synced = (st.st_size, st.st_mtime)
        with open(self.state_file, "w") as f:
            json.dump(self.synced, f)

    def changed_here(self):
        """True if the PC's database changed since we last synced it (a server ran here meanwhile)."""
        if not os.path.exists(self.db):
            return False
        st = os.stat(self.db)
        return self.synced is None or (st.st_size, st.st_mtime) != self.synced   # never synced: don't guess

    def hand_over(self, f):
        """The PS4 app is waiting: give it this PC's chat."""
        self.stop_pc()
        tmp = self.db + ".upload"
        if os.path.exists(tmp):
            os.remove(tmp)
        if os.path.exists(self.db):
            shutil.copy2(self.db, self.db + ".before-ps4")      # a backup, in case anything goes wrong
            prepare_upload(self.db, tmp)
        else:
            log(f"No {self.db} yet: run the server on this PC once first (it creates the database)")
            return
        log(f"Handing the chat over to the PS4 ({os.path.getsize(tmp) // 1024} KB)")
        with open(tmp, "rb") as data:
            f.storbinary(f"STOR {self.dir}/campfire.db.part", data)
        try:
            f.delete(f"{self.dir}/campfire.db.incoming")
        except ftplib.error_perm:
            pass
        f.rename(f"{self.dir}/campfire.db.part", f"{self.dir}/campfire.db.incoming")
        f.storbinary(f"STOR {self.dir}/go", io.BytesIO(b"go\n"))
        os.remove(tmp)
        self.mark_synced()
        end = time.monotonic() + HANDOVER_TIMEOUT
        while time.monotonic() < end:
            if hello(self.ps4, self.ps4_port):
                log("The PS4 is hosting Ember now")
                return
            time.sleep(1)
        log("The PS4 didn't start serving. What the Ember Server app on it wrote:")
        try:
            print((self.ps4_file(self.ftp(), "log.txt") or b"(no log)").decode(errors="replace"), flush=True)
        except (OSError, ftplib.Error) as e:
            log(f"(couldn't read its log: {e})")

    def pull_snapshot(self, f):
        """Copy the PS4's latest chat here, so this PC can carry on if the PS4 switches off."""
        data = self.ps4_file(f, "snapshot.db")
        if not data:
            return
        if self.changed_here():
            keep = self.db + ".from-ps4"
            with open(keep, "wb") as out:
                out.write(data)
            log(f"Both the PC and the PS4 have new chat (the PS4 started without a handover). Kept the PC's "
                f"{self.db} and saved the PS4's copy as {keep} - nothing was overwritten. Restart the PS4 app "
                "to hand the PC's chat over, or replace the file yourself.")
            return
        tmp = self.db + ".download"
        with open(tmp, "wb") as out:
            out.write(data)
        for extra in ("-wal", "-shm"):
            if os.path.exists(self.db + extra):
                os.remove(self.db + extra)
        os.replace(tmp, self.db)
        self.mark_synced()

    def step(self):
        h = hello(self.ps4, self.ps4_port) if self.ps4 else None
        if h and str(h.get("server", "")).startswith("ps4"):
            self.stop_pc()
            try:
                with self.ftp() as f:
                    self.pull_snapshot(f)
            except (OSError, ftplib.Error) as e:
                log(f"Couldn't fetch the PS4's chat ({e}) - is GoldHEN's FTP server on?")
            return
        if self.ps4:
            try:
                with self.ftp() as f:
                    if self.ps4_file(f, "waiting") is not None:
                        self.hand_over(f)
                        return
            except (OSError, ftplib.Error):
                pass                                       # PS4 off or FTP off: host here
        self.start_pc()

    def run(self):
        log(f"Watching the PS4 at {self.ps4}:{self.ps4_port} (FTP {self.ftp_port}); database {self.db}")
        try:
            while True:
                self.step()
                time.sleep(CHECK_EVERY)
        except KeyboardInterrupt:
            pass
        finally:
            self.stop_pc()


def main():
    import server
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ps4", default=PS4_HOST, help="the PS4's address on your home network")
    ap.add_argument("--ps4-port", type=int, default=PS4_PORT)
    ap.add_argument("--ftp-port", type=int, default=2121, help="GoldHEN's FTP server (default 2121)")
    ap.add_argument("--ps4-dir", default="/data/ember")
    ap.add_argument("--db", default=server.DEFAULT_DB, help="the PC's campfire.db")
    ap.add_argument("--port", type=int, default=SERVER_PORT, help="the PC server's port")
    ap.add_argument("server_args", nargs="*", help="after --: options for server.py")
    a = ap.parse_args()
    if not a.ps4:
        ap.error("set PS4_HOST in campfire_config.py or pass --ps4 ADDRESS")
    Handover(a.ps4, a.ps4_port, a.ftp_port, a.ps4_dir, os.path.abspath(a.db), a.server_args, a.port).run()


if __name__ == "__main__":
    main()
