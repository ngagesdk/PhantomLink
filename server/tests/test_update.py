#!/usr/bin/env python3
"""PhantomOS updates: the real server and curl, with a GitHub of its own on this computer."""
import http.client
import http.server
import io
import os
import shutil
import socket
import subprocess
import sys
import threading
import time
import zipfile
import zlib
from pathlib import Path

SERVER = os.path.abspath(sys.argv[1])
ROOT = Path.cwd() / "update-test-data"
PIECE = 65536
IMAGE = "ngboot/image.bin"


class Release:
    data, etag, delay, status = b"", '"1"', 0, 200
    patches = None
    requests, sent = 0, 0


class GitHub(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        Release.requests += 1
        if self.path == "/nglinux.zip":  # as a release does
            self.send_response(302)
            self.send_header("Location", "/storage")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if self.path == "/nglinux-patches.zip":
            data = Release.patches
            self.send_response(404 if data is None else 200)
            self.send_header("Content-Length", str(len(data or b"")))
            self.end_headers()
            self.wfile.write(data or b"")
            return
        time.sleep(Release.delay)
        same = self.headers.get("If-None-Match") == Release.etag
        status = 304 if same and Release.status == 200 else Release.status
        self.send_response(status)
        self.send_header("ETag", Release.etag)
        self.send_header("Content-Length", str(len(Release.data) if status == 200 else 0))
        self.end_headers()
        if status == 200:
            Release.sent += 1
            self.wfile.write(Release.data)

    def log_message(self, *_):
        pass


def archive(files, compression=zipfile.ZIP_DEFLATED):
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w", compression) as z:
        z.writestr("nglinux/", b"")
        for name, data in files.items():
            z.writestr(name, data)
    return b.getvalue()


def release(files, etag, **more):
    Release.data = files if isinstance(files, bytes) else archive(files, **more)
    Release.etag, Release.delay, Release.status = '"%s"' % etag, 0, 200


def port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Server:
    def __init__(self, url, folder, extra=(), env=None):
        self.http = port()
        zeros = ["--direct_%s_port=0" % x for x in ("xmpp", "snap", "habbo", "ssx")]
        self.p = subprocess.Popen(
            [SERVER, "--port=%d" % port(), "--discovery=0", "--status_interval=0", "--conn_burst=1000",
             "--conn_rate=1000", "--max_conns_per_ip=100", "--direct=1", "--direct_bind=127.0.0.1",
             "--direct_http_port=%d" % self.http, "--nglinux_dir=" + str(folder), "--nglinux_url=" + url, *zeros, *extra],
            cwd=ROOT, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(100):
            assert self.p.poll() is None, "the server ended: %s" % self.p.returncode
            try:
                socket.create_connection(("127.0.0.1", self.http), timeout=.1).close()
                return
            except OSError:
                time.sleep(.05)
        raise AssertionError("the server did not start")

    def get(self, path):
        c = http.client.HTTPConnection("127.0.0.1", self.http, timeout=40)
        c.request("GET", path)
        r = c.getresponse()
        d = r.read()
        c.close()
        return d if r.status == 200 else None

    def stop(self):
        self.p.terminate()
        self.p.wait(timeout=10)
        assert self.p.returncode == 0, self.p.returncode


def phone(s):
    """What a phone would have: the build and its files, checked as it does."""
    index = s.get("/nglinux/index.txt")
    if index is None:
        return None, {}
    lines = index.decode("ascii").split("\n")
    assert lines[0].startswith("nglinux 1 ") and lines[-1] == ""
    files = {}
    for line in lines[1:-1]:
        crc, size, name = line.split(" ", 2)
        data = b"".join(s.get("/nglinux/%s-%d" % (crc, i)) for i in range((int(size) + PIECE - 1) // PIECE))
        assert len(data) == int(size) and zlib.crc32(data) == int(crc, 16), name
        files[name] = data
    assert list(files)[-1] == IMAGE, "the system comes last"
    return lines[0][10:], files


def patches(s):
    """{(old, new): patch} as a phone would find them"""
    found = {}
    for line in s.get("/nglinux/patches.txt").decode("ascii").split("\n")[:-1]:
        old, new, crc, size = line.split(" ")
        data = b"".join(s.get("/nglinux/%s-%d" % (crc, i)) for i in range((int(size) + PIECE - 1) // PIECE))
        assert len(data) == int(size) and zlib.crc32(data) == int(crc, 16), line
        found[old, new] = data
    return found


def patch_zip(files):
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in files.items():
            z.writestr(name, data)
    return b.getvalue()


def build(n, image):
    info = b"Linux for the N-Gage\ncommit: %040x\n" % (n << 132)
    return {IMAGE: image, "nglinux/BUILD-INFO.txt": info, "nglinux/README.md": b"the same in each\n" * 9000, "nglinux/empty": b""}


def main():
    ROOT.mkdir()  # never over an existing one
    web = http.server.ThreadingHTTPServer(("127.0.0.1", 0), GitHub)
    threading.Thread(target=web.serve_forever, daemon=True).start()
    url = "http://127.0.0.1:%d/nglinux.zip" % web.server_port
    folder, s = ROOT / "builds", None

    def again(extra=()):  # another server: it looks at once
        nonlocal s
        if s:
            s.stop()
        s = Server(url, folder, extra)

    try:
        one, two, three = (build(n, os.urandom(3 * PIECE - n)) for n in (1, 2, 3))

        # nothing happens until a phone asks; then it waits for the download
        again()
        time.sleep(.3)
        assert not Release.requests and not folder.exists()
        release(one, "one")
        Release.delay = 1
        assert phone(s) == ("Build 0000001", one)
        # other phones right after it do not make it ask again
        n = Release.requests
        assert phone(s)[1] == one and Release.requests == n

        # not changed: only asked
        again()
        n = Release.sent
        assert phone(s)[1] == one and Release.sent == n and Release.requests > 0

        # a new one; what a phone may still be getting stays, older ones go
        release(two, "two", compression=zipfile.ZIP_STORED)
        again()
        old = "%x-2" % zlib.crc32(one[IMAGE])
        assert phone(s)[1] == two and (folder / old).exists()
        release(three, "three")
        again()
        assert phone(s)[1] == three and not (folder / old).exists()

        # patches beside it, and they go with the build after the next
        four, five = (build(n, os.urandom(PIECE + n)) for n in (4, 5))
        p1, p2 = os.urandom(PIECE + 9), b"small"
        for data, there in ((patch_zip({"1a2b-deadbeef": p1, "0-1": p2}), {("1a2b", "deadbeef"): p1, ("0", "1"): p2}), (None, {}), (b"<html>", {}),
                            (patch_zip({"1a2b-deadbeef": p1, "../x-1": p2}), {}), (patch_zip({"1a2b-deadbeef0": p1}), {}), (patch_zip({"-1": p1}), {})):
            Release.patches = data
            release(four if there else five, os.urandom(4).hex())
            again()
            assert phone(s)[1] == (four if there else five) and patches(s) == there, there
            assert (folder / ("%x-1" % zlib.crc32(p1))).exists() == (bool(there) or data is None)
        Release.patches = None
        release(three, "three again")
        again()
        assert phone(s)[1] == three

        # GitHub answers with an error, or with something else: the last one stays
        bad = bytearray(archive(one))
        bad[bad.index(b"ngboot/image.bin") + 100] ^= 1
        for data, status in ((one, 500), (one, 404), (b"<html>", 200), (b"", 200), (bytes(bad), 200), (archive(one)[:-9], 200),
                             ({"nglinux/a": b"no system"}, 200), ({**one, "nglinux/../../etc/x": b"x"}, 200),
                             ({**one, "/etc/x": b"x"}, 200), ({**one, "Images/x": b"x"}, 200), ({**one, "nglinux/" + "x" * 80: b"x"}, 200)):
            release(data, "bad")
            Release.status = status
            again()
            assert phone(s)[1] == three, (status, data if isinstance(data, bytes) else list(data))
        # and it is not taken for the one that it had
        release(one, "bad")
        again()
        assert phone(s)[1] == one

        # GitHub takes too long: the phone gets the last one in time, and others are served meanwhile
        release(two, "slow")
        Release.delay = 23
        again()
        start = time.time()
        t = threading.Thread(target=lambda: time.sleep(1) or other.append((s.get("/n-gage/x.jsp"), time.time() - start)))
        other = []
        t.start()
        assert phone(s)[1] == one and 15 < time.time() - start < 28
        t.join()
        assert other[0][0] and other[0][1] < 3
        time.sleep(max(0, start + 25 - time.time()))
        assert phone(s)[1] == two  # a moment later
        # the server ends while it looks
        release(three, "slower")
        Release.delay = 5
        again()
        t = threading.Thread(target=lambda: swallow(s))
        t.start()
        time.sleep(.5)
        s.stop()
        s = None
        t.join()
        Release.delay = 0

        # no curl; nobody there
        s = Server(url, folder, env={"PATH": str(ROOT)})
        assert phone(s)[1] == two
        web.shutdown()
        web.server_close()
        again()
        assert phone(s)[1] == two
        # a build of the owner's own comes first
        own = ROOT / "www" / "nglinux"
        own.mkdir(parents=True)
        (own / "index.txt").write_text("nglinux 1 my own\n")
        again(["--www_root=" + str(ROOT / "www")])
        assert s.get("/nglinux/index.txt") == b"nglinux 1 my own\n"
        # turned off
        folder = Path("")
        s.stop()
        s = Server(url, "")
        assert s.get("/nglinux/index.txt") is None
        # nowhere to write
        s.stop()
        (ROOT / "file").write_text("")
        s = Server(url, ROOT / "file" / "x")
        assert s.get("/nglinux/index.txt") is None
        s.stop()
        s = None
    finally:
        if s:
            s.p.kill()
        shutil.rmtree(ROOT)
    print("ok")


def swallow(s):
    try:
        s.get("/nglinux/index.txt")
    except (OSError, http.client.HTTPException):
        pass


main()
